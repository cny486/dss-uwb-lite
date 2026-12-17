#include <QDoubleSpinBox>
#include <QHeaderView>
#include <memory>

void AppWindow::installFusionStations(QVBoxLayout* layout)
{
  if (!layout || !layout->parentWidget()) return;
  QWidget* parent = layout->parentWidget();
  auto* title = new QHBoxLayout;
  title->addWidget(new QLabel(tr("推进基站"),parent));
  title->addSpacing(12);
  title->addWidget(new QLabel(tr("天线高度"),parent));
  auto* height = new QDoubleSpinBox(parent);
  height->setObjectName("advancingHeight");
  height->setRange(0,999.99);
  height->setDecimals(2);
  height->setSingleStep(0.1);
  height->setSuffix(tr(" m"));
  height->setToolTip(tr("用于下一次推进基站定位；不改变已确认基站和机器狗的高度。"));
  height->setValue(QSettings(workSettings(),QSettings::IniFormat).value("Fusion/advancingHeight",0.0).toDouble());
  connect(height,&QDoubleSpinBox::valueChanged,height,[this](double value){
    QSettings(workSettings(),QSettings::IniFormat).setValue("Fusion/advancingHeight",value);
  });
  title->addWidget(height);
  title->addStretch();
  layout->addLayout(title);
  auto* table = new QTableWidget(0,4,parent);
  table->setObjectName("advancingNodeList");
  table->setAccessibleName(tr("在线推进基站节点"));
  table->setHorizontalHeaderLabels({tr("设备 UUID"),tr("分工"),tr("操作"),tr("进度")});
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setSelectionBehavior(QAbstractItemView::SelectRows);
  table->setSelectionMode(QAbstractItemView::SingleSelection);
  table->setShowGrid(false);
  table->setFrameShape(QFrame::NoFrame);
  table->setWordWrap(false);
  table->verticalHeader()->hide();
  table->verticalHeader()->setDefaultSectionSize(table->fontMetrics().height()+16);
  table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft|Qt::AlignVCenter);
  table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
  table->horizontalHeader()->setSectionResizeMode(3,QHeaderView::Stretch);
  table->horizontalHeader()->setMinimumSectionSize(table->fontMetrics().horizontalAdvance(tr("等待定位"))+8);
  table->setMinimumHeight(135);
  table->setStyleSheet(QStringLiteral("QTableWidget#advancingNodeList,QTableWidget#advancingNodeList QHeaderView::section {background:transparent;border:none;padding:2px;} QTableWidget#advancingNodeList QPushButton {min-height:0; padding:1px 6px; margin:2px; border-radius:8px;}"));
  layout->addWidget(table,1);
  auto* empty = new QLabel(tr("暂无在线设备"),parent);
  layout->addWidget(empty);
  struct Pending { QString key,ip; qint64 candidate=0; double height=0; bool running=false; };
  auto pending=std::make_shared<Pending>();
  const auto robotBusy=[this]{return tunnelMeasuring_ && tunnelTrackedRobots_.contains(tunnelMeasuringKey_);};
  const auto blocked=[this]{return calibrationSessionActive_ || fusionRowsRunning_ || singleUwbMeasureWait_.active ||
      !tunnelUuidUpdates_.isEmpty() || !otaActiveBatchTargets_.isEmpty();};
  const auto execute=[this,pending,blocked,robotBusy](QString key,QString ip,double z,qint64 candidate){
    if(pending->running || !sock_ || sock_->state()!=QAbstractSocket::ConnectedState ||
       !lastSensors_.contains(ip) || tunnelOnlineIps_.value(key)!=ip || tunnelKeyForIp(ip)!=key ||
       !tunnelDevices_.contains(key)) return;
    const auto d=tunnelDevices_.value(key);
    if(d.role==TunnelRole::Robot && tunnelTrackedRobots_.contains(key))return;
    if(blocked() || tunnelConflictingKeys_.contains(key) || tunnelDuplicateUuidKeys_.contains(key) || tunnelOtaBusy(key))return;
    if(d.role==TunnelRole::Robot){if(!tunnelMeasuring_&&!uwbAutoSessionActive_)locateTunnelDevice(key);return;}
    if(d.role!=TunnelRole::AdvancingAnchor || (d.confirmed && !d.canRelocate) || tunnelFixes_.value(key).updatedMs!=candidate)return;
    if(robotBusy()) {pending->key=key;pending->ip=ip;pending->height=z;pending->candidate=candidate;return;}
    if(tunnelMeasuring_||uwbAutoSessionActive_)return;
    pending->running=true;
    if(candidate)confirmTunnelAnchor(key);
    else {
      if(!d.confirmed && tunnelDevices_.value(key).height!=z){
        tunnelDevices_[key].height=z;
        saveTunnelDevices();
        tunnelDeviceRows_.clear();
        refreshTunnelDevices();
      }
      measureTunnelTarget(key,true);
    }
    pending->running=false;
    renderTunnelMap(true);
  };
  connect(this,&AppWindow::workspaceChanged,table,[pending]{pending->key.clear();});
  auto* timer=new QTimer(table);
  const auto update=[this,table,height,empty,pending,execute,blocked,robotBusy]{
    const bool connected=sock_ && sock_->state()==QAbstractSocket::ConnectedState;
    const QStringList ips=connected?tunnelDeviceRows_:QStringList{};
    if(!pending->key.isEmpty()&&!tunnelMeasuring_&&!uwbAutoSessionActive_){
      const QString key=pending->key;pending->key.clear();
      execute(key,pending->ip,pending->height,pending->candidate);
      return;
    }
    empty->setVisible(ips.isEmpty());
    height->setEnabled(!pending->running && pending->key.isEmpty());
    QStringList ids;
    for(const auto& ip:ips)ids<<ip+"/"+tunnelKeysByIp_.value(ip);
    if(table->property("stationIds").toStringList()!=ids){
      table->setProperty("stationIds",ids);
      table->setRowCount(0);table->setRowCount(ips.size());
      for(int row=0;row<ips.size();++row){
        const QString ip=ips.at(row),key=tunnelKeysByIp_.value(ip);
        for(int c:{0,1,3})table->setItem(row,c,new QTableWidgetItem);
        auto* controls=new QWidget(table);
        auto* actions=new QHBoxLayout(controls);
        actions->setContentsMargins(0,0,0,0);
        auto* action=new QPushButton(tr("开始定位"),controls);
        auto* realtime=new QCheckBox(tr("实时定位"),controls);
        actions->addWidget(action);
        actions->addWidget(realtime);
        table->setCellWidget(row,2,controls);
        connect(realtime,&QCheckBox::toggled,table,[this,key](bool enabled){
          setTunnelRobotTracking(key,enabled);
        });
        connect(action,&QPushButton::clicked,table,[this,pending,execute,ip,key,height]{
          if(!pending->key.isEmpty()&&!tunnelTrackedRobots_.contains(key))return;
          execute(key,ip,height->value(),tunnelFixes_.value(key).updatedMs);
        });
      }
    }
    int known=0,waiting=0,tracked=0;
    QStringList details;
    for(int row=0;row<ips.size();++row){
      const auto ip=ips.at(row),key=tunnelKeysByIp_.value(ip);
      const auto d=tunnelDevices_.value(key);
      const auto fix=tunnelFixes_.value(key);
      const bool robot=d.role==TunnelRole::Robot,initial=d.role==TunnelRole::InitialAnchor;
      const bool tracking=robot&&tunnelTrackedRobots_.contains(key);
      const bool candidate=d.role==TunnelRole::AdvancingAnchor&&(!d.confirmed||d.canRelocate)&&fix.updatedMs;
      const auto uuid=normalizeUuid6(ip_uuid_suffix_.value(ip));
      QString reason;
      if(tunnelOtaBusy(key))reason=tr("升级中");
      else if(tunnelUuidUpdates_.contains(ip))reason=tr("等待 UUID 回读");
      else if(uuid.size()!=6||key.isEmpty())reason=tr("等待 UUID");
      else if(tunnelConflictingKeys_.contains(key)||tunnelDuplicateUuidKeys_.contains(key))reason=tr("地址冲突");
      else if(d.role==TunnelRole::Unknown)reason=tr("未识别 UUID");
      else if(initial)reason=d.confirmed?tr("已录入坐标"):tr("待录入坐标");
      else if(d.confirmed && !d.canRelocate)reason=tr("已确认坐标");
      QString status=reason;
      const auto message=tunnelMeasureMessages_.value(key);
      if(!key.isEmpty()&&pending->key==key)status=tr("等待当前测距结束");
      else if(!key.isEmpty()&&tunnelMeasuringKey_==key&&!networkStatus_.contains(key))status=tunnelRangeStage_;
      else if(status.isEmpty()){
        if(candidate)status=tr("待确认 · ")+fix.wallNote;
        else if(tracking)status=fix.updatedMs&&QDateTime::currentMSecsSinceEpoch()-fix.updatedMs>positionLifetimeMs?tr("位置过期"):tr("实时定位中");
        else if(!message.isEmpty())status=message.section('\n',0,0);
        else status=tr("等待定位");
      }
      const QString role=robot?tr("机器狗"):initial?tr("初始基站"):d.role==TunnelRole::AdvancingAnchor?tr("推进基站"):tr("未分工");
      table->item(row,0)->setText(uuid.isEmpty()?ip:uuid);
      table->item(row,0)->setToolTip(key+"\n"+ip);
      table->item(row,1)->setText(role);
      auto* controls=table->cellWidget(row,2);
      auto* action=controls->findChild<QPushButton*>();
      auto* realtime=controls->findChild<QCheckBox*>();
      const QSignalBlocker blocker(realtime);
      realtime->setVisible(robot);
      realtime->setChecked(tracking);
      const bool ready=reason.isEmpty()&&!blocked()&&!pending->running&&pending->key.isEmpty();
      const bool idle=!tunnelMeasuring_&&!uwbAutoSessionActive_;
      realtime->setEnabled(tracking || (ready && (idle || robotBusy())));
      action->setText(robot?tr("单次定位"):candidate?tr("确认坐标"):d.canRelocate?tr("重新定位"):tr("开始定位"));
      action->setEnabled(!tracking && ready && (idle || (!robot&&robotBusy())));
      const auto network=networkStatus_.value(key);
      if (reason.isEmpty() || initial || d.confirmed) status=network.label(status);
      QString detail=status;
      if(!network.detail().isEmpty())detail+='\n'+network.detail();
      if(d.confirmed||fix.updatedMs){
        const auto pos=d.confirmed?d.position:fix.position;
        detail+=tr("\nX %1 / Y %2 / Z %3 m").arg(pos.x(),0,'f',3).arg(pos.y(),0,'f',3).arg(d.height,0,'f',2);
      }
      if(!message.isEmpty())detail+='\n'+message;
      table->item(row,3)->setText(status);table->item(row,3)->setToolTip(detail);
      details<<key+" · "+status;
      if(d.confirmed)++known;
      if(candidate)++waiting;
      if(tracking)++tracked;
    }
    const auto summary=tr("在线 %1 台 | 已有坐标 %2 台 | 待确认 %3 台 | 跟踪 %4 台").arg(ips.size()).arg(known).arg(waiting).arg(tracked);
    if(uwbView_)uwbView_->setLocalizationStatus(summary,details.join('\n'));
  };
  connect(timer,&QTimer::timeout,table,update);
  timer->start(300);
  update();
}
