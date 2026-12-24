#include "TunnelSurvey.h"
#include <QtMath>

namespace tunnel_geometry {
// Total least squares: principal eigenvector of the centred 2D scatter matrix.
SideLine fitSide(const QStringList& keys, const QMap<QString,QPointF>& points,
                 QPointF forward, double tolerance)
{
  SideLine line;
  if (keys.size()<2) return line;
  for (const auto& key : keys) {
    if (!points.contains(key)) return line;
    line.centre += points.value(key);
  }
  line.centre /= keys.size();
  double xx=0, xy=0, yy=0;
  for (const auto& key : keys) {
    const auto delta = points.value(key)-line.centre;
    xx+=delta.x()*delta.x(); xy+=delta.x()*delta.y(); yy+=delta.y()*delta.y();
  }
  const double angle = 0.5*std::atan2(2*xy,xx-yy);
  line.tangent = {std::cos(angle),std::sin(angle)};
  if (QPointF::dotProduct(line.tangent,forward)<0) line.tangent = -line.tangent;
  if (QPointF::dotProduct(line.tangent,forward)<0.7071) return line;
  const QPointF normal(line.tangent.y(),-line.tangent.x());
  double low=0, high=0;
  for (const auto& key : keys) {
    const auto delta = points.value(key)-line.centre;
    if (std::abs(QPointF::dotProduct(delta,normal))>tolerance) return line;
    const double along = QPointF::dotProduct(delta,line.tangent);
    low=std::min(low,along); high=std::max(high,along);
  }
  line.valid = high-low >= std::max(0.25,2*tolerance);
  line.anchors = keys;
  return line;
}
}

using tunnel_geometry::SideLine;
using tunnel_geometry::fitSide;

struct AppWindow::TunnelSection : tunnel_geometry::Section {};

AppWindow::TunnelSection AppWindow::tunnelSection(const QString& exclude, bool fixedOnly) const
{
  QSettings cfg(workSettings(),QSettings::IniFormat);
  TunnelSection section;
  section.mode=cfg.value("section/mode","entrance").toString();
  section.id=cfg.value("section/id","entrance").toString();
  section.from=cfg.value("section/from").toString();
  section.heading=cfg.value("section/heading",0).toDouble();
  QStringList keys[2]{cfg.value("section/left").toStringList(),cfg.value("section/right").toStringList()};
  if (fixedOnly && section.mode=="manual") {
    section.manualKeys[0]=keys[0];
    section.manualKeys[1]=keys[1];
    return section;
  }
  const double angle=qDegreesToRadians(section.heading);
  section.forward={std::sin(angle),std::cos(angle)};
  section.across={section.forward.y(),-section.forward.x()};
  if (section.mode=="bend") return section;
  QMap<QString,QPointF> points;
  for (auto it=tunnelDevices_.cbegin(); it!=tunnelDevices_.cend(); ++it) {
    if (fixedOnly && (it->role!=TunnelRole::InitialAnchor || !rangingStationIssue(it.key()).isEmpty())) continue;
    if (it.key()!=exclude && !it->positionExpired && it->confirmed && it->role!=TunnelRole::Robot && !tunnelConflictingKeys_.contains(it.key()) && !tunnelDuplicateUuidKeys_.contains(it.key()) &&
        (section.mode!="entrance" || it->role==TunnelRole::InitialAnchor))
      points.insert(it.key(),it->position);
  }
  const double tolerance=std::clamp(tunnel_route::loadConfig(workSettings()).snap,0.05,0.5);
  if (section.mode=="entrance") {
    QStringList sorted=points.keys();
    std::stable_sort(sorted.begin(),sorted.end(),[&](const auto& a,const auto& b){return points[a].x()<points[b].x();});
    double gap=0; int split=0;
    for (int i=1;i<sorted.size();++i) {
      const double delta=points[sorted[i]].x()-points[sorted[i-1]].x();
      if (delta>gap) {gap=delta;split=i;}
    }
    if (gap<=2*tolerance || split<2 || sorted.size()-split<2) return section;
    keys[0]=sorted.mid(0,split); keys[1]=sorted.mid(split);
  }
  for (int side=0;side<2;++side) {
    auto available=keys[side];
    available.removeIf([&](const QString& key){return key==exclude || tunnelDevices_.value(key).positionExpired;});
    const bool conflict=std::any_of(available.cbegin(),available.cend(),[&](const QString& key) {
      const auto assigned=tunnelDevices_.value(key).routeSide;
      return assigned!=tunnel_route::Unknown && assigned!=side;
    });
    if (!conflict) section.walls[side]=fitSide(available,points,section.forward,tolerance);
  }
  return section;
}

