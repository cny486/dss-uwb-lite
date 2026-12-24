// UI and live acquisition only. TunnelSurvey also runs offline for regression tests.
struct AppWindow::NetworkMeasurement : tunnel_network::Measurement {
  std::function<void(const tunnel_network::Stations&)> onStations;
  tunnel_route::Config route;
  QMap<QString,int> sides;
  bool routeChanged=false;
  int previousNeighbors=8;
};

bool AppWindow::measureTunnelNetwork(NetworkMeasurement& field)
{
  const auto connected=[&] {
    return sock_ && sock_->state()==QAbstractSocket::ConnectedState && field.epoch==projectEpoch_ &&
        (projectRoot_.isEmpty() || projectReady_) && !calibrationSessionActive_ &&
        property("workspaceCalibrationVersion").toString()==field.calibration;
  };
  if (!connected() || calibrationAckWaitLoop_ || calibrationChannelAckWaitLoop_ || calibrationMeasureEndPending_) {
    tunnelStatus_->setText(tr("请检查后端连接、工程同步和标定状态后再重新测距。"));
    return false;
  }
  field.useFixedControlsOnly();
  field.pairs.clear();
  field.links.clear();
  field.distances.clear();
  field.original.clear();
  field.exclusions.clear();
  field.skipped.clear();
  field.fixedMs=0;
  field.routeChanged=false;
  field.started=availabilityTimeMs();
  QScopedValueRollback<QString> batch(debugNetworkBatch_,field.batch);
  QScopedValueRollback<QString> measurement(debugMeasurementId_,field.batch);
  QScopedValueRollback<int> roundNumber(debugMeasurementRound_,0);
  QScopedValueRollback<QString> target(tunnelMeasuringKey_);
  const auto available=[&](const QString& key, const UwbDeviceEntry& entry) {
    if (!rangingStationIssue(key).isEmpty() || tunnelOnlineIps_.value(key)!=entry.ip ||
        tunnelKeyForIp(entry.ip)!=key || normalizeUuid6(ip_uuid_suffix_.value(entry.ip))!=entry.uuid6 ||
        tunnelDevices_.value(key).positionExpired || tunnelDevices_.value(key).lastExpiredMs>=field.started) return false;
    for (const auto& ip:lastSensors_) {
      if (ip!=entry.ip && normalizeUuid6(ip_uuid_suffix_.value(ip)).right(4)==entry.uuid6.right(4)) return false;
    }
    return true;
  };
  QVector<UwbDeviceEntry> devices;
  QMap<QString,int> index;
  tunnel_network::Stations fixedStations;
  for (auto it=field.nodes.cbegin();it!=field.nodes.cend();++it) {
    if (it->initial && !it->confirmed) {
      field.skipped[it.key()]=tr("初始站坐标未确认");
      continue;
    }
    const auto ip=tunnelOnlineIps_.value(it.key());
    const UwbDeviceEntry device{ip,normalizeUuid6(ip_uuid_suffix_.value(ip))};
    if (!available(it.key(),device)) {
      const auto issue=rangingStationIssue(it.key());
      field.skipped[it.key()]=issue.isEmpty() ? tr("短地址冲突或身份变更") : issue;
      tracePosition("network_unavailable",{{"station",it.key()},{"reason",field.skipped[it.key()]}});
      continue;
    }
    index[it.key()]=devices.size();
    devices.append(device);
    if (it->initial) fixedStations[it.key()]={it->current,{},it->height,true};
  }
  const int fixed=fixedStations.size();
  AnchorGeometry geometry;
  for (const auto& station:fixedStations) geometry.add(station.original-fixedStations.first().original);
  if (fixed<3 || !geometry.usable()) {
    tunnelStatus_->setText(tr("全部重新推进至少需要 3 台坐标已录入、在线且不共线的初始基站。当前可用 %1 台。").arg(fixed));
    return false;
  }
  if (fixed==devices.size()) {
    tunnelStatus_->setText(tr("请先录入初始站坐标并检查在线状态。当前可用初始站 %1 台、推进站 %2 台，每个推进站至少需要 3 个邻站。")
                          .arg(fixed).arg(devices.size()-fixed));
    return false;
  }
  if (field.onStations) field.onStations(fixedStations);
  // Use the same UUID window on every run, independent of prior positions.
  auto ordered=index.keys();
  std::stable_sort(ordered.begin(),ordered.end(),[](const QString& a,const QString& b) {
    return a.right(6).toUpper()<b.right(6).toUpper();
  });
  field.orderForced(ordered);
  const auto plan=tunnel_network::firstFixPairs(ordered,fixedStations);
  QMap<QString,QVector<int>> tasks;
  const auto addPair=[&](const tunnel_network::Pair& pair, const QString& selection,const QString& targetKey) {
    const int group=field.pairs.size();
    field.pairs.append(pair);
    field.distances.append(QVector<double>(field.rounds,0));
    field.links[pair.first].insert(pair.second,group);
    field.links[pair.second].insert(pair.first,group);
    tracePosition("network_pair",{{"group",group+1},{"first",pair.first},{"second",pair.second},
        {"target",targetKey},{"selection",selection}});
    return group;
  };
  for (const auto& pair:plan) {
    tasks[pair.first].append(addPair(pair,"uuid_order",pair.first));
  }
  // Extend the window across consecutive stations on the same wall.
  for (int i=0;i<ordered.size();++i) {
    const auto& key=ordered.at(i);
    if (fixedStations.contains(key)) continue;
    for (int j=i-1;j>=0 && j>=i-field.previousNeighbors;--j) {
      const auto& ref=ordered.at(j);
      if (!field.links.value(key).contains(ref))
        tasks[key].append(addPair({key,ref},"cross_link",key));
    }
  }
  const auto peerFor=[&](const tunnel_network::Pair& p) {
    return p.first==tunnelMeasuringKey_ ? p.second : p.first;
  };
  for (auto it=field.nodes.cbegin();it!=field.nodes.cend();++it) {
    auto& state=networkStatus_[it.key()];
    if (field.skipped.contains(it.key())) {
      state.stage=tr("已跳过");
      state.reason=field.skipped.value(it.key());
    } else if (!it->initial) {
      state.stage=tr("等待测距");
    }
  }

  QDialog progress(this);
  remeasureDialog_=&progress;
  progress.setObjectName("networkMeasurement");
  progress.setWindowTitle(tr("全部重新推进"));
  progress.setWindowFlag(Qt::WindowMinimizeButtonHint);
  auto* layout=new QVBoxLayout(&progress);
  layout->addWidget(new QLabel(tr("固定初始站 %1 台  ·  重新定位 %2 台  ·  每轮计划 %3 对  ·  跳过 %4 台")
                          .arg(fixed).arg(devices.size()-fixed).arg(field.pairs.size()).arg(field.skipped.size())));
  layout->addWidget(new QLabel(tr("本批只用固定初始站坐标和新测距离计算。停止测量会保留原坐标。")));
  auto* status=new QLabel;
  auto* detail=new QLabel;
  auto* latest=new QLabel(tr("等待首个测距结果"));
  auto* bar=new QProgressBar;
  bar->setRange(0,field.pairs.size()*field.rounds);
  bar->setValue(0);
  layout->addWidget(status);
  layout->addWidget(detail);
  layout->addWidget(latest);
  layout->addWidget(bar);
  auto* stop=new QPushButton(tr("停止测量"));
  stop->setObjectName("stopNetworkMeasurement");
  layout->addWidget(stop,0,Qt::AlignRight);
  connect(stop,&QPushButton::clicked,&progress,&QDialog::reject);
  bool stopped=false;
  connect(&progress,&QDialog::rejected,&progress,[&]{
    stopped=true;
    if (!uwbAutoSessionActive_) return;
    uwbAutoCancelled_=true;
    if (uwbWaitLoop_) uwbWaitLoop_->quit();
  });
  refreshTunnelDevices();
  progress.setMinimumWidth(440);
  progress.show();
  UwbSerialPairControl control;
  control.running=[&]{return !stopped && connected();};
  control.stationAvailable=[&](int group) {
    const auto& pair=field.pairs.at(group-1);
    return available(pair.first,devices.at(index.value(pair.first))) &&
           available(pair.second,devices.at(index.value(pair.second)));
  };
  int completed=0;
  const auto collect=[&](const QVector<int>& groups,int round,const QString& phase,
                         tunnel_network::Measurement* verification=nullptr) {
    if (groups.isEmpty()) return true;
    const bool retry=phase=="retry" || verification;
    const bool extra=phase=="extra";
    const QString action=verification ? tr("弯道独立复测") : retry ? tr("异常补测") :
                          extra ? tr("增加参考站") : tr("测距中");
    if (retry || extra) bar->setMaximum(bar->maximum()+groups.size());
    debugMeasurementRound_=round+1;
    QVector<AutoUwbScheduleItem> schedule;
    for (int group:groups) {
      const auto& pair=field.pairs.at(group);
      schedule.append({1,group+1,index.value(pair.first),index.value(pair.second),4});
    }
    const auto caption=tr("%1 · %2 · 第 %3/%4 轮").arg(tunnelMeasuringKey_.right(6),action)
        .arg(round+1).arg(field.rounds);
    networkStatus_[tunnelMeasuringKey_].stage=tr("%1 %2/%3").arg(action).arg(round+1).arg(field.rounds);
    refreshTunnelDeviceRows(tunnelDeviceRows_,QDateTime::currentMSecsSinceEpoch());
    const auto feedback=[&](int group,const QString& message) {
      const auto& pair=field.pairs.at(group-1);
      const int current=completed+groups.indexOf(group-1)+1;
      status->setText(tr("%1    总进度 %2 / %3").arg(caption).arg(current).arg(bar->maximum()));
      detail->setText(tr("%1 ↔ %2    %3").arg(pair.first.right(6),pair.second.right(6),message));
      if (message.startsWith(tr("成功")))
        latest->setText(tr("最近实测    %1").arg(detail->text()));
      bar->setValue(current-1);
      tracePosition("network_progress",{{"group",group},{"station",peerFor(pair)},{"state",message},{"phase",phase}});
    };
    UwbAutoRunReport report;
    if (control.running())
      runAutoUwbRanging(devices,4,false,false,false,schedule,tr("全部重新推进 · ")+caption,4,&report,feedback,&control);
    if (!control.running() || report.cancelled || !report.completed) {
      tunnelStatus_->setText(stopped ? tr("全部重新推进 · 已停止测量") : tr("测距中断，请检查连接、工程和标定状态。"));
      return false;
    }
    for (int group:groups) {
      const auto& pair=field.pairs.at(group);
      const double distance=control.stationAvailable(group+1) ? report.rangesByGroup.value(group+1) : 0;
      for (const auto& key:{pair.first,pair.second}) {
        auto& state=networkStatus_[key];
        ++state.tasks;
        if (distance<=0) ++state.failed;
        if (retry) ++state.retries;
        if (extra) ++state.extra;
      }
      // An independent bend check has its own empty slots. A failed retry
      // never overwrites a previous observation in the main batch.
      if (std::isfinite(distance) && distance>0) {
        auto& destination=verification ? *verification : static_cast<tunnel_network::Measurement&>(field);
        destination.distances[group][round]=distance;
        destination.original[{group,round}]=report.originalByGroup.value(group+1);
      }
      if (retry || extra) {
        tracePosition("network_supplement",{{"group",group+1},{"station",peerFor(pair)},{"phase",phase},
            {"distance_m",distance},{"received",distance>0}});
      }
    }
    completed+=groups.size();
    bar->setValue(completed);
    return true;
  };

  // Retain each rejected sample in the log, but never count a replacement
  // as a new independent round. Do not retry an endlessly failing link.
  const auto online=[&](const QString& key) {
    return index.contains(key) && available(key,devices.at(index.value(key)));
  };
  const auto liveStations=[&](tunnel_network::Stations current) {
    current.removeIf([&](auto it){return !online(it.key());});
    return current;
  };
  QSet<QPair<int,int>> retried;
  const auto validate=[&](const QString& key,int round) {
    debugMeasurementRound_=round+1;
    for (int pass=0;pass<2;++pass) {
      // Only fixed references have trustworthy geometry before the joint fit.
      // A changed distance to a previously confirmed moving station is data,
      // not grounds for deleting a link from the current network.
      auto check=field.checkRound(key,round,liveStations(fixedStations));
      QVector<int> retry;
      for (auto it=check.rejected.cbegin();it!=check.rejected.cend();++it) {
        const int group=it.key();
        const auto& pair=field.pairs.at(group);
        const auto slot=qMakePair(group,round);
        const bool repeat=pass==0 && !retried.contains(slot) && control.stationAvailable(group+1);
        ++networkStatus_[pair.first].anomalies;
        ++networkStatus_[pair.second].anomalies;
        tracePosition("network_anomaly",{{"group",group+1},{"station",peerFor(pair)},{"reason",it.value()},
            {"distance_m",field.distances[group][round]},{"retry",repeat},
            {"anchors",QJsonArray::fromStringList(check.anchors)}});
        if (repeat) {
          retried.insert(slot);
          retry.append(group);
        } else {
          field.exclusions[slot]=it.value();
        }
      }
      if (retry.isEmpty()) break;
      if (!collect(retry,round,"retry")) return false;
    }
    return true;
  };

  // One retry per missing slot on a link that worked in another round.
  // Never keep probing a fully blocked link or count retries as extra rounds.
  const auto recoverLoss=[&](const QString& key,const QVector<int>& scheduled) {
    for (int round=0;round<field.rounds;++round) {
      QVector<int> retry;
      for (int group:scheduled) {
        const auto& values=field.distances.at(group);
        if (values.at(round)>0 || retried.contains({group,round}) ||
            !control.stationAvailable(group+1)) continue;
        int valid=0;
        for (int r=0;r<field.rounds;++r)
          if (values.at(r)>0 && !field.exclusions.contains({group,r})) ++valid;
        if (valid>0 && valid<tunnel_rounds::required(field.rounds)) {
          retried.insert({group,round});
          retry.append(group);
        }
      }
      if (!retry.isEmpty() && (!collect(retry,round,"retry") || !validate(key,round))) return false;
    }
    return true;
  };

  // Track dependencies of each provisional coordinate. A reference that went
  // offline while another pair was being measured cannot support a route alert.
  tunnel_network::Stations stations=fixedStations;
  QMap<QString,QStringList> dependencies;
  const auto usableStations=[&] {
    auto result=liveStations(stations);
    bool changed;
    do {
      changed=false;
      for (auto it=dependencies.cbegin();it!=dependencies.cend();++it) {
        if (!result.contains(it.key())) continue;
        for (const auto& ref:it.value()) {
          if (result.contains(ref)) continue;
          result.remove(it.key());
          changed=true;
          break;
        }
      }
    } while (changed);
    return result;
  };
  const auto seed=[&](const QString& key,const tunnel_network::Measurement& data,
                      tunnel_network::Stations& refs,const QString& phase) {
    refs.remove(key);
    NetworkPreview trial;
    auto free=data;
    free.freeCoordinates=true;
    free.section={};
    const bool ok=free.initializeStation(key,refs,trial);
    auto details=trial.initializations.last().toObject();
    details["phase"]=phase;
    tracePosition("network_precheck",details);
    if (phase!="route_verify") {
      auto& state=networkStatus_[key];
      state.stage=ok ? tr("初算通过") : tr("待补充参考");
      state.reason=trial.skipped.value(key);
      if (ok) {
        stations[key]=refs.value(key);
        dependencies[key]=trial.firstReferences.value(key);
      }
      // Replacing the entire display also drops invalidated references and
      // superseded estimates. Independent bend checks never publish a fix.
      if (field.onStations) field.onStations(usableStations());
    }
    return ok;
  };
  // Entrance lines may only use available fixed controls.
  const auto analyze=[&](const QString& key,const tunnel_route::Samples& samples) {
    auto base=field.section;
    for (int side=0;side<2;++side) {
      auto& wall=base.walls[side];
      if (!wall.valid) continue;
      for (const auto& ref:wall.anchors) {
        const auto sample=samples.constFind(ref);
        if (sample==samples.cend() || !sample->initial || !sample->valid ||
            (!wall.inferred && sample->side!=tunnel_route::Unknown && sample->side!=side) ||
            (!wall.inferred && QLineF(base.project(side,sample->point),sample->point).length()>field.route.snap) ||
            QLineF(sample->point,field.nodes.value(ref).current).length()>field.route.snap) {
          wall.valid=false;
          break;
        }
      }
    }
    return tunnel_route::analyze(field.route,base,samples).value(key);
  };
  QMap<QPair<QString,int>,int> ignoredEntries;
  QSet<QString> ignoredExits, unverified;
  const auto samplesFor=[&](const QString& key,const tunnel_network::Stations& refs) {
    tunnel_route::Samples samples;
    for (auto it=refs.cbegin();it!=refs.cend();++it) {
      if (it.key()!=key && unverified.contains(it.key())) continue;
      samples[it.key()]={it->original,field.sides.value(it.key(),tunnel_route::Unknown),it->fixed};
    }
    return samples;
  };
  const auto inspectRoute=[&](const QString& key) {
    if (!field.route.widthEnabled && !field.route.lineEnabled) return true;
    auto refs=usableStations();
    if (!refs.contains(key)) return true;
    auto samples=samplesFor(key,refs);
    auto decision=analyze(key,samples);
    const auto logDecision=[&](const QString& phase,const tunnel_route::Decision& d,bool verified) {
      tracePosition("network_route_check",{{"target",key},{"phase",phase},{"section_id",d.section.id},
          {"mode",d.section.mode},{"side",d.side},{"turn",d.turn},{"deviation_m",d.deviation},
          {"alert_m",field.route.alert},{"trend",d.trend},{"suspect",d.suspect},
          {"exit_ready",d.exitReady},{"suggested_start",d.suggestedStart},{"verified",verified},
          {"warning",d.warning}});
    };
    logDecision("precheck",decision,false);
    const auto section=decision.section.id;
    const auto sideKey=qMakePair(section,decision.side);
    const int direction=decision.deviation<0 ? -1 : 1;
    if (decision.hasDeviation && (std::abs(decision.deviation)<=field.route.snap ||
        ignoredEntries.value(sideKey)!=direction)) ignoredEntries.remove(sideKey);
    if (!decision.suspect && !decision.exitReady) return true;
    const bool exit=decision.exitReady;
    if (!exit) unverified.insert(key);
    if (!field.route.pause || (exit ? ignoredExits.contains(section) : ignoredEntries.contains(sideKey))) return true;
    const auto first=decision;
    // Use only fresh observations for every independent check. In particular
    // never fill missing verification rounds from the initial measurement.
    bool interrupted=false;
    const auto verify=[&] {
      refs=usableStations();
      if (!refs.contains(key)) return false;
      const auto neighbors=field.links.value(key);
      QVector<int> groups;
      for (const auto& ref:dependencies.value(key)) {
        const int group=neighbors.value(ref,-1);
        if (group>=0 && refs.contains(ref) && control.stationAvailable(group+1)) groups.append(group);
      }
      if (groups.size()<3) return false;
      auto check=static_cast<const tunnel_network::Measurement&>(field);
      check.exclusions.clear();
      for (auto& distances:check.distances) distances.fill(0);
      for (int round=0;round<field.rounds;++round) {
        if (!collect(groups,round,"route_verify",&check)) {
          interrupted=true;
          return false;
        }
      }
      refs=usableStations();
      if (!refs.contains(key) || !seed(key,check,refs,"route_verify")) return false;
      samples=samplesFor(key,refs);
      decision=analyze(key,samples);
      const bool matching=decision.section.id==first.section.id && decision.turn==first.turn &&
          (exit ? decision.exitReady : decision.suspect && decision.hasDeviation &&
           decision.side==first.side && decision.side!=tunnel_route::Unknown &&
           decision.deviation*first.deviation>0);
      logDecision("route_verify",decision,matching);
      return matching;
    };
    bool verified=false;
    for (int request=0;request<2;++request) {
      if (!exit || request>0) {
        unverified.insert(key);
        verified=verify();
        if (interrupted || !control.running()) return false;
        if (!verified) {
          tracePosition("network_route_unconfirmed",{{"target",key},{"exit",exit},{"request",request}});
          return true;
        }
        unverified.remove(key);
      }
      if (!control.running()) return false;
      if (!(field.route.pause && ((verified && decision.suspect) || decision.exitReady))) return true;
      const int action=tunnel_route::askTransition(&progress,field.route,samples,key,decision,request==0);
      tracePosition("network_route_prompt",{{"target",key},{"exit",exit},{"action",action},
          {"verified",verified},{"request",request},{"section_id",section}});
      if (action<0 || !control.running() || !usableStations().contains(key)) {
        tunnelStatus_->setText(action<0 ? tr("全部重新推进 · 已停止测量") :
            tr("暂停期间设备、工程或标定状态发生变化，测量中断。"));
        return false;
      }
      if (action==1) {
        field.routeChanged=true;
        return true;
      }
      if (action==2 && request==0) continue;
      if (exit) ignoredExits.insert(section);
      else ignoredEntries.insert(sideKey,direction);
      break;
    }
    return true;
  };
  QMap<QString,int> added;
  const auto precheck=[&](const QString& key,bool backfill) {
    auto refs=usableStations();
    if (!online(key)) return true;
    const auto phase=backfill ? QStringLiteral("backfill") : QStringLiteral("initial");
    const bool bridge=!backfill && field.needsBridge(key,refs);
    bool solved=seed(key,field,refs,phase);
    if (!solved || bridge) {
      const int center=ordered.indexOf(key);
      QStringList candidates;
      for (int step=1;step<ordered.size();++step) {
        if (backfill && center+step<ordered.size()) candidates.append(ordered.at(center+step));
        if (center>=step) candidates.append(ordered.at(center-step));
      }
      while (added.value(key)<tunnel_link::supplementsPerRound && online(key)) {
        // Prefer a reference that can restore geometry in several failed
        // rounds. Keep the nearest UUID for ties or missing cross-links.
        QVector<QVector<QPointF>> incomplete;
        for (int round=0;round<field.rounds;++round) {
          const auto fit=field.checkRound(key,round,refs);
          QVector<QPointF> points;
          for (const auto& obs:fit.ranges) points.append(obs.anchor);
          if (tunnel_link::needsSupplement(points)) incomplete.append(points);
        }
        QString ref;
        int best=-1;
        for (const auto& candidate:candidates) {
          if (!refs.contains(candidate) || field.links.value(key).contains(candidate)) continue;
          int restored=0;
          for (auto points:incomplete) {
            points.append(refs.value(candidate).original);
            if (!tunnel_link::needsSupplement(points)) ++restored;
          }
          if (restored>best) {
            ref=candidate;
            best=restored;
          }
        }
        if (ref.isEmpty()) break;
        const int group=addPair({key,ref},backfill ? "backfill_reference" : "extra_reference",key);
        ++added[key];
        for (int round=0;round<field.rounds;++round) {
          if (!collect({group},round,"extra") || !validate(key,round)) return false;
        }
        stations.remove(key);
        dependencies.remove(key);
        refs=usableStations();
        if (!online(key)) return true;
        solved=seed(key,field,refs,phase);
        if (solved && !bridge) break;
      }
    }
    if (!solved) {
      networkStatus_[key].stage=field.forced.enabled ? tr("已跳过") : backfill ? tr("待联合解算") : tr("待回补");
      return true;
    }
    return inspectRoute(key);
  };
  for (const auto& key:ordered) {
    if (fixedStations.contains(key)) continue;
    tunnelMeasuringKey_=key;
    if (field.forced.enabled && !tunnel_forced::isFree(field.forced,key)) {
      tunnel_forced::Axis axis;
      const auto issue=tunnel_forced::axisFor(field.forced,field.batchSites(usableStations()),key,axis);
      if (!issue.isEmpty()) {
        field.skipped[key]=issue;
        networkStatus_[key].stage=tr("已跳过");
        networkStatus_[key].reason=issue;
        continue;
      }
    }
    const auto scheduled=tasks.value(key);
    for (int round=0;round<field.rounds;++round) {
      if (!control.running() || !collect(scheduled,round,"scheduled") || !validate(key,round)) return false;
    }
    if (!recoverLoss(key,scheduled) || !precheck(key,false)) return false;
  }
  // Later stations may now provide enough independent references for a
  // skipped station, including links already measured in the opposite order.
  for (auto it=ordered.crbegin();!field.forced.enabled && it!=ordered.crend();++it) {
    const auto& key=*it;
    if (fixedStations.contains(key) || stations.contains(key) || !online(key)) continue;
    tunnelMeasuringKey_=key;
    if (!control.running() || !precheck(key,true)) return false;
  }
  if (!control.running()) return false;
  for (auto it=index.cbegin();it!=index.cend();++it) {
    if (!available(it.key(),devices.at(it.value())))
      field.skipped[it.key()]=tr("测量中位置过期或设备不可用");
  }
  field.fixedMs=QDateTime::currentMSecsSinceEpoch();
  if (field.onStations) field.onStations(usableStations());
  progress.hide();
  return true;
}
