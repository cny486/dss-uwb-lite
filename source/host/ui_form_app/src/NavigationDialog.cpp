#include "AppWindow.h"
#include "SessionArchive.h"
#include "UwbView.h"

#include <QtWidgets>
#include <cmath>
#include <chrono>

// Anchor the steady clock once. Wall-clock or NTP adjustments must not produce
// apparent sensor gaps, nor move a measurement into another replay interval.
qint64 AppWindow::navigationNow() {
    using namespace std::chrono;
    static const auto origin = steady_clock::now();
    static const qint64 epoch = QDateTime::currentMSecsSinceEpoch();
    return epoch + duration_cast<milliseconds>(steady_clock::now()-origin).count();
}

qint64 AppWindow::navigationWallTime(qint64 timestamp) {
    return timestamp ? QDateTime::currentMSecsSinceEpoch() - navigationNow() + timestamp : 0;
}

void AppWindow::requestImu(const QString& key,int hz,bool wide) {
    const auto ip=tunnelOnlineIps_.value(key);
    if(ip.isEmpty() || !lastSensors_.contains(ip) || tunnelKeyForIp(ip)!=key || !projectAllows(ip) ||
       tunnelConflictingKeys_.contains(key) || tunnelOtaBusy(key) || tunnelUuidUpdates_.contains(ip) ||
       tunnelDevices_.value(key).role!=TunnelRole::Robot) return;
    auto& imu=robotImu_[key];
    if(imu.deadline || hz<0 || hz>2000) return;
    auto nav=navigation_.constFind(key);
    if(nav!=navigation_.cend() && nav->active() && hz!=0) return;
    imu.pendingHz=hz;
    imu.deadline=navigationNow()+3000;
    imu.error.clear();
    QByteArray cmd("IMUC");
    cmd.append(char(hz & 255));
    cmd.append(char(hz >> 8));
    imu.wideRequest=wide && hz>0;
    if(imu.wideRequest) cmd.append(char(1)); // IMUC rate bit 16
    sendTunnelExactAt(ip,cmd,"tunnel-imu-"+ip);
    refreshRobotImu();
}

void AppWindow::stopNavigation(const QString& key) {
    auto nav=navigation_.find(key);
    if(nav==navigation_.end()) return;
    const bool owns=nav->ownsTracking;
    navigation_.erase(nav);
    if(owns) setTunnelRobotTracking(key,false);
    refreshRobotImu();
    if(!uwbView_->isHistoryDisplayed()) renderTunnelMap();
}