QWidget* AppWindow::tunnelConstraints(QPushButton* apply)
{
  auto* panel=new QWidget;
  auto* layout=new QVBoxLayout(panel);
  layout->setContentsMargins(0,0,0,0);
  auto* row=new QHBoxLayout;
  layout->addLayout(row);
  row->setSpacing(5);
  auto* widthOn=new QCheckBox(tr("宽度约束"));
  auto* lineOn=new QCheckBox(tr("直线约束"));
  auto* width=new QDoubleSpinBox;
  width->setObjectName(apply ? "fusionPanelWidth" : "fusionSettingsWidth");
  auto* tolerance=new QDoubleSpinBox;
  for (auto* box:{width,tolerance}) {
    box->setDecimals(3);
    box->setRange(0,500);
    box->setSuffix(" m");
    box->setSingleStep(0.05);
  }
  width->setToolTip(tr("两侧天线在同一横断面上的水平间距"));
  tolerance->setToolTip(tr("宽度允许偏差"));
  row->addWidget(widthOn);
  row->addWidget(width);
  row->addWidget(new QLabel(tr("±")),0,Qt::AlignCenter);
  row->addWidget(tolerance);
  auto* segments=new QPushButton;
  segments->setObjectName("widthSegments");
  segments->setToolTip(tr("设置每段的起始 UUID、宽度和允许偏差。第一条起始站之前使用左侧宽度。"));
  row->addWidget(segments);
  auto* lineRow=new QHBoxLayout;
  layout->addLayout(lineRow);
  lineRow->addWidget(lineOn);
  auto* snap=new QDoubleSpinBox;
  snap->setDecimals(3);
  snap->setRange(0.001,99999);
  snap->setSingleStep(0.05);
  snap->setSuffix(" m");
  lineRow->addWidget(new QLabel(tr("贴线偏差")));
  lineRow->addWidget(snap);
  lineRow->addStretch();
  const bool sharedApply=apply!=nullptr;
  if (!apply) {
    apply=new QPushButton(tr("应用约束"));
    lineRow->addWidget(apply);
  }
  auto* status=new QLabel;
  status->setWordWrap(true);
  layout->addWidget(status);
  const auto draftSteps=[segments]{return segments->property("widthSteps").toJsonArray();};
  const auto update=[=,this] {
    const auto forced=tunnel_forced::load(workSettings());
    segments->setText(tr("分段宽度（%1）").arg(draftSteps().size()+1));
    // The map also uses its Apply button for the independent plane and sigma fields.
    if(!sharedApply) apply->setEnabled(!forced.enabled);
    for(QWidget* control:QList<QWidget*>{widthOn,width,tolerance,lineOn,snap,segments})
      control->setEnabled(!forced.enabled);
    if(forced.enabled) {
      status->setText(tr("当前生效：强制隧道 · %1 段。宽度、直线和拐点辅助约束已暂停。").arg(forced.turns.size()+1));
      return;
    }
    const auto cfg=tunnel_route::loadConfig(workSettings());
    const auto w=width->value(), delta=tolerance->value();
    const bool dirty=widthOn->isChecked()!=cfg.widthEnabled || lineOn->isChecked()!=cfg.lineEnabled ||
        w!=cfg.width || delta!=cfg.tolerance || snap->value()!=cfg.snap || draftSteps()!=tunnel_route::settings::widthRecords(cfg.widths);
    QString text=dirty ? tr("配置已修改，尚未应用 · ") : QString();
    text+=tr("当前生效：%1").arg(cfg.modeName());
    if (cfg.widthEnabled && !cfg.widths.isEmpty())
      text+=tr(" · 按 UUID 分 %1 段，首段 %2 ± %3 m").arg(cfg.widths.size()+1).arg(cfg.width).arg(cfg.tolerance);
    else if (cfg.widthEnabled)
      text+=tr(" [%1, %2] m").arg(cfg.width-cfg.tolerance,0,'f',3).arg(cfg.width+cfg.tolerance,0,'f',3);
    if (cfg.lineEnabled) text+=tr(" · 贴线偏差 %1 m").arg(cfg.snap,0,'f',3);
    if (dirty && widthOn->isChecked())
      text+=delta<w ? tr(" · 待应用 [%1, %2] m").arg(w-delta,0,'f',3).arg(w+delta,0,'f',3)
                    : tr(" · 宽度须大于允许偏差");
    status->setText(text);
  };
  const auto showDraft=[=](bool wOn,bool lOn,double w,double delta,double distance,const QJsonArray& steps) {
    segments->setProperty("widthSteps",steps);
    QSignalBlocker a(widthOn),b(lineOn),c(width),d(tolerance),e(snap);
    widthOn->setChecked(wOn);
    lineOn->setChecked(lOn);
    width->setValue(w);
    tolerance->setValue(delta);
    snap->setValue(distance);
    update();
  };
  const auto publish=[=,this] {
    emit constraintDraftChanged(widthOn->isChecked(),lineOn->isChecked(),width->value(),tolerance->value(),snap->value(),draftSteps());
  };
  connect(this,&AppWindow::constraintDraftChanged,panel,showDraft);
  connect(segments,&QPushButton::clicked,panel,[=,this]{
    const auto epoch=projectEpoch_;
    const auto file=workSettings();
    QStringList stations;
    for(auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it)
      if(it->role==TunnelRole::AdvancingAnchor && (projectRoot_.isEmpty() || projectMembers_.contains(it.key())))
        stations.append(it.key());
    for(const auto& id:std::as_const(projectMembers_))
      if(!tunnelDevices_.contains(id) && tunnelRoleFromUuid(id)==TunnelRole::AdvancingAnchor)
        stations.append(id);
    auto steps=tunnel_route::settings::readWidths(draftSteps());
    if(!tunnel_route::editor::editWidths(panel,stations,width->value(),tolerance->value(),steps)) return;
    if(epoch!=projectEpoch_ || file!=workSettings() || tunnel_forced::load(file).enabled) return;
    segments->setProperty("widthSteps",tunnel_route::settings::widthRecords(steps));
    publish();
  });
  for (auto* box:{width,tolerance,snap}) connect(box,&QDoubleSpinBox::valueChanged,panel,publish);
  for (auto* box:{widthOn,lineOn}) connect(box,&QCheckBox::toggled,panel,publish);
  const auto reload=[=,this] {
    const auto cfg=tunnel_route::loadConfig(workSettings());
    showDraft(cfg.widthEnabled,cfg.lineEnabled,cfg.width,cfg.tolerance,cfg.snap,tunnel_route::settings::widthRecords(cfg.widths));
  };
  connect(this,&AppWindow::workspaceChanged,panel,reload);
  connect(this,&AppWindow::tunnelSectionChanged,panel,update);
  reload();
  connect(apply,&QPushButton::clicked,panel,[=,this] {
    if(tunnel_forced::load(workSettings()).enabled) return;
    if (tunnelMeasuring_) {
      QMessageBox::information(panel,tr("应用约束"),tr("请在本轮测距或计算结束后应用。"));
      return;
    }
    auto cfg=tunnel_route::loadConfig(workSettings());
    const auto old=tunnel_route::configBytes(cfg);
    cfg.widths=tunnel_route::settings::readWidths(draftSteps());
    cfg.widthEnabled=widthOn->isChecked();
    cfg.lineEnabled=lineOn->isChecked();
    cfg.width=width->value();
    cfg.tolerance=tolerance->value();
    cfg.snap=snap->value();
    const auto error=tunnel_route::settings::validate(cfg);
    if (old!=tunnel_route::configBytes(cfg)) cfg.previewPending=true;
    if (!error.isEmpty() || !tunnel_route::saveConfig(workSettings(),cfg)) {
      QMessageBox::warning(panel,tr("应用约束"),error.isEmpty()?tr("工程约束保存失败"):error);
      return;
    }
    if (old!=tunnel_route::configBytes(cfg)) invalidateTunnelRouteCandidates();
    publish();
    emit tunnelSectionChanged();
    refreshTunnelDevices();
    renderTunnelMap();
  });
  return panel;
}

