// One pending pair, including capability/role setup performed by the backend.
void AppWindow::runResidentRound(const QVector<UwbDeviceEntry>& devices,
    const QVector<AutoUwbScheduleItem>& schedule,const UwbSerialPairControl& control,
    UwbAutoRunReport& report,const std::function<void(int,const QString&)>& feedback)
{
  QSettings cfg(workSettings(),QSettings::IniFormat);
  const int n=cfg.value("Fusion/N",3).toInt(),f=cfg.value("Fusion/F",5).toInt(),t=cfg.value("Fusion/T",100).toInt();
  const auto epoch=projectEpoch_;
  const auto sessions=fastSessions_;
  const auto& master=devices.first();
  const auto endpoint=[&](const UwbDeviceEntry& d){
    return QJsonObject{{"ip",d.ip},{"session",sessions.value(d.ip)},{"identity",tunnelKeyForIp(d.ip)},{"uuid6",d.uuid6}};
  };
  const auto valid=[&](const UwbDeviceEntry& d){
    return !sessions.value(d.ip).isEmpty() && sessions.value(d.ip)==fastSessions_.value(d.ip) &&
        projectAllows(d.ip) && lastSensors_.contains(d.ip) && normalizeUuid6(ip_uuid_suffix_.value(d.ip))==d.uuid6;
  };
  uwbAutoSessionActive_=true;uwbAutoCancelled_=false;
  const auto running=[&]{return !uwbAutoCancelled_ && !calibrationSessionActive_ && !fusionSampling_ &&
      projectReady_ && !epoch.isEmpty() && projectEpoch_==epoch && control.running() && valid(master);};
  for(const auto& item:schedule){
    if(!running())break;
    const auto& station=devices.at(item.targetIndex);
    if(!control.stationAvailable(item.group)||!valid(station)){feedback(item.group,tr("常驻 · 基站不可用"));continue;}
    const auto token=QUuid::createUuid().toString(QUuid::WithoutBraces);
    QElapsedTimer clock;clock.start();
    QEventLoop loop;QTimer alarm;alarm.setSingleShot(true);alarm.setTimerType(Qt::PreciseTimer);
    connect(&alarm,&QTimer::timeout,&loop,&QEventLoop::quit);
    int code=0;double meters=0; qint64 received=0;
    const int timeout=1600+qBound(50,t,500);
    residentReceive_=[&](const QJsonObject& d,qint64 when){
      if(code||clock.elapsed()>=timeout||d["token"].toString()!=token||d["epoch"].toString()!=epoch)return;
      const int status=d["status"].toInt();
      if(status==4){
        const double value=d["distance"].toDouble();
        if(!std::isfinite(value)||value<=0||d["ip"].toString()!=master.ip||d["target_ip"].toString()!=station.ip||
           d["session_id"].toString()!=sessions.value(master.ip)||d["target_session"].toString()!=sessions.value(station.ip))return;
        meters=value;received=when;
      }else if(status<6||status>10)return;
      code=status;loop.quit();
    };
    feedback(item.group,tr("常驻 · 等待单站结果"));
    sendJson({{"kind","request"},{"action","uwb_v2"},{"id",token},{"params",QJsonObject{
        {"source",endpoint(master)},{"target",endpoint(station)},{"n",n},{"f",f},{"t",t%10?-1:t/10}}}});
    uwbWaitLoop_=&loop;
    while(!code && running() && valid(station) && control.stationAvailable(item.group) && clock.elapsed()<timeout){
      alarm.start(qMax(1,timeout-int(clock.elapsed())));loop.exec();alarm.stop();
    }
    uwbWaitLoop_=nullptr;residentReceive_={};
    if(!code && projectEpoch_==epoch && sock_ && sock_->state()==QAbstractSocket::ConnectedState)
      sendJson({{"kind","request"},{"action","uwb_v2"},{"id","cancel-"+token},{"params",QJsonObject{{"cancel",token}}}});
    const bool ok=code==4 && running() && valid(station) && control.stationAvailable(item.group);
    if(ok){report.rangesByGroup.insert(item.group,meters);report.rangeTimeByGroup.insert(item.group,received);}
    const QString reason=ok?tr("%1 m").arg(meters,0,'f',3):code==6?tr("测距超时"):code==7?tr("设备忙"):
        code==8?tr("角色未就绪"):code==9?tr("射频故障"):code==10?tr("请求被拒绝"):tr("等待超时或连接中断");
    tracePosition("pair_result",{{"mode","resident_v2"},{"target",tunnelKeyForIp(station.ip)},{"token",token},
        {"elapsed_ms",double(clock.elapsed())},{"status",code},{"result",reason},{"distance_m",ok?meters:0}});
    feedback(item.group,tr("常驻 · %1 · %2 ms").arg(reason).arg(clock.elapsed()));
  }
  report.cancelled=!running();report.completed=!report.cancelled;uwbAutoSessionActive_=false;
}
