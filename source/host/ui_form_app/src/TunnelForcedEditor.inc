#include <QDoubleSpinBox>
#include <QTableWidget>

template<class Devices,class Conflicts,class Duplicates>
static tunnel_forced::Sites forcedSites(const Devices& devices,const Conflicts& conflicts,const Duplicates& duplicates)
{
  tunnel_forced::Sites sites;
  for(auto it=devices.cbegin();it!=devices.cend();++it) {
    using Role=decltype(it->role);
    if(it->role!=Role::InitialAnchor && it->role!=Role::AdvancingAnchor) continue;
    sites[it.key()]={it->position,it->role==Role::InitialAnchor,it->confirmed && !it->positionExpired,
      !conflicts.contains(it.key()) && !duplicates.contains(it.key())};
  }
  return sites;
}

QPushButton* AppWindow::forcedTunnelButton()
{
  using namespace tunnel_forced;
  auto* button=new QPushButton;
  button->setObjectName("forcedTunnel");
  const auto refresh=[this,button] {
    const auto c=load(workSettings());
    button->setText(c.enabled?tr("强制隧道 · 开 · %1 m").arg(c.width):tr("强制隧道 · 关"));
    button->setStyleSheet(c.enabled?"QPushButton{background:#086659;color:white;padding:6px;}":"");
    button->setToolTip(c.enabled?tr("辅助宽度、直线和拐点暂不参与推进定位"):tr("沿直墙布设与折线交点设置"));
  };
  refresh();
  connect(this,&AppWindow::workspaceChanged,button,refresh);
  connect(button,&QPushButton::clicked,this,[this,refresh]{
    if(tunnelMeasuring_ || remeasureDialog_) { QMessageBox::information(this,tr("强制隧道"),tr("请等待当前测量结束。")); return; }
    const auto epoch=projectEpoch_;
    const auto c=load(workSettings());
    const auto sites=forcedSites(tunnelDevices_,tunnelConflictingKeys_,tunnelDuplicateUuidKeys_);
    QDialog dlg(this); dlg.setWindowTitle(tr("强制隧道 · 推进基站"));
    auto* layout=new QVBoxLayout(&dlg);
    auto* enabled=new QCheckBox(tr("启用强制隧道（暂停辅助宽度、直线和拐点，不改已有坐标）"));
    enabled->setChecked(c.enabled); layout->addWidget(enabled);
    auto* hint=new QLabel(tr("选左侧墙上两台已确认初始站，按起点 → 前方站确定方向。宽度为两侧天线的水平垂距。\n按站号递增推进。交点按先测站、可选对侧站填写；转角必填。折线请逐站测量。"));
    hint->setWordWrap(true); layout->addWidget(hint);
    auto* form=new QFormLayout; layout->addLayout(form);
    QStringList anchors,targets;
    for(auto i=sites.begin();i!=sites.end();++i) {
      if(!i->valid) continue;
      if(!i->initial) targets<<i.key();
      else if(i->confirmed) anchors<<i.key();
    }
    const auto picker=[](const QStringList& keys,const QString& value){
      auto* box=new QComboBox; box->addItem(QObject::tr("未选"),QString());
      for(const auto& k:keys) box->addItem(k,k);
      if(!value.isEmpty() && !keys.contains(value)) box->addItem(QObject::tr("失效：")+value,value);
      box->setCurrentIndex(std::max(0,box->findData(value))); return box;
    };
    auto* start=picker(anchors,c.start); auto* forward=picker(anchors,c.forward);
    form->addRow(tr("左侧起点"),start); form->addRow(tr("同侧前方站"),forward);
    auto* width=new QDoubleSpinBox; width->setDecimals(3); width->setRange(0,500); width->setSuffix(" m"); width->setValue(c.width);
    form->addRow(tr("有效宽度"),width);
    auto* sides=new QTableWidget(targets.size(),2); sides->setHorizontalHeaderLabels({tr("推进站 UUID"),tr("沿推进方向看")});
    sides->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch); layout->addWidget(sides,2);
    QMap<QString,QComboBox*> choices;
    for(int i=0;i<targets.size();++i) {
      const auto k=targets[i]; auto* item=new QTableWidgetItem(k); item->setFlags(Qt::ItemIsEnabled); sides->setItem(i,0,item);
      auto* box=new QComboBox; box->addItems({tr("待指定（不可测）"),tr("左侧"),tr("右侧")});
      const int side=c.sides.value(k,tunnelDevices_.value(k).routeSide);
      box->setCurrentIndex(side==0 || side==1 ? side+1 : 0); sides->setCellWidget(i,1,box); choices[k]=box;
    }
    auto* turns=new QTableWidget(0,4); turns->setHorizontalHeaderLabels({tr("第一交点"),tr("对侧交点（可选）"),tr("转向"),tr("转角 °")});
    turns->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch); layout->addWidget(turns,1);
    auto add=[&](const Corner& t){
      const int i=turns->rowCount(); turns->insertRow(i);
      turns->setCellWidget(i,0,picker(targets,t.first)); turns->setCellWidget(i,1,picker(targets,t.second));
      auto* direction=new QComboBox; direction->addItems({tr("左转"),tr("右转")}); direction->setCurrentIndex(t.degrees>0); turns->setCellWidget(i,2,direction);
      auto* angle=new QDoubleSpinBox; angle->setRange(0,179.9); angle->setDecimals(1); angle->setValue(std::abs(t.degrees)); turns->setCellWidget(i,3,angle);
    };
    for(const auto& t:c.turns) add(t);
    auto* buttons=new QDialogButtonBox(QDialogButtonBox::Cancel); layout->addWidget(buttons);
    connect(buttons,&QDialogButtonBox::rejected,&dlg,&QDialog::reject);
    connect(buttons->addButton(tr("添加交点"),QDialogButtonBox::ActionRole),&QPushButton::clicked,&dlg,[&]{add({});});
    connect(buttons->addButton(tr("删除末行"),QDialogButtonBox::ActionRole),&QPushButton::clicked,&dlg,[&]{if(turns->rowCount())turns->removeRow(turns->rowCount()-1);});
    connect(buttons->addButton(tr("检查并应用"),QDialogButtonBox::AcceptRole),&QPushButton::clicked,&dlg,[&]{
      if(epoch!=projectEpoch_ || tunnelMeasuring_ || remeasureDialog_) {dlg.reject();return;}
      Config next; next.enabled=enabled->isChecked(); next.width=width->value();
      next.start=start->currentData().toString(); next.forward=forward->currentData().toString();
      for(auto i=choices.begin();i!=choices.end();++i) next.sides[i.key()]=i.value()->currentIndex()-1;
      for(int i=0;i<turns->rowCount();++i) {
        const auto box=[&](int col){return qobject_cast<QComboBox*>(turns->cellWidget(i,col));};
        next.turns.append(Corner{box(0)->currentData().toString(),box(1)->currentData().toString(),
          (box(2)->currentIndex()?1:-1)*qobject_cast<QDoubleSpinBox*>(turns->cellWidget(i,3))->value()});
      }
      const auto issue=validate(next,forcedSites(tunnelDevices_,tunnelConflictingKeys_,tunnelDuplicateUuidKeys_));
      if(next.enabled && !issue.isEmpty()) {QMessageBox::warning(&dlg,dlg.windowTitle(),issue);return;}
      QSettings ini(workSettings(),QSettings::IniFormat); ini.setValue(storageKey,encode(next)); ini.sync();
      invalidateTunnelRouteCandidates(); refresh();
      if(ini.status()!=QSettings::NoError) {QMessageBox::warning(&dlg,dlg.windowTitle(),tr("工程配置写入失败，请检查目录权限。"));return;}
      dlg.accept(); refreshTunnelDevices(); renderTunnelMap();
    });
    dlg.resize(700,560); dlg.exec();
  });
  return button;
}