void AppWindow::invalidateTunnelRouteCandidates()
{
  for (auto it=tunnelFixes_.begin();it!=tunnelFixes_.end();) {
    if (tunnelDevices_.value(it.key()).role==TunnelRole::AdvancingAnchor) {
      tunnelMeasureMessages_.remove(it.key());
      it=tunnelFixes_.erase(it);
    } else ++it;
  }
}

struct AppWindow::TunnelRouteState {
  tunnel_route::Config config;
  tunnel_route::Decisions decisions;
  tunnel_route::Samples samples;
  tunnel_geometry::Section base;
  tunnel_geometry::Section current;
  QString last;
};

AppWindow::TunnelRouteState AppWindow::tunnelRouteState(const QString& target,const QPointF* raw) const
{
  TunnelRouteState state;
  state.config=tunnel_route::loadConfig(workSettings());
  state.base=tunnelSection(target);
  auto& samples=state.samples;
  for (auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it) {
    if (it.key()==target || !it->confirmed || it->positionExpired ||
        tunnelConflictingKeys_.contains(it.key()) || tunnelDuplicateUuidKeys_.contains(it.key())) continue;
    const bool initial=it->role==TunnelRole::InitialAnchor;
    if (!initial && it->role!=TunnelRole::AdvancingAnchor) continue;
    // Keep the unconstrained observation for trend analysis after applying a snap.
    QPointF point=it->position;
    const auto history=it->survey["history_constraints"].toObject();
    if (!initial && !it->history.batch.isEmpty() && it->optimizationBatch==it->history.batch &&
        history.contains("free_x_m") && history.contains("free_y_m")) {
      point={history["free_x_m"].toDouble(),history["free_y_m"].toDouble()};
    } else if (!initial && !it->remeasured.batch.isEmpty() && it->optimizationBatch==it->remeasured.batch &&
        it->liveSurvey.contains("free_x_m") && it->liveSurvey.contains("free_y_m")) {
      point={it->liveSurvey["free_x_m"].toDouble(),it->liveSurvey["free_y_m"].toDouble()};
    } else if (!initial && it->optimizationBatch.isEmpty() && it->survey.contains("raw_x_m") &&
               it->survey.contains("raw_y_m")) {
      point={it->survey["raw_x_m"].toDouble(),it->survey["raw_y_m"].toDouble()};
    }
    samples[it.key()]={point,it->routeSide,initial};
    if (!initial && it.key().right(6)>state.last.right(6)) state.last=it.key();
  }
  if (!target.isEmpty()) {
    const auto d=tunnelDevices_.value(target);
    // The pre-ranging call only selects the segment. It never commits a point.
    samples[target]={raw ? *raw : d.position,d.routeSide,false};
  }
  state.decisions=tunnel_route::analyze(state.config,state.base,samples);
  const auto key=target.isEmpty()?state.last:target;
  state.current=state.decisions.contains(key)?state.decisions.value(key).section:state.base;
  if (target.isEmpty() && state.base.mode=="bend" &&
      state.last.right(6)<state.base.from.right(6)) state.current=state.base;
  return state;
}