void AppWindow::openNavigation(const QString& key) {
    const auto ip=tunnelOnlineIps_.value(key);
    if(ip.isEmpty() || tunnelDevices_.value(key).role!=TunnelRole::Robot) return;
    const auto dialogName=QStringLiteral("RobotNavigationDialog");
    if(auto* existing=findChild<QDialog*>(dialogName,Qt::FindDirectChildrenOnly)) {
        existing->raise();
        existing->activateWindow();
        return;
    }
    auto* page=new QDialog(this);
    page->setObjectName(dialogName);
    page->setAttribute(Qt::WA_DeleteOnClose);
    page->setWindowTitle(tr("IMU 标定与融合定位 · %1").arg(key));
    page->resize(510,640);
    connect(this,&AppWindow::workspaceChanged,page,&QDialog::reject);
    auto* layout=new QHBoxLayout(page);
    auto* left=new QVBoxLayout;
    layout->addLayout(left);
    auto* config=new QGroupBox(tr("① 起点与安装方向 · 标签中心"));
    auto* form=new QFormLayout(config);
    // Keep the start/stop controls accessible when the advanced fields are expanded.
    auto* scroll=new QScrollArea;
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setWidget(config);
    left->addWidget(scroll,1);
    auto* live=new QRadioButton(tr("实时定位"));
    auto* segments=new QRadioButton(tr("分段定位（静止更新）"));
    live->setChecked(true);
    form->addRow(live,segments);
    auto* fusion=new QCheckBox(tr("启用 UWB 纠偏"));
    fusion->setChecked(true); form->addRow(fusion);
    if(RobotNavigation::autoFallback) {
        fusion->setText(tr("正常定位时启用 UWB 纠偏"));
        auto* notice=new QLabel(tr("IMU 故障自动切换 UWB，即使未勾选纠偏。停车漂移过大时请保持静止，两轮有效测距确认后自动恢复。"));
        notice->setWordWrap(true);
        form->addRow(notice);
    }
    auto field=[&](QString caption,double max) {
        auto* spin=new QDoubleSpinBox;
        spin->setRange(-max,max); spin->setDecimals(3); form->addRow(caption,spin); return spin;
    };
    auto* x=field("X (m)",1000000), *y=field("Y (m)",1000000), *yaw=field(tr("狗头航向 (°)"),360);
    auto* use=new QPushButton(tr("使用当前有效 UWB 位置"));
    use->setCheckable(true);
    form->addRow(use);
    auto* hint = new QLabel(tr("狗头沿地图 +X 填 0°，沿 +Y 填 90°，逆时针为正。自动参考无法识别狗头。分段定位在停车后累计 IMU 位移，低可信估算也会显示。启用纠偏后，停稳等待有效 UWB。"));
    hint->setWordWrap(true);
    form->addRow(hint);
    const auto prefix="Navigation/"+key+"/";
    auto* settings=new QSettings(workSettings(),QSettings::IniFormat,page);
    auto axis=[&](QString name,QString label,int fallback) {
        auto* box=new QComboBox;
        box->addItem(tr("自动（水平参考，非狗头识别）"),0);
        for(int i : {1,-1,2,-2,3,-3}) box->addItem(QString(i>0?"+":"-")+QString("XYZ")[std::abs(i)-1],i);
        box->setCurrentIndex(box->findData(settings->value(prefix+name,fallback).toInt()));
        form->addRow(label,box); return box;
    };
    auto* advanced=new QCheckBox(tr("高级：设置 IMU 参考轴和安装偏角"));
    form->addRow(advanced);
    auto* front=axis("frontV2",tr("前向参考轴"),0);
    if(front->currentIndex()<0) front->setCurrentIndex(0);
    auto* mounting=field(tr("安装偏角 (°)"),180);
    const double savedAngle=settings->value(prefix+"mountingDeg",0).toDouble();
    if(std::abs(savedAngle)<=180) mounting->setValue(savedAngle);
    auto* mountingHint=new QLabel(tr("俯视，从参考轴水平投影转到狗头，逆时针为正，顺时针为负。同向填 0°。更换参考轴后偏角归零。"));
    mountingHint->setWordWrap(true);
    form->addRow(mountingHint);
    auto showInstallation=[=](bool on){
        form->setRowVisible(front,on);
        form->setRowVisible(mounting,on);
        form->setRowVisible(mountingHint,on);
    };
    const int hz=robotImu_.value(key).selectedHz;
    auto* rate=new QLabel(tr("%1 Hz（在设备页修改）").arg(hz));
    form->addRow(tr("标定 / 上传 / 融合"),rate);
    auto* confirm=new QCheckBox(tr("已确认起点、狗头航向、参考轴和安装偏角"));
    left->addWidget(confirm);
    for(auto* spin:{x,y,yaw,mounting}) connect(spin,&QDoubleSpinBox::valueChanged,page,[=]{confirm->setChecked(false);});
    connect(front,&QComboBox::currentIndexChanged,page,[=]{mounting->setValue(0); confirm->setChecked(false);});
    auto* info=new QLabel; info->setWordWrap(true); info->setMinimumWidth(315); info->setTextFormat(Qt::PlainText);
    auto* progress=new QProgressBar; progress->setRange(0,5000);
    auto* calibrate=new QPushButton(tr("② 开始 / 重新静止标定（5 秒）"));
    auto* start=new QPushButton(tr("③ 开始定位"));
    auto* stop=new QPushButton(tr("停止融合定位"));
    auto* close=new QPushButton(tr("关闭窗口"));
    left->addWidget(calibrate); left->addWidget(progress); left->addWidget(info);
    left->addWidget(start);
    auto* controls=new QHBoxLayout;
    controls->addWidget(stop); controls->addWidget(close);
    left->addLayout(controls);
    for(auto* button:page->findChildren<QPushButton*>()) button->setAutoDefault(false);
    if(navigation_.contains(key)) {
        const auto& nav=navigation_[key];
        segments->setChecked(nav.segmented);
        fusion->setChecked(nav.useUwb);
        if(nav.active()) {
            front->setCurrentIndex(front->findData(nav.forward));
            mounting->setValue(nav.mountingDeg);
            x->setValue(nav.displayed().x()); y->setValue(nav.displayed().y()); yaw->setValue(nav.heading());
        }
    }
    advanced->setChecked(mounting->value()!=0 || front->currentData().toInt()!=0);
    showInstallation(advanced->isChecked());
    connect(advanced,&QCheckBox::toggled,page,[=](bool on){
        showInstallation(on);
        if(on) QTimer::singleShot(0,page,[=]{scroll->ensureWidgetVisible(mountingHint);});
    });
    auto valid=[this,key,ip]{return tunnelOnlineIps_.value(key)==ip && tunnelKeyForIp(ip)==key && lastSensors_.contains(ip) &&
        !tunnelConflictingKeys_.contains(key) && !tunnelOtaBusy(key) && !tunnelUuidUpdates_.contains(ip) && projectAllows(ip) &&
        tunnelDevices_.value(key).role==TunnelRole::Robot;};
    auto fresh=[this,key]{
        const auto fix=tunnelFixes_.constFind(key);
        if(fix==tunnelFixes_.cend()) return false;
        const auto age=QDateTime::currentMSecsSinceEpoch()-fix->updatedMs;
        return age>=0 && age<3000 && !tunnelFixExpired(key,*fix);
    };
    // Request one fix. Never keep replacing coordinates while the user reviews them.
    auto takeFix=[=]{
        const auto p=tunnelFixes_.value(key).position;
        use->setChecked(false);
        x->setValue(p.x());
        y->setValue(p.y());
    };
    for(auto* spin:{x,y}) {
        auto cancelRequest=[use]{use->setChecked(false);};
        connect(spin,&QDoubleSpinBox::valueChanged,page,cancelRequest);
        if(auto* edit=spin->findChild<QLineEdit*>())
            connect(edit,&QLineEdit::textEdited,page,cancelRequest);
    }
    connect(use,&QPushButton::toggled,page,[=](bool waiting){
        confirm->setEnabled(!waiting);
        use->setText(waiting?tr("等待下一次有效 UWB 位置（点击取消）"):tr("使用当前有效 UWB 位置"));
    });
    connect(use,&QPushButton::clicked,page,[=](bool waiting){
        if(waiting && valid() && fresh()) takeFix();
    });
    if(!navigation_.contains(key) && valid() && fresh()) takeFix();
    connect(calibrate,&QPushButton::clicked,page,[=]{
        if(!valid() || robotImu_.value(key).deadline) return;
        auto& n=navigation_[key]; if(n.active()) return;
        n=RobotNavigation(); n.forward=front->currentData().toInt(); n.calibrationStart=navigationNow(); n.rate=robotImu_.value(key).selectedHz;
        n.mountingDeg=mounting->value();
        confirm->setChecked(false);
        n.segmented=segments->isChecked(); n.useUwb=fusion->isChecked();
        n.debug=imuDebug_;
        n.setDeviceContext(key, true, false);
        n.setPredictionLimitMs(settings->value("Navigation/predictionMs",10000).toLongLong());
        n.stage=RobotNavigation::Calibrating;
        front->setEnabled(false);
        mounting->setEnabled(false);
        requestImu(key,n.rate);
    });
    connect(start,&QPushButton::clicked,page,[=]{
        if(!valid() || robotImu_.value(key).deadline || use->isChecked() || !confirm->isChecked() || !navigation_.contains(key)) return;
        auto& n=navigation_[key]; if(n.stage!=RobotNavigation::Ready) return;
        n.segmented=segments->isChecked(); n.useUwb=fusion->isChecked();
        if(segments->isChecked() && n.rate<20) {
            QMessageBox::information(page,tr("分段定位"),tr("请先取消标定，在设备页设置至少 20 Hz，再重新标定。建议 200 Hz。"));
            return;
        }
        n.mountingDeg=mounting->value();
        n.start({x->value(),y->value()},yaw->value(),navigationNow());
        if(!n.active()) return;
        const auto message=tr("[IMU] 启动 %1 · %2 · UWB %3 · 朝上轴 %4 · 参考轴 %5 · 安装偏角 %6° · 狗头 %7° · 起点 (%8,%9) m · %10 Hz")
            .arg(key,n.segmented?tr("分段"):tr("实时"),n.useUwb?tr("开"):tr("关"))
            .arg(n.up).arg(n.reference).arg(n.mountingDeg).arg(n.heading())
            .arg(n.reliable.x()).arg(n.reliable.y()).arg(n.rate);
        appendLog(message);
        if(auto* archive=SessionArchive::instance()) archive->operation(message);
        settings->setValue(prefix+"frontV2",n.forward);
        settings->setValue(prefix+"mountingDeg",n.mountingDeg);
        n.ownsTracking=n.useUwb && !tunnelTrackedRobots_.contains(key);
        showFusionLocalMap();
        if(n.useUwb) setTunnelRobotTracking(key,true);
        tunnelTabs_->setCurrentWidget(tunnelMapPage_); renderTunnelMap(true); page->accept();
    });
    connect(stop,&QPushButton::clicked,page,[=]{
        const auto nav=navigation_.constFind(key);
        if(nav!=navigation_.cend() && nav->segmented && nav->segment.pending &&
           QMessageBox::question(page,tr("停止定位"),tr("当前运动段尚未完成，停止将丢弃未结算位移。仍要停止吗？"),
                                 QMessageBox::Yes|QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes) return;
        stopNavigation(key);
        use->setChecked(false); confirm->setChecked(false);
    });
    connect(close,&QPushButton::clicked,page,&QDialog::accept);
    auto refresh=[=]{
        const auto now=navigationNow();
        RobotNavigation empty;
        auto& n=navigation_.contains(key)?navigation_[key]:empty;
        const auto imu=robotImu_.value(key);
        const bool ready=n.stage==RobotNavigation::Ready;
        if(ready && !config->property("axesSaved").toBool()) {
            settings->setValue(prefix+"frontV2",n.forward);
            settings->setValue(prefix+"mountingDeg",n.mountingDeg);
            config->setProperty("axesSaved",true);
        } else if(!ready) config->setProperty("axesSaved",false);
        const bool available=valid();
        const bool canTake=available && fresh();
        const bool canWait=available && tunnelTrackedRobots_.contains(key);
        config->setEnabled(!n.active());
        confirm->setEnabled(!n.active() && !use->isChecked());
        const bool unlocked=n.stage!=RobotNavigation::Calibrating && !n.active();
        mounting->setEnabled(unlocked);
        live->setEnabled(unlocked); segments->setEnabled(unlocked); fusion->setEnabled(unlocked);
        use->setEnabled(canTake || canWait);
        if(use->isChecked()) {
            if(canTake) takeFix();
            else if(!canWait) use->setChecked(false);
        }
        rate->setText(imu.selectedHz<20 ? tr("%1 Hz · 停车修正需 ≥20 Hz，建议 200 Hz").arg(imu.selectedHz)
                                       : tr("%1 Hz（在设备页修改）").arg(imu.selectedHz));
        front->setEnabled(n.stage==RobotNavigation::Idle || n.stage==RobotNavigation::Failed);
        calibrate->setEnabled(available && !imu.deadline && !n.active());
        stop->setEnabled(n.stage!=RobotNavigation::Idle); stop->setText(n.active()?tr("停止定位（保留 IMU 上传）"):tr("取消标定 / 更改安装配置"));
        start->setEnabled(available && !imu.deadline && n.canStart(now) && !use->isChecked() && confirm->isChecked());
        progress->setValue(ready || n.stage==RobotNavigation::Running ? 5000 :
                           n.stage==RobotNavigation::Calibrating ? qBound(0,int(n.seconds*1000),4950) : 0);
        QString msg=!available?tr("设备不可用"):n.active()?n.status(now):
            imu.deadline?tr("正在设置采样率"):!imu.error.isEmpty()?imu.error:
            n.waitingForImu()?tr("等待 IMU 数据补齐，请保持静止"):
            ready && !n.canStart(now)?tr("等待最新 IMU 数据，请保持静止"):
            ready?tr("标定通过，请保持静止并确认起点"):
            !n.reason.isEmpty()?n.reason:tr("请保持站立静止 5 秒");
        msg+=tr("\n实测 %1 Hz · %2 g · %3 °/s").arg(n.actualHz,0,'f',1).arg(n.gNorm,0,'f',3).arg(n.gyroNorm,0,'f',2);
        auto axisName=[](int i){return QString(i>0?"+":"-")+QString("XYZ")[std::abs(i)-1];};
        if(ready || n.active()) msg+=tr("\n朝上轴 %1 · 参考轴 %2 · 安装偏角 %3°")
            .arg(axisName(n.up),axisName(n.reference)).arg(mounting->value(),0,'f',3);
        if(n.active()) msg+=tr("\nX %1  Y %2 m").arg(n.displayed().x(),0,'f',2).arg(n.displayed().y(),0,'f',2);
        if(n.active() && n.inertial.lostPosition) msg+=RobotNavigation::autoFallback ?
            tr("\n独立 IMU 对照缺段，不影响 UWB 定位") : tr("\n纯 IMU 对照缺失位移，需重新标定");
        else if(n.active() && n.segmented) msg+=tr("\n实时 IMU 对照：%1, %2 m").arg(n.inertial.position.x(),0,'f',2).arg(n.inertial.position.y(),0,'f',2);
        else if(n.active()) msg+=tr("\n分段对照：%1 · %2, %3 m").arg(n.segment.status).arg(n.segmentImu.x(),0,'f',2).arg(n.segmentImu.y(),0,'f',2);
        info->setText(msg);
    };
    auto* timer=new QTimer(page);
    connect(timer,&QTimer::timeout,page,refresh);
    connect(page,&QDialog::finished,page,[this,key,page,timer]{
        timer->stop();
        page->setObjectName(QString());
        auto nav=navigation_.find(key);
        if(nav!=navigation_.end() && !nav->active()) navigation_.erase(nav);
    });
    timer->start(100);
    refresh();
    // Let an in-flight ranging loop unwind so the next round can start.
    page->open();
}
