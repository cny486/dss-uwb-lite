#include <QStackedWidget>
#include <QFileDialog>
#include <QStandardPaths>
#include <QDir>
#include <QMenu>
#include <QJsonDocument>
#include <QDoubleSpinBox>
#include <QFontMetrics>

namespace {
QString fusionDeviceState(bool conflict, bool online) {
  return conflict ? QStringLiteral("地址冲突") : online ? QStringLiteral("在线") : QStringLiteral("离线");
}
}

void AppWindow::installFusionOperations() {
  auto* map = static_cast<QGridLayout*>(tunnelMapPage_->layout());
  uwbView_ = new UwbView(tunnelMapPage_);
  auto* view=uwbView_;
  map->removeWidget(tunnelPlot_);
  map->removeWidget(tunnelMapRangeStatus_);
  map->addWidget(view,0,0);
  auto* stack=view->findChild<QStackedWidget*>("fusionGraphs");
  auto* lab=view->findChild<QCheckBox*>("fusionLab");
  auto* planar=stack->widget(1);
  auto* graph=planar->layout()->itemAt(0)->widget();
  auto* local=new QWidget(planar);
  auto* grid=new QGridLayout(local);grid->setContentsMargins(0,0,0,0);
  grid->addWidget(tunnelPlot_,0,0);
  // renderTunnelMap creates one text item per device. Preserve the key across zoom/pan replots.
  connect(tunnelPlot_, &QCustomPlot::beforeReplot, this, [this] {
    const auto bounds = tunnelPlot_->axisRect()->rect();
    for (int i = 0; i < tunnelPlot_->itemCount(); ++i) {
      auto* label = qobject_cast<QCPItemText*>(tunnelPlot_->item(i));
      if (!label) continue;
      const auto key = label->text().section('\n', 0, 0);
      const auto device = tunnelDevices_.constFind(key);
      if (device == tunnelDevices_.cend()) continue;
      const auto pos = label->position->coords();
      const auto state = fusionDeviceState(tunnelConflictingKeys_.contains(key), tunnelOnlineIps_.contains(key));
      const auto detail = QStringLiteral("X %1  Y %2  Z %3 m · %4")
          .arg(pos.x(), 0, 'f', 2).arg(pos.y(), 0, 'f', 2).arg(device->height, 0, 'f', 2).arg(state);
      label->setText(key + '\n' + detail);
      const QFontMetrics metrics(label->font());
      const auto pixel = label->position->pixelPosition();
      const bool left = pixel.x() + std::max(metrics.horizontalAdvance(key), metrics.horizontalAdvance(detail)) + 10 > bounds.right();
      const bool below = pixel.y() - 2 * metrics.lineSpacing() - 6 < bounds.top();
      label->setTextAlignment(Qt::AlignLeft | Qt::AlignVCenter);
      label->setPositionAlignment((left ? Qt::AlignRight : Qt::AlignLeft) | (below ? Qt::AlignTop : Qt::AlignBottom));
      label->setPadding(QMargins(left ? 0 : 8, below ? 4 : 0, left ? 8 : 0, below ? 0 : 4));
    }
  });
  // The live planar page uses QCustomPlot, while the other views emit devicePointClicked.
  auto* click = new QTimer(local);
  click->setSingleShot(true);
  auto closeDetails = [this,click] {
    click->stop();
    if (auto* old=findChild<QMessageBox*>("fusionPointDetails")) {
      old->setObjectName(QString());
      old->close();
    }
  };
  connect(this,&AppWindow::workspaceChanged,view,closeDetails);
  connect(view,&UwbView::historyDisplayChanged,view,closeDetails);
  connect(stack,&QStackedWidget::currentChanged,view,closeDetails);
  connect(tunnelTabs_,&QTabWidget::currentChanged,view,closeDetails);
  connect(lab,&QCheckBox::toggled,view,closeDetails);
  const auto details=[this,view,closeDetails](QString key, QJsonObject point) {
    closeDetails();
    const bool history=view->isHistoryDisplayed();
    const bool localPoint=point.isEmpty();
    if (key.isEmpty()) {
      QMessageBox::information(this,tr("定位点详情"),tr("无法唯一识别该点，请放大定位图后重新选择。"));
      return;
    }
    const QString uuid=key.right(6);
    if (!history && !localPoint) {
      QString resolved;
      for (auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it) {
        if (it.key().right(6)!=uuid) continue;
        if (!resolved.isEmpty()) { resolved.clear(); break; }
        resolved=it.key();
      }
      if (!resolved.isEmpty() && (point["uuidDisplay"].toString().isEmpty() || point["uuidDisplay"].toString()==resolved)) key=resolved;
    }
    const auto device=tunnelDevices_.constFind(key);
    const auto fix=tunnelFixes_.constFind(key);
    const auto navigation=navigation_.constFind(key);
    const bool liveNav=!history && navigation!=navigation_.cend() && navigation->active() && device!=tunnelDevices_.cend() && device->role==TunnelRole::Robot;
    if (localPoint && (history || device==tunnelDevices_.cend() || (!liveNav && !device->confirmed && fix==tunnelFixes_.cend()))) return;
    if (!history && device!=tunnelDevices_.cend()) {
      const bool initial=device->role==TunnelRole::InitialAnchor;
      const bool robot=device->role==TunnelRole::Robot;
      if (localPoint) {
        const auto pos=liveNav?navigation->displayed():device->confirmed?device->position:fix->position;
        point["x"]=pos.x(); point["y"]=pos.y(); point["z"]=device->height;
      }
      point["initial"]=initial;
      point["uuidDisplay"]=key;
      if (device->confirmed) point["updatedMs"]=device->fixedAtMs;
      else if (fix!=tunnelFixes_.cend()) point["updatedMs"]=fix->updatedMs;
      if (robot) {
        point["role"]="robot";
        if(liveNav) point["updatedMs"]=(navigation->debug?navigation->received:navigation->lastGood);
        point["stale"]=liveNav?!navigation->fresh(QDateTime::currentMSecsSinceEpoch()):QDateTime::currentMSecsSinceEpoch()-point["updatedMs"].toInteger()>15000;
      } else if (device->role==TunnelRole::AdvancingAnchor) {
        point["role"]=device->confirmed?"station":"candidate";
        point["coordinateSource"]="advancing";
      }
    }
    const auto role=point["role"].toString();
    const bool initial=point["initial"].toBool();
    const auto type=initial?tr("初始基站"):role=="candidate"?tr("推进基站（待确认）"):
        role=="robot"?(point["stale"].toBool()?tr("机器狗（位置过期）"):tr("机器狗")):
        role=="station"?(point["coordinateSource"]=="advancing"?tr("推进基站（已确认）"):tr("基站")):tr("从机");
    const auto ms=point["updatedMs"].toInteger();
    const auto time=ms>0?QDateTime::fromMSecsSinceEpoch(ms).toString("yyyy-MM-dd HH:mm:ss"):tr("暂无记录");
    const auto identity=point["uuidDisplay"].toString(key);
    QStringList lines{tr("设备 UUID：%1").arg(identity.isEmpty()?uuid:identity)};
    if (identity.size()>6) lines<<tr("短 UUID：%1").arg(uuid);
    lines<<tr("类型：%1").arg(type)<<tr("X：%1 m     Y：%2 m     Z：%3 m")
        .arg(point["x"].toDouble(),0,'f',3).arg(point["y"].toDouble(),0,'f',3).arg(point["z"].toDouble(),0,'f',3)
        <<(history?tr("本轮出图时间：%1"):initial?tr("坐标录入时间：%1"):tr("上次定位时间：%1")).arg(time);
    auto* info=new QMessageBox(QMessageBox::Information,history?tr("历史定位点详情"):tr("定位点详情"),QString(),QMessageBox::Close,this);
    info->setObjectName("fusionPointDetails");
    info->setTextFormat(Qt::PlainText);
    info->setTextInteractionFlags(Qt::TextSelectableByMouse);
    info->setAttribute(Qt::WA_DeleteOnClose);
    info->setWindowModality(Qt::NonModal);
    if (!history) {
      const auto ip=tunnelOnlineIps_.value(key);
      lines<<tr("在线状态：%1").arg(fusionDeviceState(tunnelConflictingKeys_.contains(key),!ip.isEmpty()));
      const auto canFlash=[this,key,ip,epoch=projectEpoch_] {
        return !ip.isEmpty() && projectEpoch_==epoch && !uwbView_->isHistoryDisplayed() &&
            tunnelOnlineIps_.value(key)==ip && lastSensors_.contains(ip) && ip_uuid_display_.value(ip)==key &&
            projectAllows(ip) && !tunnelConflictingKeys_.contains(key) && !tunnelUuidUpdates_.contains(ip) &&
            !tunnelMeasuring_ && !tunnelOtaBusy(key);
      };
      if (canFlash()) {
        auto* flash=info->addButton(tr("闪灯核对"),QMessageBox::ActionRole);
        connect(flash,&QPushButton::clicked,this,[this,canFlash,ip] {
          if (canFlash()) sendTunnelExactAt(ip,QByteArrayLiteral("LED"),QStringLiteral("tunnel-row-led"));
          else QMessageBox::information(this,tr("闪灯核对"),tr("设备状态已改变或当前任务忙，请重新选择。"));
        });
      }
    }
    info->setText(lines.join('\n'));
    info->show();
  };
  connect(view,&UwbView::devicePointClicked,this,[this,view,details](const QString& uuid) {
    if (tunnelTabs_->currentWidget()!=tunnelMapPage_ || tunnelPlot_->isVisible()) return;
    QJsonObject point;
    for (const auto value:view->displayedDevicePoints()) {
      const auto p=value.toObject();
      if (p["uuid6"]!=uuid) continue;
      if (!point.isEmpty()) { point={}; break; }
      point=p;
    }
    details(point.isEmpty()?QString():uuid,point);
  });
  connect(tunnelPlot_,&QCustomPlot::mousePress,click,[click](QMouseEvent* e) {
    click->stop();
    click->setProperty("armed",e->button()==Qt::LeftButton);
    click->setProperty("start",e->pos());
  });
  connect(tunnelPlot_,&QCustomPlot::mouseMove,click,[click](QMouseEvent* e) {
    if ((e->pos()-click->property("start").toPoint()).manhattanLength()>4) click->setProperty("armed",false);
  });
  connect(tunnelPlot_,&QCustomPlot::mouseDoubleClick,click,[click](QMouseEvent*) {
    click->stop(); click->setProperty("armed",false);
  });
  connect(tunnelPlot_,&QCustomPlot::mouseRelease,click,[this,click](QMouseEvent* e) {
    if (!click->property("armed").toBool() || e->button()!=Qt::LeftButton) return;
    click->setProperty("armed",false);
    if ((e->pos()-click->property("start").toPoint()).manhattanLength()>4 || !tunnelPlot_->axisRect()->rect().contains(e->pos())) return;
    QStringList hits;
    for (int i=0;i<tunnelPlot_->itemCount();++i) {
      auto* text=qobject_cast<QCPItemText*>(tunnelPlot_->item(i));
      if (text && QLineF(text->position->pixelPosition(),e->position()).length()<=10)
        hits<<text->text().section('\n',0,0);
    }
    if (hits.isEmpty()) return;
    click->setProperty("key",hits.size()==1?hits.first():QString());
    click->start(QApplication::doubleClickInterval());
  });
  connect(click,&QTimer::timeout,local,[this,click,details] {
    if (tunnelPlot_->isVisible() && isActiveWindow()) details(click->property("key").toString(),{});
  });
  grid->addWidget(tunnelMapRangeStatus_,0,0,Qt::AlignLeft|Qt::AlignBottom);
  planar->layout()->addWidget(local);
  auto switchMap=[=]{bool remote=lab->isChecked()||view->isHistoryDisplayed();graph->setVisible(remote);local->setVisible(!remote);};
  connect(lab,&QCheckBox::toggled,view,switchMap);
  connect(view,&UwbView::historyDisplayChanged,view,switchMap);
  switchMap();
  connect(tunnelTabs_,&QTabWidget::currentChanged,view,[this](int){if(tunnelTabs_->currentWidget()!=tunnelMapPage_)uwbView_->hidePositioningControls();});
  connect(view,&UwbView::debugModeChanged,this,[this](bool enabled){uwbViewDebugEnabled_=enabled;appendUwbLog(enabled?tr("定位调试已启用"):tr("定位调试已关闭"),true);});
  auto* ops=view->findChild<QVBoxLayout*>("advancingStationControls");
  auto* apply=view->findChild<QPushButton*>("applyConstraint");
  auto* row=qobject_cast<QHBoxLayout*>(apply->parentWidget()->layout()->itemAt(1)->layout());
  auto* width=new QDoubleSpinBox; width->setObjectName("fusionPanelWidth");width->setRange(0,500);width->setSingleStep(0.1);
  QSettings cfg(workSettings(),QSettings::IniFormat);width->setValue(cfg.value("Fusion/width",0).toDouble());
  row->insertWidget(0,new QLabel(tr("约束宽度 (m)")));row->insertWidget(1,width);
  connect(apply,&QPushButton::clicked,this,[this,width]{
    QSettings(workSettings(),QSettings::IniFormat).setValue("Fusion/width",width->value());
    if(auto* box=findChild<QDoubleSpinBox*>("fusionSettingsWidth"))box->setValue(width->value());
  });
  auto* imuOnly=new QPushButton(tr("不可信定位 DEBUG · 仅 IMU"));
  imuOnly->setCheckable(true);
  imuOnly->setStyleSheet("QPushButton:checked {background:#ad5005;color:white;}");
  imuOnly->setToolTip(tr("所有机器狗仅展示独立惯性推算，不使用 UWB 纠偏，不限制漂移；仅供调试"));
  grid->addWidget(imuOnly,0,0,Qt::AlignRight|Qt::AlignBottom);
  connect(imuOnly,&QPushButton::toggled,this,[this](bool on){
    imuDebug_=on;
    for(auto& n:navigation_) n.debug=on;
    showFusionLocalMap(); renderTunnelMap(true);
  });
  connect(this,&AppWindow::workspaceChanged,imuOnly,[imuOnly]{imuOnly->setChecked(false);});
  auto* project=new QPushButton(tr("自由模式"));project->setObjectName("projectShortcut");row->addWidget(project);
  connect(project,&QPushButton::clicked,this,[this]{if(auto* page=tunnelTabs_->findChild<QWidget*>("fusionScanPage"))tunnelTabs_->setCurrentWidget(page);});
  view->beginNewMeasurementSession(workRoot().toStdString());
  auto* menu=view->findChild<QPushButton*>("fusionMore")->menu();
  menu->addAction(tr("机器狗 · IMU 标定与融合定位"),this,[this]{
    QStringList keys;
    for(const auto& key:tunnelOnlineIps_.keys()) if(tunnelDevices_.value(key).role==TunnelRole::Robot && !tunnelConflictingKeys_.contains(key)) keys<<key;
    keys.sort();
    if(keys.isEmpty()){QMessageBox::information(this,tr("IMU 标定"),tr("请先连接机器狗并设置设备角色。"));return;}
    const auto selected=keys.size()==1?keys.first():QInputDialog::getItem(this,tr("IMU 标定"),tr("选择机器狗"),keys,0,false);
    if(!selected.isEmpty()) openNavigation(selected);
  });
  menu->addAction(tr("返回实时平面图"),this,&AppWindow::showFusionLocalMap);
  menu->addAction(tr("保存当前定位快照"),view,[view]{view->archiveFusionMap();});
  installFusionStations(ops);
}

