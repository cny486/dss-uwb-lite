// One JSON line per independent experiment. The input deliberately excludes
// advancing coordinates, side labels and chainage. Only observed ranges,
// surveyed controls, antenna heights and optional user presets are available.
static QJsonArray simulateCase(const QJsonObject& input)
{
  AppWindow w;
  tunnel_route::Config route;
  for (const auto& value:input["starts"].toArray()) {
    tunnel_route::Turn turn;
    turn.start=value.toString();
    route.turns.append(turn);
  }
  require(tunnel_route::settings::validate(route).isEmpty(),"invalid preset");
  tunnel_network::Measurement initial;
  initial.epoch=w.projectEpoch_;
  initial.rounds=3;
  initial.limit=0.5;
  initial.repeatLimit=0.75;
  initial.freeCoordinates=true;
  initial.section.id=initial.section.mode="entrance";
  for (const auto& value:input["nodes"].toArray()) {
    const auto row=value.toArray();
    const auto key=row.at(0).toString();
    const bool fixed=row.size()==4;
    require((fixed || row.size()==2) && !initial.nodes.contains(key) &&
            tunnel_route::settings::isStationKey(key),"invalid station");
    const auto ip="offline-"+key;
    w.lastSensors_.append(ip);
    w.tunnelOnlineIps_[key]=ip;
    w.ip_uuid_suffix_[ip]=key;
    w.tunnelDevices_[key].routeSide=tunnel_route::Unknown;
    const QPointF p=fixed ? QPointF(row[2].toDouble(),row[3].toDouble()) : QPointF();
    initial.nodes[key]={p,p,row[1].toDouble(),1,fixed,fixed,{}};
  }
  for (const auto& turn:route.turns)
    require(initial.nodes.contains(turn.start) && !initial.nodes.value(turn.start).initial,"bad start");
  const auto links=input["links"].toObject();
  QJsonArray batches;
  for (int run=0;run<input["runs"].toInt();++run) {
    Measurement m;
    m.previousNeighbors=input["neighbors"].toInt(m.previousNeighbors);
    static_cast<tunnel_network::Measurement&>(m)=initial;
    m.batch=QString::number(run+1);
    m.route=route;
    for (auto it=m.nodes.cbegin();it!=m.nodes.cend();++it) m.sides[it.key()]=tunnel_route::Unknown;
    w.events.clear();
    w.networkStatus_.clear();
    w.packets=w.matched=w.verification=w.retries=0;
    // Reserve 6 main and 6 independent samples per edge per batch. A
    // different schedule cannot shift the next batch's noise or packet loss.
    QMap<QPair<QString,bool>,int> counts;
    QSet<QString> received;
    w.simulatedRange=[&](QString a,QString b,bool independent) {
      if (a>b) a.swap(b);
      const QString edge=a+"/"+b;
      if (!links.contains(edge)) return 0.;
      const auto series=links.value(edge).toArray();
      const int i=counts[{edge,independent}]++;
      const int slot=run*12+(independent?6:0)+i;
      require(i<6 && slot<series.size(),"range sequence exhausted "+edge);
      const double distance=series[slot].toDouble();
      if (distance>0 && !independent) received.insert(edge);
      return distance;
    };
    QJsonArray prompts;
    QTimer click;
    QObject::connect(&click,&QTimer::timeout,[&] {
      auto* dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());
      if (!dialog) return;
      auto* station=dialog->findChild<QComboBox*>("transitionStation");
      auto* button=dialog->findChild<QPushButton*>("transitionConfirm");
      require(station && button,"unexpected dialog");
      prompts.append(QJsonObject{{"target",w.tunnelMeasuringKey_},{"start",station->currentData().toString()},
          {"exit",button->text().contains("出弯")},{"confirmed",button->isEnabled()}});
      if (!button->isEnabled()) button=dialog->findChild<QPushButton*>("transitionIgnore");
      require(button && button->isEnabled(),"cannot dismiss prompt");
      button->click();
    });
    click.start(1);
    require(w.measureTunnelNetwork(m),"interrupted "+w.status.text());
    click.stop();
    const auto out=tunnel_route::solveLive(m,m.route,m.sides);
    // Decide before the simulated operator changes the project snapshot.
    const bool autoApply=!m.routeChanged && out.autoApply(initial.nodes);
    QJsonArray results;
    for (auto it=initial.nodes.begin();it!=initial.nodes.end();++it) {
      if (it->initial) continue;
      const auto key=it.key();
      const auto r=out.results.value(key);
      QJsonObject row{{"id",key},{"ok",r.accepted}};
      if (r.accepted) {
        const auto detail=out.liveSurveys.value(key);
        row["xy"]=QJsonArray{r.position.x(),r.position.y()};
        row["free"]=QJsonArray{detail["free_x_m"],detail["free_y_m"]};
        row["side"]=detail["route_side"].toInt(-1);
        row["mode"]=detail["mode"];
        row["snapped"]=detail["used_wall"].toBool();
        row["mirror"]=r.ambiguous;
        if (r.ambiguous) row["mirror_gap_m"]=QLineF(r.position,r.alternative).length();
        row["review"]=out.review.value(key);
        row["residual"]=r.after;
        // Simulated operator applies all candidates, even those flagged
        // for review. Never use the oracle to select a branch or replace XY.
        it->confirmed=true;
        it->current=r.position;
        it->fixedAt=m.fixedMs;
        it->survey=out.surveys.value(key);
        it->first={it->survey["original_x"].toDouble(),it->survey["original_y"].toDouble()};
      } else row["reason"]=out.skipped.value(key,r.reason);
      results.append(row);
    }
    if (!out.liveSurveys.isEmpty()) route=m.route;
    QJsonArray turns;
    for (const auto& turn:route.turns) turns.append(QJsonArray{turn.start,turn.exit});
    batches.append(QJsonObject{{"packets",w.packets},{"received",w.matched},
        {"edges",int(received.size())},{"retry",w.retries},{"verify",w.verification},
        {"unconfirmed",w.events["network_route_unconfirmed"]},
        {"backfill",w.events["backfill_success"]},{"auto_apply",autoApply},
        {"prompts",prompts},{"turns",turns},{"results",results}});
  }
  return batches;
}

static int simulateCases(const QString& name)
{
  QFile file(name);
  require(file.open(QIODevice::ReadOnly),name);
  while (!file.atEnd()) {
    const auto input=QJsonDocument::fromJson(file.readLine()).object();
    require(input["runs"].toInt()>0 && input.contains("links"),"invalid simulation input");
    const auto line=QJsonDocument(simulateCase(input)).toJson(QJsonDocument::Compact);
    std::puts(line.constData());
    std::fflush(stdout);
    QApplication::processEvents();
  }
  return 0;
}
