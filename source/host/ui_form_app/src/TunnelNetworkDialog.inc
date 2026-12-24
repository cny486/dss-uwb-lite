#include "TunnelNetwork.h"
#include <QDirIterator>
#include <QFutureWatcher>
#include <QProgressBar>
#include <QScopedValueRollback>
#include <QScopeGuard>
#include <QtConcurrent/QtConcurrentRun>

namespace tunnel_network {
// Old surveys predate round selection and required three successful rounds.
QSet<int> surveyRounds(const QJsonObject& survey)
{
  if (!survey.contains("accepted_round_ids") && !survey.contains("rounds"))
    return {1,2,3};
  const int count = survey["rounds"].toInt();
  if (count < tunnel_rounds::minimumCount || count > tunnel_rounds::maximumCount) return {};
  QSet<int> accepted;
  for (const auto& value : survey["accepted_round_ids"].toArray()) {
    const int round = value.toInt();
    if (round < 1 || round > count || accepted.contains(round)) return {};
    accepted.insert(round);
  }
  if (accepted.size() < tunnel_rounds::required(count) ||
      accepted.size() != survey["accepted_rounds"].toInt() ||
      !accepted.contains(survey["selected_round"].toInt())) return {};
  return accepted;
}

// Match a saved fix against the original project, candidate time and confirmation.
void recoverSurveys(const QString& root,const QString& project,const QMap<QString,SurveyNode>& nodes,
                    QMap<QString,QJsonObject>& surveys)
{
  QSet<QString> missing;
  for(auto it=nodes.cbegin();it!=nodes.cend();++it)
    if(it->confirmed && !it->initial && it->survey.isEmpty()) missing.insert(it.key());
  if(missing.isEmpty()) return;
  QDirIterator logs(root+"/logs/debug",{"positioning.jsonl"},QDir::Files,QDirIterator::Subdirectories);
  while(logs.hasNext()) {
    QFile file(logs.next());
    if(!file.open(QIODevice::ReadOnly)) continue;
    QMap<QString,QJsonObject> runs;
    QMap<QString,QString> lastCandidate;
    while(!file.atEnd()) {
      const auto e=QJsonDocument::fromJson(file.readLine()).object();
      const auto event=e["event"].toString(), key=e["target"].toString();
      if(event=="debug_start" && e["project_id"].toString()!=project) break;
      if(!missing.contains(key)) continue;
      auto id=e["measurement_id"].toString();
      if(event=="anchor_confirmed" && id.isEmpty()) id=lastCandidate.value(key);
      if(id.isEmpty()) continue;
      if(event=="measurement_start" && e["mode"]=="advancing")
        runs[id]={{"measurement_id",id},{"target_z_m",e["target_z_m"]},{"target",key},{"max_rmse_m",e["max_rmse_m"]}};
      if(!runs.contains(id)) continue;
      auto& run=runs[id];
      if(event=="observation" && e["used"].toBool()) {
        auto observations=run["observations"].toArray();
        observations.append(e);run["observations"]=observations;
      } else if(event=="wall_constraint") {
        run["side"]=e["side"];run["wall_refs"]=e["anchors"];
        run["heading_deg"]=e["heading_deg"];
      } else if(event=="section_candidate") {
        run["section"]=e["section"];run["mode"]=e["mode"];
        run["candidate_ms"]=QDateTime::fromString(e["time"].toString(),Qt::ISODateWithMs).toMSecsSinceEpoch();
        lastCandidate[key]=id;
      } else if(event=="measurement_end") {
        if (e.contains("accepted_round_ids")) {
          for (const auto* field : {"rounds","accepted_round_ids","accepted_rounds","selected_round","round_results"})
            run[field] = e[field];
        }
        const auto accepted = surveyRounds(run);
        run["complete"] = e["accepted"].toBool() && !accepted.isEmpty() && e["accepted_rounds"].toInt()==accepted.size();
        QJsonArray observations;
        for (const auto& entry : run["observations"].toArray())
          if (accepted.contains(entry.toObject()["round"].toInt())) observations.append(entry);
        run["observations"] = observations;
      } else if(event=="anchor_confirmed") {
        const auto node=nodes.value(key);
        const QPointF pos(e["x_m"].toDouble(),e["y_m"].toDouble());
        if(!run["complete"].toBool() || !run.contains("section") || !e.contains("used_wall") ||
           std::abs(run["candidate_ms"].toInteger()-node.fixedAt)>1000 || QLineF(pos,node.first).length()>1e-6) continue;
        run["original_x"]=pos.x();run["original_y"]=pos.y();
        run["used_wall"]=e["used_wall"];
        surveys[key]=run;
      }
    }
  }
}

NetworkPreview previewNetwork(const QString& root,const QString& project,const QMap<QString,SurveyNode>& nodes,double limit,
                              const tunnel_geometry::Section& base,const tunnel_route::Config& route,
                              const tunnel_route::Sides& sides)
{
  NetworkPreview preview;
  for(auto it=nodes.cbegin();it!=nodes.cend();++it)
    if(!it->survey.isEmpty()) preview.surveys[it.key()]=it->survey;
  recoverSurveys(root,project,nodes,preview.surveys);
  QMap<QString,tunnel_network::Station> stations;
  QVector<tunnel_network::Range> ranges;
  QMap<QString,QMap<int,QSet<QString>>> qualified;
  for(auto it=nodes.cbegin();it!=nodes.cend();++it) {
    const auto s=preview.surveys.value(it.key());
    if(it->initial) {stations[it.key()]={it->current,{},it->height,true};continue;}
    if(!s["original_x"].isDouble() || !s["original_y"].isDouble() || !s["target_z_m"].isDouble() ||
       std::abs(s["target_z_m"].toDouble()-it->height)>1e-6 || !s["used_wall"].isBool()) {
      preview.skipped[it.key()]=QObject::tr("原测距、确认记录或高度不匹配");continue;
    }
    // Keep recorded observations and provenance, discard old projection axes.
    QVector<tunnel_network::Range> used;
    QMap<int,QSet<QString>> peers;
    const auto accepted = surveyRounds(s);
    if (accepted.isEmpty()) {
      preview.skipped[it.key()] = QObject::tr("缺少有效的合格轮次记录");
      continue;
    }
    for(const auto& v:s["observations"].toArray()) {
      const auto o=v.toObject();
      const auto key=o["station"].toString();
      const int round=o["round"].toInt();
      const double d=o["distance_m"].toDouble();
      auto peer=nodes.constFind(key);
      if(peer==nodes.cend() || key==it.key() || !accepted.contains(round) || peers[round].contains(key) ||
         !o["anchor_z_m"].isDouble() || std::abs(peer->height-o["anchor_z_m"].toDouble())>1e-6 ||
         !std::isfinite(d) || d<=std::abs(peer->height-it->height)) continue;
      if(o.contains("anchor_fixed_ms") && o["anchor_fixed_ms"].toInteger()!=peer->fixedAt) continue;
      if(!o.contains("anchor_fixed_ms") && !peer->initial && peer->fixedAt>it->fixedAt) continue;
      if(peer->initial && QLineF(peer->current,{o["anchor_x_m"].toDouble(),o["anchor_y_m"].toDouble()}).length()>1e-6) continue;
      peers[round].insert(key);
      used.append({it.key(),key,d});
    }
    if(std::any_of(accepted.cbegin(),accepted.cend(),[&peers](int round){return peers.value(round).size()<3;})) {
      preview.skipped[it.key()]=QObject::tr("合格轮次中有一轮的有效参考站不足 3 个");continue;
    }
    stations[it.key()]={{s["raw_x_m"].toDouble(s["original_x"].toDouble()),
                         s["raw_y_m"].toDouble(s["original_y"].toDouble())},{},it->height,false};
    qualified.insert(it.key(),peers);
    ranges+=used;
  }
  // A skipped reference cannot supply one of the three required ranges.
  bool removed;
  do {
    removed=false;
    for (auto it=stations.begin();it!=stations.end();) {
      if (it->fixed) { ++it; continue; }
      const auto key=it.key();
      const auto& groups=qualified[key];
      if (std::all_of(groups.cbegin(),groups.cend(),[&](const auto& group){
        return std::count_if(group.cbegin(),group.cend(),[&](const auto& ref){return stations.contains(ref);})>=3;
      })) { ++it; continue; }
      preview.skipped[key]=QObject::tr("跳过缺记录的参考站后，有效参考不足 3 个");
      it=stations.erase(it);
      removed=true;
    }
  } while (removed);
  preview.results=tunnel_network::optimize(stations,ranges,limit,&preview.iterations,true);
  tunnel_route::refine(preview,stations,ranges,limit,base,route,sides);
  return preview;
}
}