void AppWindow::showFusionLocalMap(){
  if(!uwbView_)return;
  uwbView_->findChild<QCheckBox*>("fusionLab")->setChecked(false);
  uwbView_->findChild<QStackedWidget*>("fusionGraphs")->setCurrentIndex(1);
  uwbView_->showLiveAdvancingStations();
}

void AppWindow::syncFusionMap(){
  if(!uwbView_)return;
  QJsonArray points,anchors;
  std::vector<uwb::Vec3> xyz;std::vector<uint32_t> addresses;
  QVariantMap states;
  auto keys=tunnelDevices_.keys();keys.sort();
  for(const auto& key:keys){
    const auto d=tunnelDevices_.value(key);const auto fix=tunnelFixes_.constFind(key);
    const auto nav=navigation_.constFind(key);
    const bool navigating=d.role==TunnelRole::Robot && nav!=navigation_.cend() && nav->active();
    if(imuDebug_ && d.role==TunnelRole::Robot && !navigating) continue;
    if((!navigating && !d.confirmed && fix==tunnelFixes_.cend())||tunnelConflictingKeys_.contains(key))continue;
    bool ok=false;const auto uuid=key.right(6).toUpper();const auto addr=uuid.toUInt(&ok,16);if(!ok)continue;
    states.insert(uuid, fusionDeviceState(false, tunnelOnlineIps_.contains(key)));
    const auto pos=navigating?nav->displayed():d.confirmed?d.position:fix->position;
    const bool robot=d.role==TunnelRole::Robot;
    QJsonObject item{{"uuid",uuid},{"x",pos.x()},{"y",pos.y()},{"z",d.height},{"confirmed",d.confirmed},{"robot",robot},{"stale",robot&&fix!=tunnelFixes_.cend()&&QDateTime::currentMSecsSinceEpoch()-fix->updatedMs>15000}};
    if(navigating) {
      item["stale"]=!nav->fresh(QDateTime::currentMSecsSinceEpoch());
      item["updatedMs"]=(nav->debug?nav->received:nav->lastGood);
    }
    if(d.confirmed&&!robot){anchors.append(item);xyz.emplace_back(pos.x(),pos.y(),d.height);addresses.push_back(addr);}
    if(d.role!=TunnelRole::InitialAnchor)points.append(item);
  }
  const bool statesChanged = uwbView_->property("fusionDeviceStates").toMap() != states;
  if (statesChanged) uwbView_->setProperty("fusionDeviceStates", states);
  const auto sig=QJsonDocument(anchors).toJson(QJsonDocument::Compact);
  if(uwbView_->property("stationSignature").toByteArray()!=sig){
    uwbView_->setProperty("stationSignature",sig);
    uwbView_->setStations(xyz,addresses);uwbViewConfigApplied_=!xyz.empty();
    if(!uwbView_->isHistoryDisplayed())uwbView_->showLiveAdvancingStations();
  } else if (statesChanged && !uwbView_->isHistoryDisplayed()) {
    uwbView_->showLiveAdvancingStations();
  }
  uwbView_->setAdvancingStations(points);
}
