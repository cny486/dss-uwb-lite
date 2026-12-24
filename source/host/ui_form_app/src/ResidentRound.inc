// Exactly one in-flight request. Only validated replies reach the shared archive/view path.
bool AppWindow::measureResidentPair(const UwbDeviceEntry& master, const UwbDeviceEntry& station,
                                    int channel, bool calibration, double& meters, qint64& received,
                                    QString& reason, const std::function<bool()>& active)
{
  if (residentReceive_) { reason=tr("已有 V2 测距任务"); return false; }
  if (!channel) channel=4;
  QSettings cfg(workSettings(),QSettings::IniFormat);
  // Pair calibration issues one V2 request per round. The legacy distance
  // scheduler already issues five separate requests per point and channel.
  const int n=calibration ? (fusionSampling_ ? 5 : 1) : cfg.value("Fusion/N",3).toInt();
  const int f=cfg.value("Fusion/F",5).toInt(), t=cfg.value("Fusion/T",100).toInt();
  const auto epoch=projectEpoch_, token=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto sessions=fastSessions_;
  const auto endpoint=[&](const UwbDeviceEntry& d){
    return QJsonObject{{"ip",d.ip},{"session",sessions.value(d.ip)},{"identity",tunnelKeyForIp(d.ip)},{"uuid6",d.uuid6}};
  };
  const auto valid=[&](const UwbDeviceEntry& d){
    return !sessions.value(d.ip).isEmpty() && sessions.value(d.ip)==fastSessions_.value(d.ip) &&
        projectAllows(d.ip) && lastSensors_.contains(d.ip) && normalizeUuid6(ip_uuid_suffix_.value(d.ip))==d.uuid6;
  };
  const auto running=[&]{
    return sock_ && sock_->state()==QAbstractSocket::ConnectedState && projectReady_ && !epoch.isEmpty() &&
        projectEpoch_==epoch && calibration==(fusionSampling_||calibrationSessionActive_) &&
        valid(master) && valid(station) && (!active || active());
  };
  if(!running()){reason=tr("工程、连接、设备或标定状态无效");return false;}
  QElapsedTimer clock;clock.start();
  QEventLoop loop;QTimer alarm;alarm.setSingleShot(true);alarm.setTimerType(Qt::PreciseTimer);
  connect(&alarm,&QTimer::timeout,&loop,&QEventLoop::quit);
  int code=0;
  const int timeout=1600+qBound(50,t,500);
  residentReceive_=[&](const QJsonObject& d,qint64 when){
    if(code||clock.elapsed()>=timeout||d["token"].toString()!=token||d["epoch"].toString()!=epoch)return false;
    const int status=d["status"].toInt();
    if(status==4){
      const double raw=d["raw_distance"].toDouble(), value=d["distance"].toDouble();
      if(!running() || !std::isfinite(value)||value<=0||!std::isfinite(raw)||raw<=0||
         d["channel"].toInt()!=channel || !d["calibration_mode"].isBool() || d["calibration_mode"].toBool()!=calibration ||
         (calibration && (raw!=value || d["calibrated"].toBool(true))) ||
         d["ip"].toString()!=master.ip||d["target_ip"].toString()!=station.ip||
         d["session_id"].toString()!=sessions.value(master.ip)||d["target_session"].toString()!=sessions.value(station.ip))return false;
      meters=calibration?raw:value;received=when;
      residentObservation_={{"token",token},{"channel",channel},{"raw_m",raw},{"offset_m",value-raw},
          {"sender",tunnelKeyForIp(master.ip)},{"receiver",tunnelKeyForIp(station.ip)},
          {"time_ms",d["backend_event_ms"]},{"calibration_version",property("workspaceCalibrationVersion").toString()},
          {"project",projectId_},{"epoch",epoch},{"corrected_m",value}};
      for(const auto item:appliedCalibration_){
        const auto p=item.toObject();
        if(p["channel"].toInt()==channel){
          residentObservation_["range_model"]=p["range_model"].toString();
          residentObservation_["outside"]=false;
          double low=1e9,high=0;
          for(const auto knot:appliedCalibration_){
            const auto k=knot.toObject();
            if(k["channel"].toInt()!=channel) continue;
            auto x=k["query_meters"].toDouble(k["actual_meters"].toDouble());
            low=std::min(low,x); high=std::max(high,x);
          }
          residentObservation_["outside"]=raw<low || raw>high;
          break;
        }
      }
    }else if(status<6||status>10)return false;
    code=status;loop.quit();return code==4;
  };
  uwbWaitLoop_=&loop;
  sendJson({{"kind","request"},{"action","uwb_v2"},{"id",token},{"params",QJsonObject{
      {"source",endpoint(master)},{"target",endpoint(station)},{"channel",channel},{"calibration",calibration},
      {"n",n},{"f",f},{"t",t%10?-1:t/10}}}});
  while(!code && running() && clock.elapsed()<timeout){
    alarm.start(qMin(50,timeout-int(clock.elapsed())));loop.exec();alarm.stop();
  }
  uwbWaitLoop_=nullptr;residentReceive_={};
  if(!code && projectEpoch_==epoch && sock_ && sock_->state()==QAbstractSocket::ConnectedState)
    sendJson({{"kind","request"},{"action","uwb_v2"},{"id","cancel-"+token},{"params",QJsonObject{{"cancel",token}}}});
  const bool ok=code==4 && running();
  if(!ok)reason=code==6?tr("测距超时"):code==7?tr("设备忙"):code==8?tr("角色未就绪"):
      code==9?tr("射频故障"):code==10?tr("请求被拒绝"):tr("等待超时、任务取消或连接中断");
  if(uwbViewDebugEnabled_)tracePosition("v2_result",{{"target",tunnelKeyForIp(station.ip)},{"token",token},
      {"elapsed_ms",double(clock.elapsed())},{"status",code},{"result",reason},{"distance_m",ok?meters:0}});
  return ok;
}
