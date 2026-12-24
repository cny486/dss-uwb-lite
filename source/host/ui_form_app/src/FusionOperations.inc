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
  tunnelMapZoom_ = new TunnelMapZoom(tunnelPlot_, local);
  grid->addWidget(tunnelMapZoom_, 1, 0);
  grid->setRowStretch(0, 1);
  // Keep the full device key independent of the visible suffix across zoom/pan replots.
  connect(tunnelPlot_, &QCustomPlot::afterLayout, this, [this] {
    static const QRegularExpression deviceUuid(QStringLiteral("^DSS-UWB-[BD]-[0-9]{6}$"));
    const auto bounds = tunnelPlot_->axisRect()->rect();
    for (int i = 0; i < tunnelPlot_->itemCount(); ++i) {
      auto* label = qobject_cast<QCPItemText*>(tunnelPlot_->item(i));
      if (!label) continue;
      const auto key = label->property("deviceKey").toString();
      const auto device = tunnelDevices_.constFind(key);
      if (device == tunnelDevices_.cend()) continue;
      const auto pos = label->position->coords();
      const auto state = fusionDeviceState(tunnelConflictingKeys_.contains(key), tunnelOnlineIps_.contains(key));
      const auto detail = QStringLiteral("X %1  Y %2  Z %3 m · %4")
          .arg(pos.x(), 0, 'f', 2).arg(pos.y(), 0, 'f', 2).arg(device->height, 0, 'f', 2).arg(state);
      const auto title = deviceUuid.match(key).hasMatch() ? key.right(6) : key;
      label->setText(title + '\n' + detail);
      const QFontMetrics metrics(label->font());
      const auto pixel = label->position->pixelPosition();
      const int margin = tunnelMapLayers_==CurrentMap ? 8 : 14;
      const bool left = pixel.x() + std::max(metrics.horizontalAdvance(title), metrics.horizontalAdvance(detail)) + margin > bounds.right();
      const bool below = pixel.y() - 2 * metrics.lineSpacing() - 6 < bounds.top();
      label->setTextAlignment(Qt::AlignLeft | Qt::AlignVCenter);
      label->setPositionAlignment((left ? Qt::AlignRight : Qt::AlignLeft) | (below ? Qt::AlignTop : Qt::AlignBottom));
      label->setPadding(QMargins(left ? 0 : margin, below ? 4 : 0, left ? margin : 0, below ? 0 : 4));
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
    const bool batchPoint=!history && remeasureMap_.has_value();
    if (batchPoint && (device==tunnelDevices_.cend() || !remeasureMap_->positions.contains(key))) return;
    const bool liveNav=!history && navigation!=navigation_.cend() && navigation->active() && device!=tunnelDevices_.cend() && device->role==TunnelRole::Robot;
    if (localPoint && (history || device==tunnelDevices_.cend() || (!batchPoint && !liveNav && !device->confirmed && fix==tunnelFixes_.cend()))) return;
    if (!history && device!=tunnelDevices_.cend()) {
      const bool initial=device->role==TunnelRole::InitialAnchor;
      const bool robot=device->role==TunnelRole::Robot;
      if (batchPoint || localPoint) {
        const auto pos=batchPoint?remeasureMap_->positions.value(key):
            liveNav?navigation->displayed():device->confirmed?device->position:fix->position;
        point["x"]=pos.x(); point["y"]=pos.y(); point["z"]=device->height;
      }
      point["initial"]=initial;
      point["uuidDisplay"]=key;
      if (device->confirmed) point["updatedMs"]=device->fixedAtMs;
      else if (fix!=tunnelFixes_.cend()) point["updatedMs"]=fix->updatedMs;
      if (robot) {
        point["role"]="robot";
        if(liveNav) point["updatedMs"]=navigationWallTime(navigation->debug?navigation->received:navigation->lastGood);
        point["stale"]=liveNav?!navigation->fresh(navigationNow()):QDateTime::currentMSecsSinceEpoch()-point["updatedMs"].toInteger()>15000;
      } else if (device->role==TunnelRole::AdvancingAnchor) {
        point["role"]=device->confirmed?"station":"candidate";
        point["coordinateSource"]="advancing";
      }
    }
    const auto role=point["role"].toString();
    const bool initial=point["initial"].toBool();
    const auto type=initial?tr("初始基站"):batchPoint || role=="candidate"?tr("推进基站（待确认）"):
        role=="robot"?(point["stale"].toBool()?tr("机器狗（位置过期）"):tr("机器狗")):
        role=="station"?(point["coordinateSource"]=="advancing"?tr("推进基站（已确认）"):tr("基站")):tr("从机");
    const auto ms=point["updatedMs"].toInteger();
    const auto time=ms>0?QDateTime::fromMSecsSinceEpoch(ms).toString("yyyy-MM-dd HH:mm:ss"):tr("暂无记录");
    const auto identity=point["uuidDisplay"].toString(key);
    QStringList lines{tr("设备 UUID：%1").arg(identity.isEmpty()?uuid:identity)};
    if (identity.size()>6) lines<<tr("短 UUID：%1").arg(uuid);
    if (!history && !batchPoint && device!=tunnelDevices_.cend() && !device->optimizationBatch.isEmpty() && device->confirmed) {
      const auto origin=device->firstPosition();
      const auto label=device->hasManualPosition() ? tr("首次人工定位") : tr("首次自动初算");
      lines<<tr("%1 (%2, %3) m").arg(label).arg(origin.x(),0,'f',3).arg(origin.y(),0,'f',3);
      const auto describe = [&](const QString& name, const NetworkSolution& solution) {
        if (solution.batch.isEmpty()) return;
        lines<<tr("%1 (%2, %3) m · 相对%4移动 %5 m%6").arg(name)
            .arg(solution.position.x(),0,'f',3).arg(solution.position.y(),0,'f',3)
            .arg(label).arg(QLineF(origin,solution.position).length(),0,'f',3)
            .arg(solution.batch==device->optimizationBatch ? tr("（当前）") : QString());
      };
      describe(tr("一键重新推进"),device->history);
      describe(tr("全部重新推进"),device->remeasured);
      if (!device->history.batch.isEmpty() && !device->remeasured.batch.isEmpty())
        lines<<tr("两次优化相距 %1 m").arg(QLineF(device->history.position,device->remeasured.position).length(),0,'f',3);
    }
    lines<<tr("类型：%1").arg(type);
    if (!batchPoint && localPoint && tunnelMapLayers_!=CurrentMap && device->confirmed) lines<<tr("工程当前坐标");
    lines<<tr("X：%1 m     Y：%2 m     Z：%3 m")
        .arg(point["x"].toDouble(),0,'f',3).arg(point["y"].toDouble(),0,'f',3).arg(point["z"].toDouble(),0,'f',3);
    if (!batchPoint || initial)
      lines<<(history?tr("本轮出图时间：%1"):initial?tr("坐标录入时间：%1"):(liveNav ? tr("显示位置时间 %1") : tr("上次定位时间：%1"))).arg(time);
    if (liveNav) {
      const auto formatTime = [](qint64 ms) {
        return ms ? QDateTime::fromMSecsSinceEpoch(navigationWallTime(ms)).toString("HH:mm:ss.zzz") : tr("暂无");
      };
      const auto fixTime=navigation->segmented ? navigation->endpointFixMs : navigation->corrected;
      lines << navigation->status(navigationNow())
            << tr("最近 UWB 实测 %1 · 上次融合校正 %2").arg(formatTime(navigation->measuredMs), formatTime(fixTime));
      if (!navigation->firstFault.isEmpty()) lines << navigation->firstFault;
      if (!navigation->recoveryLog.isEmpty()) lines << navigation->recoveryLog;
    }
    auto* info=new QMessageBox(QMessageBox::Information,history?tr("历史定位点详情"):tr("定位点详情"),QString(),QMessageBox::Close,this);
    info->setObjectName("fusionPointDetails");
    info->setTextFormat(Qt::PlainText);
    info->setTextInteractionFlags(Qt::TextSelectableByMouse);
    info->setAttribute(Qt::WA_DeleteOnClose);
    info->setWindowModality(Qt::NonModal);
    if (!history) {
      const auto ip=tunnelOnlineIps_.value(key);
      lines<<tr("在线状态：%1").arg(fusionDeviceState(tunnelConflictingKeys_.contains(key),!ip.isEmpty()));
      if (device!=tunnelDevices_.cend() && device->positionExpired)
        lines<<tr("位置过期 · 显示最后记录的坐标");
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
        hits<<text->property("deviceKey").toString();
      auto* link=qobject_cast<QCPItemLine*>(tunnelPlot_->item(i));
      if (link && link->property("comparisonStation").isValid() &&
          QLineF(link->start->pixelPosition(),e->position()).length()<=10)
        hits<<link->property("comparisonStation").toString();
    }
    hits.removeDuplicates();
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
  projectDebugLog_ = new ProjectDebugLog(this, [this](const QString& message) {
    appendUwbLog(message, true);
    statusBar()->showMessage(message, 12000);
  });
  auto* debugAction = view->findChild<QAction*>("positionDebug");
  const auto resetDebugWorkspace = [this, debugAction] {
    projectDebugLog_->enterWorkspace(workRoot(), projectId_);
    if (debugAction->isChecked() && !projectDebugLog_->start()) debugAction->setChecked(false);
  };
  resetDebugWorkspace();
  connect(this, &AppWindow::workspaceChanged, view, resetDebugWorkspace);
  connect(view, &UwbView::debugModeChanged, this, [this, debugAction](bool enabled) {
    if (enabled && !projectDebugLog_->start()) {
      debugAction->setChecked(false);
      return;
    }
    if (!enabled) projectDebugLog_->stop();
    uwbViewDebugEnabled_ = enabled;
  });
  debugAction->setChecked(true);
  connect(qApp, &QCoreApplication::aboutToQuit, projectDebugLog_, [this] { projectDebugLog_->stop(); });
  auto* ops=view->findChild<QVBoxLayout*>("advancingStationControls");
  auto* apply=view->findChild<QPushButton*>("applyConstraint");
  auto* row=qobject_cast<QHBoxLayout*>(apply->parentWidget()->layout()->itemAt(1)->layout());
  auto* controls=tunnelConstraints(apply);
  row->insertWidget(0,controls);
  auto* project=new QPushButton(tr("自由模式"));project->setObjectName("projectShortcut");row->addWidget(project);
  connect(project,&QPushButton::clicked,this,[this]{if(auto* page=tunnelTabs_->findChild<QWidget*>("fusionScanPage"))tunnelTabs_->setCurrentWidget(page);});
  project->hide();
  row->addStretch(1);
  view->beginNewMeasurementSession(workRoot().toStdString());
  auto* more=view->findChild<QPushButton*>("fusionMore");
  auto* menu=more->menu();
  menu->addAction(tr("机器狗 · IMU 标定与融合定位"),this,[this]{
    QStringList keys;
    for(const auto& key:tunnelOnlineIps_.keys()) if(tunnelDevices_.value(key).role==TunnelRole::Robot && !tunnelConflictingKeys_.contains(key)) keys<<key;
    keys.sort();
    if(keys.isEmpty()){QMessageBox::information(this,tr("IMU 标定"),tr("请先连接机器狗并设置设备角色。"));return;}
    const auto selected=keys.size()==1?keys.first():QInputDialog::getItem(this,tr("IMU 标定"),tr("选择机器狗"),keys,0,false);
    if(!selected.isEmpty()) openNavigation(selected);
  });
  auto* imuOnly=new QPushButton(tr("不可信定位 DEBUG · 仅 IMU"));
  imuOnly->setCheckable(true);
  imuOnly->setStyleSheet("QPushButton:checked {background:#ad5005;color:white;}");
  imuOnly->setToolTip(tr("所有机器狗仅展示独立惯性推算，不使用 UWB 纠偏，不限制漂移；仅供调试"));
  grid->addWidget(imuOnly,0,0,Qt::AlignRight|Qt::AlignBottom);
  grid->addWidget(forcedTunnelButton(),0,0,Qt::AlignLeft|Qt::AlignBottom);
  connect(imuOnly,&QPushButton::toggled,this,[this](bool on){
    imuDebug_=on;
    for(auto& n:navigation_) n.debug=on;
    showFusionLocalMap(); renderTunnelMap(true);
  });
  connect(this,&AppWindow::workspaceChanged,imuOnly,[imuOnly]{imuOnly->setChecked(false);});
  auto* defineLine=menu->addAction(tr("选择基站定义直线…"), this, &AppWindow::configureTunnelSection);
  auto* enterBend=menu->addAction(tr("进入弯段（暂停直线约束）"), this, [this] {
    if (tunnelMeasuring_) { QMessageBox::information(this,tr("路段"),tr("请等待当前测距完成。")); return; }
    setTunnelSection("bend", tunnelRouteState().current.heading, {}, {});
  });
  auto* sectionLabel = new QLabel;
  sectionLabel->setObjectName("routeSummary");
  sectionLabel->setTextFormat(Qt::PlainText);
  sectionLabel->setWordWrap(true);
  auto* sectionRow = new QHBoxLayout;
  sectionRow->addWidget(sectionLabel,1);
  auto* manageTurns = new QPushButton;
  manageTurns->setObjectName("manageTunnelTurns");
  manageTurns->setAutoDefault(false);
  manageTurns->setStyleSheet(more->styleSheet());
  manageTurns->setFixedHeight(more->height());
  manageTurns->setSizePolicy(QSizePolicy::Fixed,QSizePolicy::Fixed);
  sectionRow->addWidget(manageTurns);
  ops->addLayout(sectionRow);
  connect(manageTurns,&QPushButton::clicked,this,[this,manageTurns] {
    auto* owner=manageTurns->window();
    const auto busy=[this,owner] {
      if (!projectBusy() && !uwbWaitLoop_) return false;
      QMessageBox::information(owner,tr("拐点管理"),tr("请先停止跟踪，并等待测距、标定、控制或升级完成。"));
      return true;
    };
    if (busy()) return;
    const auto file=workSettings(),projectId=projectId_,epoch=projectEpoch_;
    // Include registered stations even before their first connection.
    QStringList stations;
    for (auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it) {
      if (!projectRoot_.isEmpty() && !projectMembers_.contains(it.key())) continue;
      if (it->role==TunnelRole::AdvancingAnchor) stations.append(it.key());
    }
    for (const auto& id:std::as_const(projectMembers_))
      if (!tunnelDevices_.contains(id) && tunnelRoleFromUuid(id)==TunnelRole::AdvancingAnchor)
        stations.append(id);
    auto staged=tunnel_route::loadConfig(file);
    if (!tunnel_route::editConfig(owner,stations,staged)) return;
    if (projectId_!=projectId || workSettings()!=file || projectEpoch_!=epoch) {
      QMessageBox::warning(owner,tr("拐点管理"),tr("工程或设备范围已变化，未保存。请重新打开拐点管理。"));
      return;
    }
    if (busy()) return;
    if (!tunnel_route::saveConfig(file,staged)) {
      QMessageBox::warning(owner,tr("拐点管理"),tr("无法保存拐点设置，请检查工程目录是否可写。"));
      return;
    }
    invalidateTunnelRouteCandidates();
    projectLog(tr("保存拐点设置，共 %1 个拐点").arg(staged.turns.size()));
    emit tunnelSectionChanged();
    refreshTunnelDevices();
    renderTunnelMap();
  });
  auto* compare = new QComboBox;
  compare->setObjectName("compareTunnelSurvey");
  compare->addItem(tr("当前工程"),int(CurrentMap));
  compare->addItem(tr("首次人工定位"),int(ManualMap));
  compare->addItem(tr("一键重新推进"),int(HistoryMap));
  compare->addItem(tr("全部重新推进"),int(RemeasuredMap));
  compare->addItem(tr("首次人工 + 一键"),ManualMap|HistoryMap);
  compare->addItem(tr("首次人工 + 全部"),ManualMap|RemeasuredMap);
  compare->addItem(tr("一键 + 全部"),HistoryMap|RemeasuredMap);
  compare->addItem(tr("三组叠加"),ManualMap|HistoryMap|RemeasuredMap);
  compare->setToolTip(tr("仅切换平面图的显示。对比使用每站最近应用的结果，包含离线站。"));
  auto* compareRow = new QHBoxLayout;
  compareRow->addWidget(new QLabel(tr("对比")));
  compareRow->addWidget(compare);
  compareRow->addStretch();
  auto* clearMap = new QPushButton(tr("清空定位图"));
  clearMap->setObjectName("clearTunnelMap");
  clearMap->setToolTip(tr("保留初始基站及其地图点，删除其余定位结果、测距与轨迹。"));
  compareRow->addWidget(clearMap);
  ops->addLayout(compareRow);
  connect(compare,&QComboBox::currentIndexChanged,this,[this,compare,closeDetails]{
    closeDetails();
    tunnelMapLayers_=compare->currentData().toInt();
    showFusionLocalMap();
    renderTunnelMap(true);
  });
  connect(this,&AppWindow::workspaceChanged,compare,[compare]{compare->setCurrentIndex(0);});
  const auto setMapCleared = [this, compare, closeDetails](bool clear) {
    if (clear) {
      const auto busy=[this] {
        return projectBusy() || remeasureDialog_ || uwbWaitLoop_ ||
            std::any_of(navigation_.cbegin(),navigation_.cend(),[](const auto& nav){return nav.active();});
      };
      if (busy()) {
        QMessageBox::information(this,tr("清空定位图"),tr("请停止实时定位并等待当前任务结束。"));
        return;
      }
      const auto epoch=projectEpoch_;
      if (QMessageBox::question(this,tr("清空定位图"),
          tr("保留初始基站坐标和地图点。删除其他设备的定位结果、测距、轨迹和历史对比，无法撤销。\n设备分工、安装高度、隧道配置和标定不变。确定清空？"),
          QMessageBox::Yes|QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes ||
          projectEpoch_!=epoch || busy()) return;
      const auto previous=tunnelDevices_;
      for (auto& device:tunnelDevices_) {
        if (device.role==TunnelRole::InitialAnchor) continue;
        device.confirmed=false;
        device.position={};
        device.fixedAtMs=0;
        device.references.clear();
        device.survey={};
        device.liveSurvey={};
        device.optimizationBatch.clear();
        device.history={};
        device.remeasured={};
        device.canRelocate=false;
      }
      if (!saveTunnelDevices()) {
        tunnelDevices_=previous;
        QMessageBox::warning(this,tr("清空定位图"),tr("保存失败，已保留原定位结果。"));
        return;
      }
      tunnelFixes_.clear();
      networkStatus_.clear();
      tunnelMeasureMessages_.clear();
      tunnelMapRangeStatus_->clear();
      tunnelRangeStage_.clear();
      navigation_.clear();
      robotImu_.clear();
      uwbPendingResults_.clear();
      clearUwbViewRuntimeBuffers();
      if (uwbView_) {
        uwbView_->beginNewMeasurementSession(workRoot().toStdString());
        uwbView_->setProperty("stationSignature",QVariant());
      }
      tunnelStatus_->setText(tr("已清空其他定位和测距，保留初始基站。"));
      emit tunnelSectionChanged();
      refreshTunnelDevices();
    }
    closeDetails();
    if (auto* pulse = tunnelMapPage_->findChild<QTimer*>("fusionMapPulse")) pulse->stop();
    tunnelMapPage_->setProperty("flashTicks", 0);
    tunnelMapPage_->setProperty("fusionFlashUuid", QVariant());
    for (auto it = tunnelDevices_.begin(); it != tunnelDevices_.end(); ++it) {
      it->hiddenOnMap = false;
      it->skippedInLastBatch = false;
    }
    tunnelMapFitted_ = false;
    if (compare->currentIndex() != 0) {
      compare->setCurrentIndex(0);
    } else {
      showFusionLocalMap();
      renderTunnelMap(true);
    }
    syncFusionMap();
    projectLog(clear ? tr("清空定位图") : tr("显示全部定位点"));
  };
  connect(clearMap, &QPushButton::clicked, this, [setMapCleared] { setMapCleared(true); });
  auto* restoreMap = menu->addAction(tr("显示全部定位点"), this, [setMapCleared] { setMapCleared(false); });
  auto refreshSection = [this,sectionLabel,manageTurns,defineLine,enterBend] {
    const bool auxiliary=!tunnel_forced::load(workSettings()).enabled;
    manageTurns->setEnabled(auxiliary);
    defineLine->setEnabled(auxiliary);
    enterBend->setEnabled(auxiliary);
    sectionLabel->setText(tunnelRouteSummary());
    const auto config=tunnel_route::loadConfig(workSettings());
    const auto enabled=std::count_if(config.turns.cbegin(),config.turns.cend(),
                                    [](const auto& turn){return turn.enabled;});
    manageTurns->setText(tr("拐点管理（%1）").arg(enabled));
    manageTurns->setToolTip(tr("共 %1 个拐点，已启用 %2 个。可设置转向、出弯站和偏差阈值。")
                            .arg(config.turns.size()).arg(enabled));
  };
  connect(this,&AppWindow::workspaceChanged,sectionLabel,refreshSection);
  connect(this,&AppWindow::tunnelSectionChanged,sectionLabel,refreshSection);
  refreshSection();
  menu->addAction(tr("返回实时平面图"),this,&AppWindow::showFusionLocalMap);
  auto* snapshot=menu->addAction(tr("保存当前定位快照"),view,[view]{view->archiveFusionMap();});
  connect(this,&AppWindow::remeasureMapActiveChanged,view,[=](bool active) {
    closeDetails();
    if (active) compare->setCurrentIndex(0);
    compare->setDisabled(active);
    clearMap->setDisabled(active);
    restoreMap->setDisabled(active);
    snapshot->setDisabled(active);
  });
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
  if (remeasureMap_) {
    // Preview points belong only to the display. setStations would reset
    // the solver and replace the project's confirmed reference coordinates.
    QJsonArray points;
    QVariantMap states;
    const auto& positions=remeasureMap_->positions;
    for (auto it=positions.cbegin();it!=positions.cend();++it) {
      const auto device=tunnelDevices_.constFind(it.key());
      if (device==tunnelDevices_.cend()) continue;
      const auto uuid=it.key().right(6).toUpper();
      states.insert(uuid,fusionDeviceState(tunnelConflictingKeys_.contains(it.key()),tunnelOnlineIps_.contains(it.key())));
      points.append(QJsonObject{{"uuid",uuid},{"uuidDisplay",it.key()},{"x",it->x()},{"y",it->y()},
          {"z",device->height},{"initial",device->role==TunnelRole::InitialAnchor}});
    }
    uwbView_->setProperty("fusionDeviceStates",states);
    uwbView_->setRemeasurePreview(points,true);
    return;
  }
  QJsonArray points,anchors;
  std::vector<uwb::Vec3> xyz;std::vector<uint32_t> addresses;
  QVariantMap states;
  QSet<uint32_t> hidden;
  auto keys=tunnelDevices_.keys();keys.sort();
  for(const auto& key:keys){
    const auto d=tunnelDevices_.value(key);const auto fix=tunnelFixes_.constFind(key);
    const auto nav=navigation_.constFind(key);
    const bool navigating=d.role==TunnelRole::Robot && nav!=navigation_.cend() && nav->active();
    if(imuDebug_ && d.role==TunnelRole::Robot && !navigating) continue;
    if(d.positionExpired || (!navigating && !d.confirmed && fix==tunnelFixes_.cend())||tunnelConflictingKeys_.contains(key))continue;
    bool ok=false;const auto uuid=key.right(6).toUpper();const auto addr=uuid.toUInt(&ok,16);if(!ok)continue;
    if (d.hiddenOnMap) hidden.insert(addr);
    states.insert(uuid, fusionDeviceState(false, tunnelOnlineIps_.contains(key)));
    const auto pos=navigating?nav->displayed():d.confirmed?d.position:fix->position;
    const bool robot=d.role==TunnelRole::Robot;
    QJsonObject item{{"uuid",uuid},{"x",pos.x()},{"y",pos.y()},{"z",d.height},{"confirmed",d.confirmed},{"robot",robot},{"stale",robot&&fix!=tunnelFixes_.cend()&&QDateTime::currentMSecsSinceEpoch()-fix->updatedMs>15000}};
    if(navigating) {
      item["stale"]=!nav->fresh(navigationNow());
      item["updatedMs"]=navigationWallTime(nav->debug?nav->received:nav->lastGood);
    }
    if(!d.optimizationBatch.isEmpty() && d.confirmed) item["optimized"]=true;
    if(d.confirmed&&!robot){anchors.append(item);xyz.emplace_back(pos.x(),pos.y(),d.height);addresses.push_back(addr);}
    if(d.role!=TunnelRole::InitialAnchor)points.append(item);
  }
  const bool statesChanged = uwbView_->property("fusionDeviceStates").toMap() != states;
  const bool visibilityChanged = uwbView_->property("fusionHiddenAddresses").value<QSet<uint32_t>>() != hidden;
  if (visibilityChanged) uwbView_->setProperty("fusionHiddenAddresses", QVariant::fromValue(hidden));
  if (statesChanged) uwbView_->setProperty("fusionDeviceStates", states);
  const auto sig=QJsonDocument(anchors).toJson(QJsonDocument::Compact);
  if(uwbView_->property("stationSignature").toByteArray()!=sig){
    uwbView_->setProperty("stationSignature",sig);
    uwbView_->setStations(xyz,addresses);uwbViewConfigApplied_=!xyz.empty();
    if(!uwbView_->isHistoryDisplayed())uwbView_->showLiveAdvancingStations();
  } else if ((statesChanged || visibilityChanged) && !uwbView_->isHistoryDisplayed()) {
    uwbView_->showLiveAdvancingStations();
  }
  uwbView_->setAdvancingStations(points);
}