using tunnel_network::NetworkPreview;
using tunnel_network::SurveyNode;

#include "TunnelRemeasure.inc"

void AppWindow::optimizeTunnelNetwork(bool remeasure,bool jointRequest)
{
  const auto forced=tunnel_forced::load(workSettings());
  if (forced.enabled) {
    const auto issue=remeasure ? tunnel_forced::validate(forced,
        forcedSites(tunnelDevices_,tunnelConflictingKeys_,tunnelDuplicateUuidKeys_))
        : tr("强制隧道需要重新测距，请使用「全部重新推进」。");
    if (!issue.isEmpty()) {
      QMessageBox::information(this,tr("强制隧道"),issue);
      return;
    }
  }
  if (remeasure && remeasureDialog_) {
    if (remeasureDialog_->isMinimized()) remeasureDialog_->showNormal();
    remeasureDialog_->raise();
    remeasureDialog_->activateWindow();
    return;
  }
  if (tunnelMeasuring_ || uwbAutoSessionActive_ || singleUwbMeasureWait_.active || uwbWaitLoop_ ||
      calibrationSessionActive_ || fusionSampling_ || !tunnelUuidUpdates_.isEmpty()) {
    tunnelStatus_->setText(tr("请等待当前测距、标定或设备操作完成。"));
    return;
  }
  const auto title = remeasure ? tr("全部重新推进") : tr("一键重新推进");
  QMap<QString,SurveyNode> nodes;
  for(auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it) {
    const bool initial=it->role==TunnelRole::InitialAnchor;
    if (!initial && it->role!=TunnelRole::AdvancingAnchor) continue;
    if (!it->confirmed && (initial || !remeasure)) continue;
    nodes[it.key()]={it->position,it->firstPosition(),it->height,it->fixedAtMs,initial,it->confirmed,it->survey};
  }
  const auto root=workRoot(), project=projectId_;
  const auto batch=QUuid::createUuid().toString(QUuid::Id128);
  const double configured=QSettings(workSettings(),QSettings::IniFormat).value("Fusion/residual",0.5).toDouble();
  const double limit=std::isfinite(configured) && configured>0 ? configured : 0.5;
  const auto log=[&](const QString& event,QJsonObject values){
    if (projectId_!=project || workRoot()!=root) return;
    values["batch_id"]=batch;
    values["section"]="network";
    values["algorithm"]="0728_fixed_height";
    values["source"]=remeasure ? "live" : "history";
    tracePosition(event,values);
  };
  auto refresh = qScopeGuard([this]{ refreshTunnelDevices(); });
  QScopedValueRollback<bool> busy(tunnelMeasuring_,true);
  const auto previousStatus=networkStatus_;
  bool completed=false;
  auto restoreStatus=qScopeGuard([&] {
    if (!remeasure || workRoot()!=root || projectId_!=project) return;
    if (!completed) networkStatus_=previousStatus;
    else for (auto& state:networkStatus_) state.stage.clear();
  });
  NetworkMeasurement field;
  field.epoch=projectEpoch_;
  field.section=tunnelSection({},true);
  field.forced=forced;
  if (!forced.enabled) field.route=tunnel_route::loadConfig(workSettings());
  const auto mode=forced.enabled ? tr("强制隧道 · %1 段").arg(forced.turns.size()+1) : field.route.modeName();
  const bool freeMode=!field.route.lineEnabled && !field.route.widthEnabled;
  const auto* joint=findChild<QCheckBox*>("freeJointFit");
  field.sequentialOnly=remeasure && (forced.enabled || (freeMode && !(joint && joint->isChecked())));
  const bool sequential=field.sequentialOnly;
  if (freeMode) field.section={};
  QStringList members;
  for (auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it)
    if (it->role==TunnelRole::AdvancingAnchor) members.append(it.key());
  for (const auto& id:std::as_const(projectMembers_))
    if (!tunnelDevices_.contains(id) && tunnelRoleFromUuid(id)==TunnelRole::AdvancingAnchor)
      members.append(id);
  const auto missingTurns=freeMode ? QStringList{} : tunnel_route::settings::missingStations(field.route,members);
  field.freeCoordinates=true;
  const auto routeBytes=QSettings(workSettings(),QSettings::IniFormat).value(tunnel_route::settings::configKey).toByteArray();
  tunnel_route::Sides savedSides;
  for (auto it=nodes.cbegin();it!=nodes.cend();++it) {
    savedSides[it.key()]=tunnelDevices_.value(it.key()).routeSide;
    field.sides[it.key()]=(!remeasure && (tunnelDevices_.value(it.key()).positionExpired ||
        tunnelConflictingKeys_.contains(it.key()) || tunnelDuplicateUuidKeys_.contains(it.key())))
        ? int(tunnel_route::Unassigned) : savedSides.value(it.key());
  }
  QJsonObject start{{"constraint_mode",mode},{"stations",nodes.size()},{"max_rmse_m",limit}};
  if (remeasure) {
    networkStatus_.clear();
    field.limit=limit;
    field.nodes=nodes;
    start["fresh_start"]=true;
    start["joint_optimization"]=!sequential;
    start["previously_confirmed"]=int(std::count_if(nodes.cbegin(),nodes.cend(),
        [](const auto& n){return !n.initial && n.confirmed;}));
    start["route_turns"]=field.route.turns.size();
    start["snap_m"]=field.route.snap;
    start["alert_m"]=field.route.alert;
    start["mode"]=field.section.mode;
    start["section_id"]=field.section.id;
    start["heading_deg"]=field.section.heading;
    start["left_wall_valid"]=field.section.walls[0].valid;
    start["right_wall_valid"]=field.section.walls[1].valid;
    const double repeat=QSettings(workSettings(),QSettings::IniFormat).value("Fusion/repeat",0.75).toDouble();
    field.repeatLimit=std::isfinite(repeat) && repeat>0 ? repeat : 0.75;
    start["max_repeat_error_m"]=field.repeatLimit;
    start["unconfirmed"]=int(std::count_if(nodes.cbegin(),nodes.cend(),[](const auto& n){return !n.confirmed;}));
    field.batch=batch;
    field.rounds=tunnel_rounds::configuredCount();
    field.calibration=property("workspaceCalibrationVersion").toString();
    start["rounds"]=field.rounds;
    start["required_rounds"]=tunnel_rounds::required(field.rounds);
    start["calibration_version"]=field.calibration;
    start["channel"]=4;
  }
  log("network_start",start);
  auto restoreMap=qScopeGuard([&] {
    if (remeasure) closeRemeasureMap();
  });
  if (remeasure) {
    field.onStations=[this](const tunnel_network::Stations& stations) {
      QMap<QString,QPointF> points;
      for (auto it=stations.cbegin();it!=stations.cend();++it)
        points.insert(it.key(),it->original);
      showRemeasureMap(points);
    };
    if (!measureTunnelNetwork(field)) {
      log("network_cancelled",{{"reason",tunnelStatus_->text()}});
      return;
    }
    field.onStations={}; // Only the UI thread publishes provisional coordinates.
    for (auto it=nodes.cbegin();it!=nodes.cend();++it) {
      if (it->initial || field.skipped.contains(it.key())) continue;
      networkStatus_[it.key()].stage=sequential?tr("逐站解算中"):tr("联合解算中");
    }
    refreshTunnelDevices();
  }
  QDialog dialog(this);
  dialog.setObjectName("networkPreview");
  dialog.setWindowTitle(title);
  auto* layout=new QVBoxLayout(&dialog);
  auto* status=new QLabel(sequential ? tr("正在逐站计算本批坐标…") : remeasure ? tr("正在筛选本次实测距离并联合优化…") : tr("正在读取工程测距并联合优化…"));
  status->setWordWrap(true);
  layout->addWidget(status);
  auto* table=makeTable(&dialog,{tr("推进基站"),remeasure ? tr("原坐标 / 新站初算 (m)") : tr("原工程坐标 (m)"),
      sequential?tr("逐站坐标 (m)"):tr("优化坐标 (m)"),tr("位移 (m)"),sequential?tr("所选轮测距 RMSE (m)"):remeasure ? tr("本批初算 → 优化 RMSE (m)") : tr("RMSE 前 → 后 (m)"),tr("结果")});
  layout->addWidget(table);
  auto* buttons=new QDialogButtonBox(QDialogButtonBox::Cancel);
  buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
  auto* apply=buttons->addButton(jointRequest?tr("继续联合优化"):tr("应用到工程"),QDialogButtonBox::AcceptRole);
  apply->setObjectName("applyNetworkPreview");apply->setEnabled(false);
  layout->addWidget(buttons);
  connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
  connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
  NetworkPreview preview;
  int newCount=0, acceptedCount=0, fallbackCount=0;
  QMap<QString,QString> skippedStations;
  QFutureWatcher<NetworkPreview> watcher;
  connect(&watcher,&QFutureWatcher<NetworkPreview>::finished,&dialog,[&]{
    if (!dialog.isVisible()) return;
    preview=watcher.result();
    for (const auto& observation:preview.observations) log("network_observation",observation.toObject());
    for (const auto& iteration:preview.iterations) log("network_iteration",iteration.toObject());
    for (const auto& seed:preview.initializations) log("network_initialization",seed.toObject());
    const auto xy=[](QPointF p){return QString("(%1, %2)").arg(p.x(),0,'f',3).arg(p.y(),0,'f',3);};
    double largestMirrorGap=0;
    QString mirrorStation;
    for(auto it=nodes.cbegin();it!=nodes.cend();++it) {
      if(it->initial) continue;
      const auto s=preview.surveys.value(it.key());
      const auto r=preview.results.value(it.key());
      const bool firstFix=!it->confirmed;
      const bool hasSeed=remeasure && preview.firstReferences.contains(it.key());
      const QPointF seed(s["original_x"].toDouble(it->first.x()),s["original_y"].toDouble(it->first.y()));
      const QPointF original=firstFix ? seed : it->current;
      const auto review=preview.review.value(it.key());
      const double shift=QLineF(original,r.position).length();
      QString reason=preview.skipped.value(it.key(),r.reason);
      if (r.accepted) reason=firstFix ? tr("首次定位合格") : tr("可应用");
      else skippedStations.insert(it.key(),reason);
      if (!review.isEmpty()) reason=review;
      const auto local=preview.liveSurveys.value(it.key());
      const int side=local["route_side"].toInt(-1);
      if (r.accepted && !local["mode"].toString().isEmpty()) {
        const QString part=local["mode"]=="bend" ? tr("弯段") : tr("直段");
        const QString wall=side==0 ? tr("左侧") : side==1 ? tr("右侧") : tr("侧别待定");
        reason=part+" · "+wall+" · "+local["constraint_status"].toString()+" · "+reason;
      }
      if (forced.enabled && r.accepted) {
        const auto part=tunnel_forced::isFree(forced,it.key()) ? tr("自由基站")
            : tr("第 %1 段 · %2").arg(s["segment"].toInt()).arg(s["route_side"].toInt()==0?tr("左侧"):tr("右侧"));
        reason=part+" · "+reason;
      }
      const QStringList cells{it.key(),firstFix && !hasSeed ? tr("待定位") : xy(original),r.accepted?xy(r.position):QStringLiteral("—"),
        r.accepted ? QString::number(shift,'f',3) : QStringLiteral("—"),
        r.accepted?(sequential?QString::number(s["selected_rmse_m"].toDouble(),'f',3):QString("%1 → %2").arg(r.before,0,'f',3).arg(r.after,0,'f',3)):QStringLiteral("—"),reason};
      const int row=table->rowCount();table->insertRow(row);
      for(int col=0;col<cells.size();++col)table->setItem(row,col,new QTableWidgetItem(cells[col]));
      QJsonObject record{{"target",it.key()},{"measurement_id",remeasure ? batch : s["measurement_id"].toString()},{"source_section",s["section"]},
          {"accepted",r.accepted},{"reason",reason},{"first_fix",firstFix}};
      if (remeasure) {
        auto& state=networkStatus_[it.key()];
        state.stage=!review.isEmpty() ? tr("待核对") : r.accepted ? tr("待应用") : tr("已跳过");
        state.reason=r.accepted ? QString() : reason;
        record["ranging"]=state.statistics();
        record["used_observations"]=preview.usedCounts.value(it.key());
        record["batch_iterations"]=preview.iterations.size();
        record["review_reason"]=review;
        QString tip=state.detail();
        if (hasSeed) {
          tip+=tr("\n本批初算坐标 %1 m").arg(xy(forced.enabled ? QPointF(s["raw_x_m"].toDouble(),s["raw_y_m"].toDouble()) : seed));
          if (r.accepted && !sequential) tip+=tr("，优化后相对初算点移动 %1 m").arg(local["shift_m"].toDouble(),0,'f',3);
          record["joint_optimization"]=!sequential;
          record["selected_rmse_m"]=s["selected_rmse_m"];
        }
        if (r.accepted && r.ambiguous) {
          const double gap=QLineF(r.position,r.alternative).length();
          if (gap>largestMirrorGap) {
            largestMirrorGap=gap;
            mirrorStation=it.key();
          }
          record["alternate_x_m"]=r.alternative.x();
          record["alternate_y_m"]=r.alternative.y();
          record["mirror_gap_m"]=gap;
          tip+=tr("\n另一组候选坐标为 %1 m，两点相距 %2 m。请核对实际转向。")
              .arg(xy(r.alternative)).arg(gap,0,'f',2);
        }
        table->item(row,5)->setToolTip(tip);
      }
      if (!firstFix) {
        record["original_x_m"]=original.x();
        record["original_y_m"]=original.y();
      }
      if (r.accepted) record["shift_m"]=shift;
      if (hasSeed) {
        if (r.accepted) record["seed_shift_m"]=local["shift_m"];
        record["seed_x_m"]=s["original_x"];
        record["seed_y_m"]=s["original_y"];
        record["used_wall"]=s["used_wall"];
        record["references"]=QJsonArray::fromStringList(preview.firstReferences.value(it.key()));
      }
      if (r.accepted) {
        ++acceptedCount;
        if (firstFix) ++newCount;
        record["x_m"]=r.position.x(); record["y_m"]=r.position.y();
        for (const auto& name:{"route_side","side_override","used_wall","mode","heading_deg","free_x_m","free_y_m","deviation_m",
                              "constraint_mode","constraint_status","free_rmse_m","candidate_x_m","candidate_y_m",
                              "candidate_rmse_m","candidate_wall","used_width","width_before_m","width_after_m","fallback"})
          if (local.contains(name)) record[name]=local.value(name);
        record["route_section"]=local["section"];
        QString details=table->item(row,5)->toolTip();
        if (!tunnel_forced::isFree(forced,it.key())) details+=tr("\n自由解 %1 m · 残差 %2 m\n约束候选 %3 m · 残差 %4 m")
            .arg(xy({local["free_x_m"].toDouble(),local["free_y_m"].toDouble()}))
            .arg(local["free_rmse_m"].toDouble(),0,'f',3)
            .arg(xy({local["candidate_x_m"].toDouble(),local["candidate_y_m"].toDouble()}))
            .arg(local["candidate_rmse_m"].toDouble(),0,'f',3);
        if (local.contains("width_before_m"))
          details+=tr("\n局部宽度 %1 → %2 m").arg(local["width_before_m"].toDouble(),0,'f',3)
              .arg(local["width_after_m"].toDouble(),0,'f',3);
        if (local["wall_fallback"].toBool()) {
          ++fallbackCount;
          record["wall_fallback"]=true;
          details+=tr("\n联合约束复核未通过，整组保留自由坐标。");
        }
        if (local.contains("deviation_m"))
          details+=tr("\n贴线前横向偏差 %1 m").arg(local["deviation_m"].toDouble(),0,'f',3);
        if (!review.isEmpty()) {
          details+="\n"+review;
          for (int col=0;col<cells.size();++col) {
            auto* item=table->item(row,col);
            item->setBackground(QColor("#fff0cc"));
            item->setForeground(QColor("#623600"));
          }
        }
        table->item(row,5)->setToolTip(details.trimmed());
        record["rmse_before_m"]=r.before; record["rmse_after_m"]=r.after;
      }
      if(projectId_==project && workRoot()==root) log("network_result",record);
    }
    table->resizeColumnsToContents();
    if (remeasure && projectEpoch_==field.epoch) {
      QMap<QString,QPointF> points;
      for (auto it=field.nodes.cbegin();it!=field.nodes.cend();++it) {
        if (it->initial && it->confirmed && !field.skipped.contains(it.key()))
          points.insert(it.key(),it->current);
      }
      for (auto it=preview.results.cbegin();it!=preview.results.cend();++it)
        if (it->accepted) points.insert(it.key(),it->position);
      showRemeasureMap(points,true);
      refreshTunnelDevices();
    }
    table->horizontalHeader()->setStretchLastSection(true);
    QString summary=mode+" · "+tr("共 %1 个推进站，可应用 %2 个。").arg(table->rowCount()).arg(acceptedCount);
    summary+=sequential?tr("逐站定位，未做整网优化。RMSE 为所选轮测距残差。") : tr("固定初始站，联合调整推进站。RMSE 是测距残差，不是坐标误差。");
    if (newCount>0) summary+=tr("应用后自动确认 %1 个新站。").arg(newCount);
    if (remeasure && acceptedCount>newCount)
      summary+=tr("\n本批独立计算，应用后将更新 %1 台已确认站。位移按原工程坐标计算，新站按本批初算点计算。")
          .arg(acceptedCount-newCount);
    if (remeasure && !skippedStations.isEmpty()) summary+=tr("跳过的站保留原状态。");
    for (const auto& turn:forced.turns) {
      if (!forced.enabled) break;
      const auto missing=!preview.results.value(turn.first).accepted ? turn.first :
          !turn.second.isEmpty() && !preview.results.value(turn.second).accepted ? turn.second : QString{};
      if (!missing.isEmpty()) {
        summary+=tr("\n交点 %1 未通过，依赖它的后续段已暂停。请检查交点后重新推进。").arg(missing);
        break;
      }
    }
    if (!mirrorStation.isEmpty())
      summary+=tr("\n镜像风险最大的是 %1 站，两组候选相距 %2 m。无法确认方向时请取消，增加跨侧测距后重测。")
          .arg(mirrorStation.right(6)).arg(largestMirrorGap,0,'f',2);
    if (fallbackCount) summary+=tr("\n联合约束复核未通过，%1 台候选保留自由坐标。").arg(fallbackCount);
    if (!missingTurns.isEmpty())
      summary+=tr("\n推进站列表缺少拐点关联站 %1，仍按原编号分段。请核对「定位操作 → 拐点管理」。")
          .arg(missingTurns.join("、"));
    if (field.routeChanged) {
      QStringList turns;
      for (const auto& t:std::as_const(field.route.turns))
        if (t.enabled) turns<<t.start.right(6)+(t.exit.isEmpty()?QString():QString(" → ")+t.exit.right(6));
      summary+=tr("\n应用时将同时保存拐点 %1。取消则不修改工程。").arg(turns.join("、"));
    }
    if (!preview.review.isEmpty()) {
      summary+=tr("\n黄色标出的 %1 台需核对。请检查实际转向和坐标，悬停结果可查看详情。若方向不符，请取消并增加弯道两侧的参考站。")
                   .arg(preview.review.size());
      apply->setText(tr("已核对，应用到工程"));
      apply->setAutoDefault(false);
      apply->setDefault(false);
      buttons->button(QDialogButtonBox::Cancel)->setFocus();
    }
    if (!preview.startupIssue.isEmpty())
      summary+="\n"+preview.startupIssue;
    else if (!acceptedCount && !skippedStations.isEmpty())
      summary+=tr("\n%1 · %2").arg(skippedStations.firstKey().right(6),skippedStations.first());
    status->setText(summary);
    tunnelStatus_->setText(title+tr(" · ")+status->text());
    apply->setEnabled(acceptedCount>0);
    // Replacing confirmed positions or reviewing a possible reflection requires a click.
    if (remeasure && !jointRequest && !freeMode && !field.route.previewPending && missingTurns.isEmpty() && !field.routeChanged && preview.autoApply(nodes)) dialog.accept();
  });
  if (remeasure) {
    watcher.setFuture(QtConcurrent::run([field]{
      if (field.forced.enabled) return field.solve();
      return tunnel_route::solveLive(field,field.route,field.sides);
    }));
  } else {
    watcher.setFuture(QtConcurrent::run([=]{
      return tunnel_network::previewNetwork(root,project,nodes,limit,field.section,field.route,field.sides);
    }));
  }
  dialog.resize(960,420);
  if (remeasure) {
    remeasureDialog_=&dialog;
    dialog.setWindowFlag(Qt::WindowMinimizeButtonHint);
    // Keep the batch and its busy guard alive while the main window receives input.
    QEventLoop previewLoop;
    connect(&dialog,&QDialog::finished,&previewLoop,&QEventLoop::quit);
    dialog.show();
    if (dialog.isVisible()) previewLoop.exec();
  } else {
    dialog.exec();
  }
  const bool accepted=dialog.result()==QDialog::Accepted;
  if(workRoot()!=root || projectId_!=project) return;
  if (!accepted || !apply->isEnabled()) {
    if (remeasure && table->rowCount()>0 && !acceptedCount) {
      completed=true;
      for (auto it=skippedStations.cbegin();it!=skippedStations.cend();++it)
        tunnelMeasureMessages_[it.key()]=title+tr(" · ")+it.value();
      const auto why=!preview.startupIssue.isEmpty() ? preview.startupIssue :
          skippedStations.isEmpty() ? tr("请检查参考站和测距") : skippedStations.first();
      tunnelStatus_->setText(title+tr(" · 无合格坐标 · ")+why+tr("（悬停定位状态查看各站原因）"));
      log("network_cancelled",{{"reason","no_valid_fix"},{"detail",why}});
      return;
    }
    tunnelStatus_->setText(title+tr(" · 已取消"));
    log("network_cancelled",{{"reason","preview_cancelled"}});
    return;
  }
  const auto currentForced=tunnel_forced::load(workSettings());
  if (projectEpoch_!=field.epoch || currentForced.corrupt ||
      tunnel_forced::encode(currentForced)!=tunnel_forced::encode(forced) ||
      QSettings(workSettings(),QSettings::IniFormat).value(tunnel_route::settings::configKey).toByteArray()!=routeBytes) {
    tunnelStatus_->setText(tr("工程或拐点设置已变更，请重新计算。"));
    log("network_cancelled",{{"reason","route_changed"}});
    return;
  }
  if (remeasure && (!sock_ || sock_->state()!=QAbstractSocket::ConnectedState ||
      (!projectRoot_.isEmpty() && !projectReady_) || property("workspaceCalibrationVersion").toString()!=field.calibration)) {
    log("network_cancelled",{{"reason","session_changed"}});
    tunnelStatus_->setText(tr("连接、工程或标定已变更，请重新测距。"));
    return;
  }
  for(auto it=nodes.cbegin();it!=nodes.cend();++it) {
    const auto d=tunnelDevices_.value(it.key());
    const bool unavailable=remeasure && preview.participants.contains(it.key()) &&
        (d.lastExpiredMs>=field.started || !rangingStationIssue(it.key()).isEmpty());
    const auto expectedRole=it->initial ? TunnelRole::InitialAnchor : TunnelRole::AdvancingAnchor;
    if (d.confirmed!=it->confirmed || d.position!=it->current || d.height!=it->height ||
        d.fixedAtMs!=it->fixedAt || unavailable || d.role!=expectedRole ||
        d.routeSide!=savedSides.value(it.key(),-1)) {
      log("network_cancelled",{{"reason","station_changed"},{"target",it.key()}});
      QMessageBox::information(this,title,tr("基站 %1 已变更或位置过期，请重新计算。").arg(it.key()));
      return;
    }
  }
  const auto previous=tunnelDevices_;
  for(auto it=preview.results.cbegin();it!=preview.results.cend();++it) {
    if(!it->accepted) continue;
    auto& d=tunnelDevices_[it.key()];
    d.survey=preview.surveys.value(it.key());
    d.optimizationBatch=batch;
    d.position=it->position;
    d.hiddenOnMap=false;
    if (remeasure) {
      const auto prior=previous.value(it.key());
      d.confirmed=true;
      d.fixedAtMs=field.fixedMs;
      d.references=preview.firstReferences.value(it.key());
      if (!prior.confirmed) d.history={};
      d.canRelocate=false;
      d.remeasured={batch,it->position};
      d.liveSurvey=preview.liveSurveys.value(it.key());
      d.liveSurvey["first_fix"]=!prior.confirmed;
      d.liveSurvey["free_batch"]=freeMode && !forced.enabled;
      // The manual comparison layer never participates in live or history fits.
      if (prior.hasManualPosition()) {
        d.liveSurvey["manual_x"]=prior.firstPosition().x();
        d.liveSurvey["manual_y"]=prior.firstPosition().y();
      }
    } else {
      d.history={batch,it->position};
      d.survey["history_constraints"]=preview.liveSurveys.value(it.key());
    }
  }
  const bool saveRoute=field.routeChanged || field.route.previewPending;
  field.route.previewPending=false;
  const auto staged=saveRoute ? tunnel_route::configBytes(field.route) : QByteArray();
  if(jointRequest){
    if((saveRoute && staged.isEmpty()) || !runRangeFit(true,previous,staged)){
      tunnelDevices_=previous;return;
    }
  } else if ((saveRoute && staged.isEmpty()) || !saveTunnelDevices(staged)) {
    tunnelDevices_=previous;
    log("network_cancelled",{{"reason","save_failed"}});
    QMessageBox::warning(this,title,tr("工程保存失败"));
    return;
  }
  if (remeasure) {
    // Keep the saved coordinates of skipped stations available for comparison.
    for (auto it=tunnelDevices_.begin();it!=tunnelDevices_.end();++it) {
      if (it->role!=TunnelRole::AdvancingAnchor && it->role!=TunnelRole::InitialAnchor) continue;
      it->skippedInLastBatch=!remeasureMap_->positions.contains(it.key());
      it->hiddenOnMap=it->skippedInLastBatch;
    }
  }
  QSet<QString> moved;
  for(auto it=preview.results.cbegin();it!=preview.results.cend();++it) {
    if (!it->accepted) continue;
    tunnelMeasureMessages_.remove(it.key());
    const auto prior=previous.value(it.key());
    if (remeasure || !prior.confirmed || prior.position!=it->position) moved.insert(it.key());
  }
  for(auto it=tunnelFixes_.begin();it!=tunnelFixes_.end();) {
    const auto affected=[&](const QString& key){return moved.contains(key);};
    if(preview.results.value(it.key()).accepted || std::any_of(it->references.cbegin(),it->references.cend(),affected) ||
       std::any_of(it->wallReferences.cbegin(),it->wallReferences.cend(),affected)) {
      tunnelMeasureMessages_.remove(it.key());it=tunnelFixes_.erase(it);
    } else ++it;
  }
  if (field.routeChanged) invalidateTunnelRouteCandidates();
  emit tunnelSectionChanged();
  completed=true;
  log("network_applied",{{"applied",acceptedCount},{"first_confirmed",newCount},{"skipped",skippedStations.size()}});
  projectLog(tr("应用%1，批次 %2").arg(title,batch));
  QString summary=title+tr(" · 已应用 %1 台").arg(acceptedCount);
  if (newCount>0) summary+=tr("，首次自动确认 %1 台").arg(newCount);
  if (!skippedStations.isEmpty()) {
    summary+=tr("，跳过 %1 台").arg(skippedStations.size());
    if (remeasure) {
      for (auto it=skippedStations.cbegin(); it!=skippedStations.cend(); ++it)
        tunnelMeasureMessages_[it.key()]=title+tr(" · ")+it.value();
      summary+=tr("\n%1 · %2").arg(skippedStations.firstKey().right(6),skippedStations.first());
      if (skippedStations.size()>1) summary+=tr("（悬停设备状态查看各站原因）");
    }
  }
  tunnelStatus_->setText(summary);
  if (auto* compare=findChild<QComboBox*>("compareTunnelSurvey")) compare->setCurrentIndex(0);
  if (!remeasure || jointRequest) renderTunnelMap(true);
}
