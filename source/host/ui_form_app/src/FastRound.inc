// Called only for a tracked robot. false means no ranging started: use legacy for the entire round.
bool AppWindow::runFastRound(const QVector<UwbDeviceEntry>& devices,
                             const QVector<AutoUwbScheduleItem>& schedule,
                             const UwbSerialPairControl& control, UwbAutoRunReport& report,
                             const std::function<void(int,const QString&)>& feedback)
{
  QSettings cfg(workSettings(),QSettings::IniFormat);
  const int n=cfg.value("Fusion/N",3).toInt(), f=cfg.value("Fusion/F",5).toInt();
  const int t=cfg.value("Fusion/T",100).toInt(), w=cfg.value("Fusion/W",100).toInt();
  if(!(n==1||n==3||n==5||n==7)||f<3||f>5||t<50||t>500||t%10||w<0||w>500||w%10)return false;
  const auto epoch=projectEpoch_;
  const auto nextId=[this]{fastSequence_=fastSequence_%0xffffff+1;return fastSequence_;};
  const auto address=[](const UwbDeviceEntry& d){return d.uuid6.right(4).toUShort(nullptr,16);};
  const auto send=[&](const UwbDeviceEntry& d,quint16 dest,int op,int id){
    if(epoch!=projectEpoch_ || !projectAllows(d.ip) || !lastSensors_.contains(d.ip) ||
       normalizeUuid6(ip_uuid_suffix_.value(d.ip))!=d.uuid6)return;
    QByteArray frame(19,'\0');frame.replace(0,3,"AT+");frame.replace(4,3,"UWB");frame.replace(16,3,"EAT");
    qToLittleEndian<quint16>(dest,frame.data()+8);
    qToLittleEndian<quint16>(op,frame.data()+10);
    qToLittleEndian<quint32>((quint32(id)<<8)|(op>7?4u:0u),frame.data()+12);
    sendJson({{"kind","request"},{"action","send_raw"},{"id",QString("ufst-%1-%2-%3").arg(fastSequence_).arg(op).arg(d.ip)},
              {"params",QJsonObject{{"channel","sensors"},{"ip",d.ip},{"exact_ip",true},{"payload",QString::fromLatin1(frame.toBase64())}}}});
  };
  uwbAutoSessionActive_=true;uwbAutoCancelled_=false;
  for(const auto& d:devices)fastParticipants_.insert(d.ip);
  const auto running=[&]{return !uwbAutoCancelled_ && epoch==projectEpoch_ && control.running();};
  QElapsedTimer clock;clock.start();
  QEventLoop loop;QTimer alarm;alarm.setSingleShot(true);alarm.setTimerType(Qt::PreciseTimer);
  connect(&alarm,&QTimer::timeout,&loop,&QEventLoop::quit);
  const auto waitUntil=[&](qint64 deadline){
    const auto left=deadline-clock.elapsed();if(left<=0)return;
    alarm.start(int(left));uwbWaitLoop_=&loop;loop.exec();uwbWaitLoop_=nullptr;alarm.stop();
  };
  QHash<QString,int> pending;
  const auto queryDeadline=clock.elapsed()+500;
  fastReceive_=[&](const QJsonObject& d, qint64){
    const auto ip=d["ip"].toString();
    if(clock.elapsed()>=queryDeadline || d["code"].toInt()!=1 || !pending.contains(ip) || pending.value(ip)!=d["attempt"].toInt())return;
    fastSessions_[ip]=fastCapable_[ip]=d["session_id"].toString();pending.remove(ip);
    if(pending.isEmpty())loop.quit();
  };
  for(const auto& d:devices){
    if(fastCapable_.contains(d.ip)&&fastCapable_.value(d.ip)==fastSessions_.value(d.ip))continue;
    pending[d.ip]=nextId();send(d,0,7,pending.value(d.ip));
  }
  while(running()&&!pending.isEmpty()&&clock.elapsed()<queryDeadline)waitUntil(queryDeadline);
  fastReceive_={};
  const bool fallback=running()&&!pending.isEmpty();
  const auto& dog=devices.first();
  for(const auto& item:schedule){
    if(fallback||!running())break;
    if(!control.stationAvailable(item.group))continue;
    const auto& station=devices.at(item.targetIndex);
    const int id=nextId(),params=n*1000+f*100+t/10;
    const auto reset=[&](const UwbDeviceEntry& d){
      send(d,address(d),1,0);
      const auto until=clock.elapsed()+20;
      while(clock.elapsed()<until && sock_ && sock_->state()==QAbstractSocket::ConnectedState)waitUntil(until);
    };
    feedback(item.group,tr("快速 · 等待基站就绪"));
    reset(station);reset(dog);
    bool polled=false,finished=false,dogFailed=false,stationFailed=false,dogDone=false;
    double result=0;
    qint64 resultReceivedMs=0;
    qint64 deadline=clock.elapsed()+800;
    fastReceive_=[&](const QJsonObject& d, qint64 receivedMs){
      const auto now=clock.elapsed();
      if(finished||now>=deadline||d["attempt"].toInt()!=id||!running()||!control.stationAvailable(item.group))return;
      const auto ip=d["ip"].toString();const int code=d["code"].toInt();
      if(code==2 && ip==station.ip && !polled && !stationFailed){
        polled=true;deadline=now+std::max(800,500+n*t);
        send(dog,address(station),10000+params,id);
      }else if(code==6 && ip==station.ip && polled){
        const double meters=d["distance"].toDouble();if(!std::isfinite(meters)||meters<=0)return;
        result=meters;resultReceivedMs=receivedMs;finished=true;
      }else if(code==3 && ip==dog.ip && polled && !dogFailed){
        dogDone=true;return;
      }else if((code==4 && ip==dog.ip && polled && !dogDone && !dogFailed) ||
               (code==5 && ip==station.ip && !stationFailed)){
        if(code==4)dogFailed=true;else stationFailed=true;
        if(!w||(dogFailed&&stationFailed))finished=true;
        else deadline=now+w;
      }else return;
      loop.quit();
    };
    if(running()&&control.stationAvailable(item.group))send(station,address(dog),20000+params,id);
    while(running()&&control.stationAvailable(item.group)&&!finished&&clock.elapsed()<deadline)waitUntil(deadline);
    fastReceive_={};
    reset(station);reset(dog);
    if(!running())break;
    if(result>0 && control.stationAvailable(item.group)){
      if (uwbViewDebugEnabled_)
        tracePosition("pair_result", {{"group", item.group}, {"sender_ip", dog.ip}, {"responder_ip", station.ip},
            {"attempt_id", id}, {"distance_m", result}, {"N", n}, {"F", f}, {"T_ms", t}, {"W_ms", w}});
      report.rangesByGroup.insert(item.group,result);
      report.rangeTimeByGroup.insert(item.group,resultReceivedMs);
      feedback(item.group,tr("快速 · %1 m").arg(result,0,'f',3));
    }else feedback(item.group,tr("快速 · 跳过"));
  }
  report.cancelled=!running();report.completed=!fallback&&!report.cancelled;
  fastParticipants_.clear();uwbAutoSessionActive_=false;
  return !fallback;
}