QString AppWindow::tunnelRouteSummary() const
{
  const auto forced=tunnel_forced::load(workSettings());
  if (forced.enabled) return tr("强制隧道 · %1 段 · 首段宽 %2 m").arg(forced.turns.size()+1).arg(forced.width);
  const auto state=tunnelRouteState();
  const auto& section=state.current;
  QString next;
  for (const auto& turn:state.config.turns)
    if (turn.enabled && turn.start.right(6)>state.last.right(6)) { next=turn.start.right(6); break; }
  const auto label=section.mode=="bend" ? tr("弯段") :
      section.mode=="manual" ? tr("直段") : tr("入口直段");
  auto actual=state.decisions.value(state.last);
  if (actual.section.id!=section.id) actual={};
  actual.section=section;
  const auto status=actual.status(state.config);
  return status+" · "+tr("%1 · %2°").arg(label).arg(section.heading,0,'f',1)+
      (next.isEmpty() ? QString() : tr(" · 下个拐点 %1").arg(next));
}

void AppWindow::setTunnelSection(const QString& mode,double heading,const QStringList& left,const QStringList& right)
{
  if (tunnelMeasuring_) return;
  QSettings cfg(workSettings(),QSettings::IniFormat);
  QString boundary;
  if (mode=="manual") {
    for (const auto& key:left+right) {
      if (tunnelDevices_.value(key).role!=TunnelRole::AdvancingAnchor) continue;
      if (boundary.isEmpty() || key.right(6)<boundary.right(6)) boundary=key;
    }
  } else if (mode=="bend") {
    QString latest;
    for (auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it)
      if (it->role==TunnelRole::AdvancingAnchor && it->confirmed && it.key().right(6)>latest)
        latest=it.key().right(6);
    for (auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it)
      if (it->role==TunnelRole::AdvancingAnchor && it.key().right(6)>latest &&
          (boundary.isEmpty() || it.key().right(6)<boundary.right(6))) boundary=it.key();
    if (boundary.isEmpty() && !latest.isEmpty()) {
      bool ok=false;
      const int id=latest.toInt(&ok);
      boundary=ok && id<999999 ? QString("%1").arg(id+1,6,10,QChar('0')) : latest;
    }
  }
  cfg.setValue("section/from",boundary);
  cfg.setValue("section/mode",mode);
  cfg.setValue("section/heading",heading);
  cfg.setValue("section/left",left);
  cfg.setValue("section/right",right);
  cfg.setValue("section/id",QUuid::createUuid().toString(QUuid::Id128));
  cfg.remove("section/deviation");
  cfg.sync();
  if (cfg.status()!=QSettings::NoError) {QMessageBox::warning(this,tr("路段"),tr("路段设置保存失败"));return;}
  invalidateTunnelRouteCandidates();
  tracePosition("section_changed",{{"mode",mode},{"heading_deg",heading},{"left",QJsonArray::fromStringList(left)},
      {"right",QJsonArray::fromStringList(right)},{"section",cfg.value("section/id").toString()}});
  emit tunnelSectionChanged();
  renderTunnelMap();
}

