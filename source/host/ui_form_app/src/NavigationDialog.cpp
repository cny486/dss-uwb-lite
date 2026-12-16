#include "AppWindow.h"
#include "UwbView.h"

#include <QtWidgets>
#include <cmath>

void AppWindow::requestImu(const QString& key,int hz) {
    const auto ip=tunnelOnlineIps_.value(key);
    if(ip.isEmpty() || !lastSensors_.contains(ip) || tunnelKeyForIp(ip)!=key || !projectAllows(ip) ||
       tunnelConflictingKeys_.contains(key) || tunnelOtaBusy(key) || tunnelUuidUpdates_.contains(ip) ||
       tunnelDevices_.value(key).role!=TunnelRole::Robot) return;
    auto& imu=robotImu_[key];
    if(imu.deadline || hz<0 || hz>2000) return;
    auto nav=navigation_.constFind(key);
    if(nav!=navigation_.cend() && nav->active() && hz!=0) return;
    imu.pendingHz=hz;
    imu.deadline=QDateTime::currentMSecsSinceEpoch()+3000;
    imu.error.clear();
    QByteArray cmd("IMUC");
    cmd.append(char(hz & 255));
    cmd.append(char(hz >> 8));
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
    QDialog page(this);
    page.setWindowTitle(tr("IMU 标定与融合定位 · %1").arg(key));
    page.resize(480,560);
    connect(this,&AppWindow::workspaceChanged,&page,&QDialog::reject);
    auto* layout=new QHBoxLayout(&page);
    auto* left=new QVBoxLayout;
    layout->addLayout(left);
    auto* config=new QGroupBox(tr("① 起点与安装方向 · 标签中心"));
    left->addWidget(config);
    auto* form=new QFormLayout(config);
    auto field=[&](QString caption,double max) {
        auto* spin=new QDoubleSpinBox;
        spin->setRange(-max,max); spin->setDecimals(3); form->addRow(caption,spin); return spin;
    };
    auto* x=field("X (m)",1000000), *y=field("Y (m)",1000000), *yaw=field(tr("航向 (°) · +X 起逆时针"),360);
    auto* use=new QPushButton(tr("使用当前有效 UWB 位置")); form->addRow(use);
    const auto prefix="Navigation/"+key+"/";
    QSettings settings(workSettings(),QSettings::IniFormat);
    auto axis=[&](QString name,QString label,int fallback) {
        auto* box=new QComboBox;
        box->addItem(tr("自动（水平参考，非狗头识别）"),0);
        for(int i : {1,-1,2,-2,3,-3}) box->addItem(QString(i>0?"+":"-")+QString("XYZ")[std::abs(i)-1],i);
        box->setCurrentIndex(box->findData(settings.value(prefix+name,fallback).toInt()));
        form->addRow(label,box); return box;
    };
    auto* front=axis("frontV2",tr("前向参考轴"),0);
    if(front->currentIndex()<0) front->setCurrentIndex(0);
    auto* advanced=new QCheckBox(tr("高级：设置前向参考轴（重力自动对齐）"));
    form->addRow(advanced);
    const int axisRow=form->rowCount()-2;
    form->setRowVisible(axisRow,false);
    connect(advanced,&QCheckBox::toggled,&page,[=](bool on){form->setRowVisible(axisRow,on);});
    const int hz=robotImu_.value(key).selectedHz;
    auto* rate=new QLabel(tr("%1 Hz（在设备页修改）").arg(hz));
    form->addRow(tr("标定 / 上传 / 融合"),rate);
    auto* confirm=new QCheckBox(tr("已确认起点和参考轴的地图航向")); form->addRow(confirm);
    for(auto* spin:{x,y,yaw}) connect(spin,&QDoubleSpinBox::valueChanged,&page,[=]{confirm->setChecked(false);});
    connect(front,&QComboBox::currentIndexChanged,&page,[=]{confirm->setChecked(false);});
    auto* info=new QLabel; info->setWordWrap(true); info->setMinimumWidth(315); info->setTextFormat(Qt::PlainText);
    auto* progress=new QProgressBar; progress->setRange(0,5000);
    auto* calibrate=new QPushButton(tr("② 开始 / 重新静止标定（5 秒）"));
    auto* start=new QPushButton(tr("③ 开始融合定位"));
    auto* stop=new QPushButton(tr("停止融合定位"));
    auto* close=new QPushButton(tr("关闭窗口"));
    left->addWidget(calibrate); left->addWidget(progress); left->addWidget(info); left->addStretch();
    left->addWidget(start); left->addWidget(stop); left->addWidget(close);
    for(auto* button:page.findChildren<QPushButton*>()) button->setAutoDefault(false);
    if(navigation_.contains(key)) {
        const auto& nav=navigation_[key];
        if(nav.active()) { x->setValue(nav.displayed().x()); y->setValue(nav.displayed().y()); yaw->setValue(nav.heading()); }
    }
    auto valid=[&]{return tunnelOnlineIps_.value(key)==ip && tunnelKeyForIp(ip)==key && lastSensors_.contains(ip) &&
        !tunnelConflictingKeys_.contains(key) && !tunnelOtaBusy(key) && !tunnelUuidUpdates_.contains(ip) && projectAllows(ip) &&
        tunnelDevices_.value(key).role==TunnelRole::Robot;};
    auto fresh=[&]{const auto age=QDateTime::currentMSecsSinceEpoch()-tunnelFixes_.value(key).updatedMs;return age>=0 && age<3000;};
    connect(use,&QPushButton::clicked,&page,[&]{if(fresh()){auto p=tunnelFixes_.value(key).position;x->setValue(p.x());y->setValue(p.y());}});
    connect(calibrate,&QPushButton::clicked,&page,[&]{
        if(!valid() || robotImu_.value(key).deadline) return;
        auto& n=navigation_[key]; if(n.active()) return;
        n=RobotNavigation(); n.forward=front->currentData().toInt(); n.calibrationStart=QDateTime::currentMSecsSinceEpoch(); n.rate=hz;
        n.debug=imuDebug_;
        n.stage=RobotNavigation::Calibrating;
        requestImu(key,n.rate);
    });
    connect(start,&QPushButton::clicked,&page,[&]{
        if(!valid() || !confirm->isChecked() || !navigation_.contains(key)) return;
        auto& n=navigation_[key]; if(n.stage!=RobotNavigation::Ready) return;
        n.start({x->value(),y->value()},yaw->value(),QDateTime::currentMSecsSinceEpoch());
        if(!n.active()) return;
        settings.setValue(prefix+"frontV2",n.forward);
        n.ownsTracking=!tunnelTrackedRobots_.contains(key);
        showFusionLocalMap(); setTunnelRobotTracking(key,true);
        tunnelTabs_->setCurrentWidget(tunnelMapPage_); renderTunnelMap(true); page.accept();
    });
    connect(stop,&QPushButton::clicked,&page,[&]{
        stopNavigation(key);
        confirm->setChecked(false);
    });
    connect(close,&QPushButton::clicked,&page,&QDialog::accept);
    auto refresh=[&]{
        const auto now=QDateTime::currentMSecsSinceEpoch();
        RobotNavigation empty;
        auto& n=navigation_.contains(key)?navigation_[key]:empty;
        const auto imu=robotImu_.value(key);
        const bool ready=n.stage==RobotNavigation::Ready;
        if(ready && !config->property("axesSaved").toBool()) {
            settings.setValue(prefix+"frontV2",n.forward);
            config->setProperty("axesSaved",true);
        } else if(!ready) config->setProperty("axesSaved",false);
        config->setEnabled(!n.active()); use->setEnabled(fresh());
        front->setEnabled(n.stage==RobotNavigation::Idle || n.stage==RobotNavigation::Failed);
        calibrate->setEnabled(valid() && !imu.deadline && !n.active());
        stop->setEnabled(n.stage!=RobotNavigation::Idle); stop->setText(n.active()?tr("停止融合定位（保留 IMU 上传）"):tr("取消标定 / 更改安装配置"));
        start->setEnabled(valid() && ready && confirm->isChecked() && n.sampleFresh(now));
        progress->setValue(qBound(0,int(n.seconds*1000),5000));
        QString msg=!valid()?tr("设备不可用"):n.active()?n.status(now):
            imu.deadline?tr("正在设置采样率"):!imu.error.isEmpty()?imu.error:ready?tr("标定通过，请保持静止并确认起点"):
            !n.reason.isEmpty()?n.reason:tr("请保持站立静止 5 秒");
        msg+=tr("\n实测 %1 Hz · %2 g · %3 °/s").arg(n.actualHz,0,'f',1).arg(n.gNorm,0,'f',3).arg(n.gyroNorm,0,'f',2);
        auto axisName=[](int i){return QString(i>0?"+":"-")+QString("XYZ")[std::abs(i)-1];};
        if(ready || n.active()) msg+=tr("\n最近朝上轴 %1 · 航向参考 %2（水平投影）").arg(axisName(n.up),axisName(n.reference));
        if(n.active()) msg+=tr("\nX %1  Y %2 m").arg(n.displayed().x(),0,'f',2).arg(n.displayed().y(),0,'f',2);
        info->setText(msg);
    };
    QTimer timer; connect(&timer,&QTimer::timeout,&page,refresh); timer.start(100); refresh(); page.exec();
    if(navigation_.contains(key) && !navigation_[key].active()) navigation_.remove(key);
}
