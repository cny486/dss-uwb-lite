// Include in AppWindow.cpp after isAcceptableUwbDistance. During fusionSampling_
// the receiver must cache raw_distance only, never an already corrected final_dis.
#include <QScopedValueRollback>
#include <QProgressDialog>
#include <QUuid>
#include <QScopeGuard>
#include <algorithm>
#include <cmath>

bool AppWindow::measureFusionPair(const QString& keyA, const QString& keyB, double distance,
                                  double& offset, QString& message)
{
    const QString a = keyA, b = keyB; // Qt's nested event loops may rebuild device rows.
    int applied = 0;
    auto fail = [&](const QString& why) {
        message = why;
        if (applied) message += tr(" 后端已按前 %1 组样本更新该距离，未回滚。").arg(applied);
        return false;
    };
    if (a.isEmpty() || b.isEmpty() || a == b)
        return fail(tr("请选取两台不同的设备。"));
    if (!std::isfinite(distance) || distance < 0 || distance > 1000)
        return fail(tr("实际间距应为 0–1000 m。"));
    if (cloud_gateway_mode_) return fail(tr("配对标定需要直连后端的原始测距数据。"));
    if (fusionSampling_ || tunnelMeasuring_ || uwbAutoSessionActive_ || uwbWaitLoop_ || singleUwbMeasureWait_.active)
        return fail(tr("已有测距任务，请结束后再标定。"));

    const auto entry = [&](const QString& key) {
        const auto ip = tunnelOnlineIps_.value(key);
        return UwbDeviceEntry{ip, normalizeUuid6(ip_uuid_suffix_.value(ip))};
    };
    const UwbDeviceEntry first = entry(a), second = entry(b);
    const auto validDevice = [&](const QString& key, const UwbDeviceEntry& d) {
        if (!tunnelDevices_.contains(key) || d.ip.isEmpty() || !lastSensors_.contains(d.ip) ||
            tunnelOnlineIps_.value(key) != d.ip || tunnelKeyForIp(d.ip) != key ||
            normalizeUuid6(ip_uuid_suffix_.value(d.ip)) != d.uuid6)
            return fail(tr("%1 已离线或身份发生变化，请重新选择。 ").arg(key));
        if (tunnelOtaBusy(key)) return fail(tr("%1 正在执行 OTA。 ").arg(key));
        if (d.uuid6.size() != 6 || tunnelConflictingKeys_.contains(key) || tunnelDuplicateUuidKeys_.contains(key))
            return fail(tr("%1 的 UUID 无效或冲突。 ").arg(key));
        bool ok = false;
        const auto addr = d.uuid6.right(4).toUShort(&ok, 16);
        if (!ok) return fail(tr("%1 的短地址无效。 ").arg(key));
        for (const auto& ip : lastSensors_) {
            if (ip == d.ip) continue;
            const auto other = normalizeUuid6(ip_uuid_suffix_.value(ip)).right(4).toUShort(&ok, 16);
            if (ok && other == addr) return fail(tr("%1 与 %2 的短地址冲突。").arg(key, ip));
        }
        return true;
    };
    const auto ready = [&] {
        if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState || cloud_gateway_mode_)
            return fail(tr("直连后端不可用。"));
        if (calibrationSessionActive_ || calibrationAckWaitLoop_ || calibrationChannelAckWaitLoop_ || calibrationMeasureEndPending_)
            return fail(tr("请先结束原有标定并等待确认。"));
        if (!tunnelTrackedRobots_.isEmpty() || (tunnelTrackingTimer_ && tunnelTrackingTimer_->isActive()))
            return fail(tr("请先停止连续定位。"));
        if (!tunnelUuidUpdates_.isEmpty() || !otaActiveBatchTargets_.isEmpty() || !tunnelPendingCommandRows_.isEmpty())
            return fail(tr("UUID 写入、OTA 或指令尚未结束。"));
        return validDevice(a, first) && validDevice(b, second);
    };
    if (!ready()) return false;
    const auto schedule = buildAnchoredAutoUwbSchedule(0, QVector<int>{1}, {}, 1);
    if (schedule.size() != 1) return fail(tr("无法创建配对测距计划。"));
    QScopedValueRollback<bool> busy(tunnelMeasuring_, true);
    QScopedValueRollback<bool> guard(fusionSampling_, true);
    QScopedValueRollback<QString> measuring(tunnelMeasuringKey_, a);
    QScopedValueRollback<QString> stage(tunnelRangeStage_, QStringLiteral("FusionPairCalibration"));
    constexpr int rounds = 5;
    QProgressDialog progress(tr("配对标定"), tr("停止"), 0, rounds, this);
    progress.setWindowModality(Qt::ApplicationModal);
    progress.setAutoClose(false);
    progress.setAutoReset(false);
    progress.setMinimumDuration(0);
    connect(&progress, &QProgressDialog::canceled, this, [this] {
        if (!uwbAutoSessionActive_) return;
        uwbAutoCancelled_ = true;
        if (uwbWaitLoop_) uwbWaitLoop_->quit();
    });
    const int channel = fusionChannel_;
    auto request = [&](QString action, QJsonObject params) {
        QEventLoop loop;
        QScopedValueRollback<QEventLoop*> waiting(fusionReplyLoop_, &loop);
        fusionRequestId_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
        fusionReply_ = QJsonObject();
        QTimer::singleShot(5000,&loop,&QEventLoop::quit);
        connect(sock_,&QTcpSocket::disconnected,&loop,&QEventLoop::quit);
        sendJson(QJsonObject{{"kind","request"},{"id",fusionRequestId_},{"action",action},{"params",params}});
        if (fusionReply_.isEmpty()) loop.exec();
        return fusionReply_["status"].toString()=="ok";
    };
    auto finish = qScopeGuard([&]{
        if (sock_ && sock_->state()==QAbstractSocket::ConnectedState)
            sendJson(QJsonObject{{"kind","request"},{"id",QUuid::createUuid().toString()},{"action","set_uwb_calibration_mode"},{"params",QJsonObject{{"active",false}}}});
    });
    if (!request("set_uwb_calibration_mode",{{"active",true},{"ttl_ms",120000}}))
        return fail(tr("后端未确认进入标定模式。"));
    const int distanceMm = qRound(distance * 1000);
    if (distanceMm % 1000 && fusionReply_["result"].toObject()["coord_meters_decimals"].toInt() < 3)
        return fail(tr("当前后端不支持毫米精度，请升级后端后再标定小数距离。"));
    QJsonArray samples;
    for (int i = 0; i < rounds; ++i) {
        const auto title = tr("配对标定 %1 ↔ %2 · 第 %3/5 轮").arg(a, b).arg(i + 1);
        progress.setLabelText(title);
        progress.setValue(i);
        if (progress.wasCanceled()) return fail(tr("配对标定已取消。"));
        if (!ready()) return false;
        UwbAutoRunReport report;
        runAutoUwbRanging({first, second}, 4, false, false, false, schedule, title, channel, &report);
        if (progress.wasCanceled() || report.cancelled) return fail(tr("配对标定已取消。"));
        if (!ready()) return false;
        if (!report.started || !report.completed) return fail(title + tr("：测距未启动或中断，请检查测距日志。"));
        const auto sample = report.rangesByGroup.value(schedule.front().group, -1.0);
        if (!isAcceptableUwbDistance(sample)) continue;
        samples.append(sample);
        if (samples.size()<3) continue;
        if (!request("uwb_calibration_update",{{"channel",channel},{"coord_meters",distanceMm / 1000.0},
                      {"uuid6",second.uuid6},{"source_uuid6",first.uuid6},{"samples",samples}}))
            return fail(tr("标定更新未确认，请核对后端状态：%1").arg(fusionReply_["error"].toObject()["message"].toString(tr("超时或断开"))));
        const auto result=fusionReply_["result"].toObject();
        if (result["channel"].toInt(-1)!=channel ||
            std::abs(result["coord_meters"].toDouble(-1)*1000-distanceMm)>1e-7 ||
            !result["offset_meters"].isDouble() || result["received_sample_count"].toInt()!=samples.size())
            return fail(tr("后端标定回执字段不匹配。"));
        if(!projectRoot_.isEmpty() && (result["scope_epoch"].toString()!=projectEpoch_ || !result["snapshot"].toObject()["entries"].isArray() || !storeCalibrationSnapshot(this,workRoot(),result["snapshot"].toObject()))){
            projectReady_=false;return fail(tr("工程标定快照保存失败，业务已暂停，请检查目录并重新同步。"));
        }
        applied=int(samples.size());
        offset=result["offset_meters"].toDouble();
        message=tr("通道 %1 · %2 m · %3 ↔ %4 · %5/5 组 · 当前工作区补偿 %6 m")
            .arg(channel).arg(distance).arg(a,b).arg(applied).arg(offset,0,'f',6);
        if (progress.wasCanceled()) return fail(tr("标定已取消。"));
    }
    if (!applied) return fail(tr("仅收到 %1 组有效原始距离，至少需要 3 组。").arg(samples.size()));
    return true;
}