void AppWindow::configureTunnelSection()
{
  if (tunnelMeasuring_) { QMessageBox::information(this,tr("路段"),tr("请等待当前测距完成。"));return; }
  const auto epoch=projectEpoch_;
  QDialog dlg(this);
  dlg.setWindowTitle(tr("选择基站定义直线"));
  QVBoxLayout layout(&dlg);
  layout.addWidget(new QLabel(tr("按行进方向指定左、右侧，每侧选两个或更多已确认基站。")));
  auto* heading=new QDoubleSpinBox;
  heading->setRange(-180,180); heading->setSuffix(tr("°")); heading->setValue(tunnelSection().heading);
  auto* form=new QFormLayout;
  form->addRow(tr("路段大致方向（+Y 为 0°，+X 为 90°）"),heading);
  layout.addLayout(form);
  QSettings cfg(workSettings(),QSettings::IniFormat);
  QTableWidget table(0,3);table.setHorizontalHeaderLabels({tr("已确认基站"),tr("坐标 X, Y (m)"),tr("侧别")});
  table.setEditTriggers(QAbstractItemView::NoEditTriggers);
  QMap<QString,QPointF> points;
  for (const auto& key : tunnelDevices_.keys()) {
    const auto d=tunnelDevices_.value(key);
    if (d.confirmed && !d.positionExpired && d.role!=TunnelRole::Robot && !tunnelConflictingKeys_.contains(key)) points[key]=d.position;
  }
  for (auto it=points.cbegin();it!=points.cend();++it) {
    int row=table.rowCount();table.insertRow(row);
    table.setItem(row,0,new QTableWidgetItem(it.key()));
    table.setItem(row,1,new QTableWidgetItem(QString("%1, %2").arg(it->x()).arg(it->y())));
    auto* box=new QComboBox; box->addItems({tr("未选"),tr("左侧"),tr("右侧")});
    if (cfg.value("section/left").toStringList().contains(it.key())) box->setCurrentIndex(1);
    if (cfg.value("section/right").toStringList().contains(it.key())) box->setCurrentIndex(2);
    table.setCellWidget(row,2,box);
  }
  table.resizeColumnsToContents();layout.addWidget(&table);
  QLabel error;error.setWordWrap(true);layout.addWidget(&error);
  QDialogButtonBox buttons(QDialogButtonBox::Ok|QDialogButtonBox::Cancel);layout.addWidget(&buttons);
  connect(&buttons,&QDialogButtonBox::rejected,&dlg,&QDialog::reject);
  connect(&buttons,&QDialogButtonBox::accepted,&dlg,[&] {
    if (epoch!=projectEpoch_ || tunnelMeasuring_) {dlg.reject();return;}
    QStringList keys[2];
    for (int i=0;i<table.rowCount();++i) {
      int side=qobject_cast<QComboBox*>(table.cellWidget(i,2))->currentIndex();
      if (!side) continue;
      const auto key=table.item(i,0)->text();
      const auto assigned=tunnelDevices_.value(key).routeSide;
      if (assigned!=tunnel_route::Unknown && assigned!=side-1) {
        error.setText(tr("基站 %1 的侧别与设备设置不符，请核对「设备及分工」。").arg(key.right(6)));
        return;
      }
      keys[side-1]<<key;
    }
    const auto rejectLine = [&](const QString& reason) {
      error.setText(reason);
      tracePosition("section_rejected",{{"section",cfg.value("section/id","entrance").toString()},
          {"reason",reason},{"heading_deg",heading->value()},
          {"left",QJsonArray::fromStringList(keys[0])},{"right",QJsonArray::fromStringList(keys[1])}});
    };
    if (keys[0].isEmpty() && keys[1].isEmpty()) {rejectLine(tr("请至少选择一侧的基站。"));return;}
    for (const auto& side : keys)
      for (const auto& key : side)
        if (tunnelDevices_.value(key).positionExpired) {rejectLine(tr("选中的基站位置已过期，请重新选择。"));return;}
    double angle=qDegreesToRadians(heading->value());
    QPointF direction(std::sin(angle),std::cos(angle)),sum;
    SideLine lines[2];
    for (int i=0;i<2;++i) {
      if (keys[i].isEmpty()) continue;
      lines[i]=fitSide(keys[i],points,direction,std::clamp(tunnel_route::loadConfig(workSettings()).snap,0.05,0.5));
      if (!lines[i].valid) {rejectLine(tr("请核对路段方向，选取同侧、纵向拉开且接近一条直线的基站。"));return;}
      sum+=lines[i].tangent;
    }
    if (lines[0].valid && lines[1].valid &&
        (QPointF::dotProduct(lines[1].centre-lines[0].centre,QPointF(sum.y(),-sum.x()))<=0 ||
         QPointF::dotProduct(lines[0].tangent,lines[1].tangent)<0.95)) {
      rejectLine(tr("请检查左右侧顺序，并选取同一直段上的参考站。"));return;
    }
    setTunnelSection("manual",qRadiansToDegrees(std::atan2(sum.x(),sum.y())),keys[0],keys[1]);
    dlg.accept();
  });
  dlg.resize(520,400);dlg.exec();
}
