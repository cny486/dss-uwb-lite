// Included at global scope by AppWindow.cpp.
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QProgressDialog>
#include <QScopedValueRollback>
#include <QTextEdit>
#include <QVBoxLayout>
#include <cmath>

void AppWindow::installFusionMeasure(QWidget* calibration, QWidget* control)
{
  auto* verify = new QPushButton(tr("独立复测…"), calibration);
  auto* result = new QLabel(tr("标定结束后，按已知距离复测。结果不写入标定样本。"), calibration);
  result->setTextFormat(Qt::PlainText);
  result->setWordWrap(true);
  auto* verifyRow = new QHBoxLayout;
  verifyRow->addWidget(verify);
  verifyRow->addWidget(result, 1);
  static_cast<QVBoxLayout*>(calibration->layout())->insertLayout(2, verifyRow);

  auto* batch = new QPushButton(tr("批量测距…"), control);
  auto* logs = new QPushButton(tr("测距日志"), control);
  auto* row = new QHBoxLayout;
  row->addWidget(batch);
  row->addWidget(logs);
  row->addWidget(new QLabel(tr("在设备表多选，指定一台主站后依次测距。"), control), 1);
  static_cast<QVBoxLayout*>(control->layout())->insertLayout(1, row);
  connect(logs, &QPushButton::clicked, this, [this] {
    QDialog viewer(this);
    viewer.setWindowTitle(tr("UWB 测距与标定日志"));
    auto* layout = new QVBoxLayout(&viewer);
    auto* text = new QTextEdit(&viewer);
    text->setReadOnly(true);
    text->setDocument(ui_.sys_status_texts_6->document());
    text->moveCursor(QTextCursor::End);
    layout->addWidget(text);
    viewer.resize(820, 480);
    viewer.exec();
  });

  const auto run = [this, result](bool check) {
    auto* status = check ? result : tunnelCommandStatus_;
    const auto ready = [this, status] {
      if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState)
        status->setText(tr("后端未连接。"));
      else if (calibrationSessionActive_ || calibrationAckWaitLoop_ || calibrationChannelAckWaitLoop_ || calibrationMeasureEndPending_)
        status->setText(tr("请先结束标定并等待确认。"));
      else if (tunnelMeasuring_ || uwbAutoSessionActive_ || uwbWaitLoop_ || !tunnelUuidUpdates_.isEmpty())
        status->setText(tr("正在测距或写入 UUID，请稍后重试。"));
      else if (tunnelTrackingTimer_ && tunnelTrackingTimer_->isActive())
        status->setText(tr("请先停止连续定位。"));
      else return true;
      return false;
    };
    if (!ready()) return;
    const auto selected = tunnelSelectedIps(tunnelOtaTable_);
    const auto available = [this](const QString& key, const UwbDeviceEntry& d) {
      if (d.ip.isEmpty() || !lastSensors_.contains(d.ip) || tunnelOnlineIps_.value(key) != d.ip ||
          tunnelKeyForIp(d.ip) != key || tunnelConflictingKeys_.contains(key) || tunnelOtaBusy(key) ||
          tunnelUuidUpdates_.contains(d.ip) || d.uuid6.size() != 6 || normalizeUuid6(ip_uuid_suffix_.value(d.ip)) != d.uuid6) return false;
      bool ok = false;
      const auto addr = d.uuid6.right(4).toUShort(&ok, 16);
      if (!ok) return false;
      for (const auto& ip : lastSensors_) {
        if (ip == d.ip) continue;
        const auto other = normalizeUuid6(ip_uuid_suffix_.value(ip)).right(4).toUShort(&ok, 16);
        if (ok && addr == other) return false;
      }
      return true;
    };
    QMap<QString, UwbDeviceEntry> snapshot;
    for (auto it = tunnelOnlineIps_.cbegin(); it != tunnelOnlineIps_.cend(); ++it) {
      if (!check && !selected.contains(it.value())) continue;
      UwbDeviceEntry d{it.value(), normalizeUuid6(ip_uuid_suffix_.value(it.value()))};
      if (available(it.key(), d)) snapshot.insert(it.key(), d);
    }
    if (snapshot.size() < 2 || (!check && snapshot.size() != selected.size())) {
      status->setText(check ? tr("需要两台可用设备，请检查在线状态、OTA 和短地址冲突。")
                            : tr("请至少选择两台在线设备，确保所选设备不在 OTA 中且 UUID 和短地址无冲突。"));
      return;
    }
    const auto title = check ? tr("标定后独立复测") : tr("批量测距");
    QDialog dlg(this);
    dlg.setWindowTitle(title);
    auto* form = new QFormLayout(&dlg);
    auto* anchor = new QComboBox(&dlg);
    auto* peer = new QComboBox(&dlg);
    auto* reference = new QDoubleSpinBox(&dlg);
    for (auto it = snapshot.cbegin(); it != snapshot.cend(); ++it) {
      const auto name = QStringLiteral("%1  (%2)").arg(it.key(), it.value().ip);
      anchor->addItem(name, it.key());
      peer->addItem(name, it.key());
    }
    form->addRow(tr("主站"), anchor);
    if (check) {
      peer->setCurrentIndex(1);
      reference->setDecimals(3);
      reference->setRange(0.001, 10000.0);
      reference->setValue(1.0);
      reference->setSuffix(QStringLiteral(" m"));
      form->addRow(tr("目标"), peer);
      form->addRow(tr("已知距离"), reference);
    } else {
      peer->hide();
      reference->hide();
      form->addRow(new QLabel(tr("将依次测量主站到其余 %1 台所选设备的距离。").arg(snapshot.size()-1), &dlg));
    }
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    if (dlg.exec() != QDialog::Accepted || !ready()) return;
    const auto key = anchor->currentData().toString();
    auto targets = snapshot.keys();
    if (check) targets = QStringList{peer->currentData().toString()};
    targets.removeAll(key);
    if (targets.isEmpty()) { status->setText(tr("主站与目标不能相同。")); return; }

    // Keep the same busy flag as the map while the ranging engine pumps Qt events.
    QScopedValueRollback<bool> busy(tunnelMeasuring_, true);
    QScopedValueRollback<QString> measuring(tunnelMeasuringKey_, key);
    QScopedValueRollback<QString> stage(tunnelRangeStage_, title);
    QProgressDialog progress(title, tr("停止"), 0, int(targets.size()), this);
    progress.setWindowModality(Qt::ApplicationModal);
    progress.setAutoClose(false);
    progress.setAutoReset(false);
    progress.setMinimumDuration(0);
    connect(&progress, &QProgressDialog::canceled, this, [this] {
      if (!uwbAutoSessionActive_) return;
      uwbAutoCancelled_ = true;
      if (uwbWaitLoop_) uwbWaitLoop_->quit();
    });
    const auto schedule = buildAnchoredAutoUwbSchedule(0, QVector<int>{1}, {}, 1);
    if (schedule.isEmpty()) { status->setText(tr("无法建立测距任务。")); return; }
    int success = 0;
    bool stopped = false;
    appendUwbLog(title + tr(" · 主站 %1，目标 %2 台").arg(key).arg(targets.size()), true);
    for (int i = 0; i < targets.size(); ++i) {
      const auto target = targets.at(i);
      const auto pair = QStringLiteral("%1 ↔ %2").arg(key, target);
      progress.setLabelText(pair);
      progress.setValue(i);
      const auto valid = [&] {
        return sock_ && sock_->state() == QAbstractSocket::ConnectedState && !calibrationSessionActive_ &&
               available(key, snapshot.value(key)) && available(target, snapshot.value(target));
      };
      if (progress.wasCanceled() || !valid()) {
        stopped = true;
        status->setText(pair + (progress.wasCanceled() ? tr("：已停止") : tr("：设备状态改变，请重新选择。")));
        appendUwbLog(status->text(), true);
        break;
      }
      UwbAutoRunReport report;
      runAutoUwbRanging({snapshot.value(key), snapshot.value(target)}, 4, false, false, false,
                        schedule, title, check ? fusionChannel_ : 4, &report, [&](int, const QString& message) {
        progress.setLabelText(pair + QStringLiteral("\n") + message);
      });
      const double distance = report.rangesByGroup.value(schedule.front().group, -1.0);
      stopped = progress.wasCanceled() || report.cancelled || !report.completed || !valid();
      QString line = pair;
      if (stopped) line += tr("：测距中断或设备状态改变");
      else if (!std::isfinite(distance) || distance <= 0) line += tr("：未收到有效距离");
      else {
        ++success;
        line += tr("：实测 %1 m").arg(distance, 0, 'f', 3);
        if (check) line += tr(" · 参考 %1 m · 误差（实测 − 参考）%2 m")
            .arg(reference->value(), 0, 'f', 3).arg(distance - reference->value(), 0, 'f', 3);
      }
      status->setText(line);
      appendUwbLog(line, true);
      if (stopped) break;
    }
    progress.hide();
    if (!check) {
      status->setText((stopped ? tr("批量测距中断") : tr("批量测距完成")) +
                      tr(" · 成功 %1/%2，详情见测距日志。").arg(success).arg(targets.size()));
      appendUwbLog(status->text(), true);
    }
  };
  connect(verify, &QPushButton::clicked, this, [run] { run(true); });
  connect(batch, &QPushButton::clicked, this, [run] { run(false); });
}
