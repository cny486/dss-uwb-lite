// Entirely offline. Include the application's real collection method and link
// the same solver objects as the project's test executable.
#include "../src/TunnelTransition.h"
#include "../src/TunnelRouteFit.h"
#include "../src/TunnelRounds.h"
#include "../src/TunnelLinkQuality.h"
#include <QApplication>
#include <QAbstractSocket>
#include <QProgressBar>
#include <QTimer>
#include <QScopedValueRollback>
#include <QPointer>
#include <QLineF>
#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <cstdio>
#include <cstdlib>
#include <functional>
using tunnel_network::NetworkPreview;
using tunnel_planar::AnchorGeometry;

void require(bool ok,QString reason) {
  if (ok) return;
  std::fprintf(stderr,"FAIL: %s\n",qPrintable(reason));
  std::exit(1);
}
QString id(int n) {return QString("DSS-UWB-B-%1").arg(n,6,10,QChar('0'));}
QString normalizeUuid6(const QString& s) {return s.right(6);}
QString obsKey(const QString& a,const QString& b,int round) {
  return a+"/"+b+"/"+QString::number(round);
}
struct FakeSocket {
  QAbstractSocket::SocketState state() const { return QAbstractSocket::ConnectedState; }
};
struct AppWindow : QWidget {
  struct NetworkMeasurement;
  bool measureTunnelNetwork(NetworkMeasurement&);
  struct UwbDeviceEntry {QString ip,uuid6;};
  struct UwbSerialPairControl {
    std::function<bool()> running;
    std::function<bool(int)> stationAvailable;
  };
  struct UwbAutoRunReport {
    bool started=false,completed=false,cancelled=false;
    QHash<int,double> rangesByGroup;
    QHash<int,QJsonObject> originalByGroup;
  };
  struct AutoUwbScheduleItem {
    int round=0, group=0, senderIndex=0, targetIndex=0;
    quint8 measureChannel=0;
  };
  struct TunnelDevice {qint64 lastExpiredMs=-1; int routeSide=-1; bool positionExpired=false;};
  struct NetworkStatus {
    QString stage,reason;
    int tasks=0, failed=0, anomalies=0, retries=0, extra=0;
  };
  FakeSocket offlineSocket;
  FakeSocket* sock_=&offlineSocket;
  QString projectEpoch_="offline",projectRoot_="fixture";
  bool projectReady_=true,calibrationSessionActive_=false,calibrationMeasureEndPending_=false;
  bool uwbAutoSessionActive_=false,uwbAutoCancelled_=false;
  QEventLoop *calibrationAckWaitLoop_=nullptr,*calibrationChannelAckWaitLoop_=nullptr,*uwbWaitLoop_=nullptr;
  QPointer<QDialog> remeasureDialog_;
  QLabel status;
  QLabel* tunnelStatus_=&status;
  QString debugNetworkBatch_,debugMeasurementId_,tunnelMeasuringKey_;
  int debugMeasurementRound_=0;
  QStringList lastSensors_,tunnelDeviceRows_;
  QHash<QString,QString> ip_uuid_suffix_;
  QMap<QString,QString> tunnelOnlineIps_;
  QHash<QString,TunnelDevice> tunnelDevices_;
  QHash<QString,NetworkStatus> networkStatus_;
  qint64 availabilityTimeMs() const {return 500;}
  QString rangingStationIssue(const QString&) const {return {};}
  QString tunnelKeyForIp(const QString& ip) const {return tunnelOnlineIps_.key(ip);}
  void refreshTunnelDevices() {}
  void refreshTunnelDeviceRows(const QStringList&,qint64) {}
  QMap<QString,QPointF> truth;
  QMap<QString,double> heights;
  QMap<QString,int> events;
  QMap<QString,int> sends;
  QMap<QString,double> recorded;
  bool replay=false, orderedOnly=false;
  std::function<double(const QString&,const QString&,bool)> simulatedRange;
  int reversed=0;
  int matched=0, missing=0, verification=0, retries=0;
  QSet<QString> verifyStations;
  int packets=0;
  bool corrupt=false,interrupt=false,failCheck=false,returnStraight=false,missingFirst=false;
  void tracePosition(const QString& name,QJsonObject detail) {
    ++events[name];
    if (name=="network_precheck" && detail["phase"]=="backfill" && detail["accepted"].toBool())
      ++events["backfill_success"];
  }
  void runAutoUwbRanging(const QVector<UwbDeviceEntry>& devices,quint16 flag,
      bool parallel,bool,bool,const QVector<AutoUwbScheduleItem>& schedule,
      const QString& caption,quint8 channel,UwbAutoRunReport* report,
      const std::function<void(int,const QString&)>& feedback,const UwbSerialPairControl* ctl) {
    require(!parallel && channel==4 && flag==4 && ctl->running(),"scheduled mode");
    require(remeasureDialog_ && remeasureDialog_->isVisible(),"progress visible during collection");
    require(remeasureDialog_->isWindow() && remeasureDialog_->windowFlags().testFlag(Qt::WindowMinimizeButtonHint),
            "progress must remain a minimizable dialog");
    require(!QApplication::activeModalWidget(),"transmission while confirmation open");
    report->started=true;
    if (interrupt) {
      auto* stop=remeasureDialog_->findChild<QPushButton*>("stopNetworkMeasurement");
      require(stop,"stop control missing");
      stop->click();
      require(!ctl->running(),"stop ignored");
      report->cancelled=true;
      return;
    }
    ++sends[tunnelMeasuringKey_];
    for (const auto& item:schedule) {
      require(item.round==1 && item.measureChannel==4 && ctl->stationAvailable(item.group),
              "offline availability failed");
      auto a=tunnelKeyForIp(devices.at(item.senderIndex).ip);
      auto b=tunnelKeyForIp(devices.at(item.targetIndex).ip);
      const bool independent=caption.contains(QStringLiteral("弯道独立复测"));
      if (simulatedRange) {
        if (independent) ++verification;
        if (caption.contains(QStringLiteral("异常补测"))) ++retries;
        const double distance=simulatedRange(a,b,independent);
        ++packets;
        if (distance>0) ++matched;
        report->rangesByGroup[item.group]=distance;
        report->originalByGroup[item.group]={{"raw_m",distance},{"channel",4}};
        feedback(item.group,distance>0 ? QStringLiteral("成功") : QStringLiteral("超时"));
        continue;
      }
      if (replay) {
        require(a.size()==6 && b.size()==6 && a!=b && debugMeasurementRound_>=1 &&
                debugMeasurementRound_<=3,"bad replay station or round");
        double distance=0;
        if (independent) {
          ++verification;
          verifyStations.insert(tunnelMeasuringKey_);
        } else if (caption.contains(QStringLiteral("异常补测"))) {
          ++retries;
        } else {
          // Treat a slant range as an undirected edge, consuming it at most once.
          // Also run a diagnostic with ordered pairs to expose orientation changes.
          distance=recorded.take(obsKey(a,b,debugMeasurementRound_));
          if (distance<=0 && !orderedOnly) {
            distance=recorded.take(obsKey(b,a,debugMeasurementRound_));
            if (distance>0) ++reversed;
          }
          if (distance>0) ++matched;
          else ++missing;
        }
        ++packets;
        report->rangesByGroup[item.group]=distance;
        report->originalByGroup[item.group]={{"raw_m",distance},{"channel",4}};
        feedback(item.group,distance>0 ? QStringLiteral("成功") : QStringLiteral("超时"));
        continue;
      }
      require(truth.contains(a) && truth.contains(b) && a!=b,"unknown endpoint");
      auto delta=truth[a]-truth[b];
      if (independent && returnStraight) delta.rx()-=1.35;
      auto distance=std::hypot(delta.x(),delta.y(),heights[a]-heights[b]);
      if (corrupt && packets==0) distance+=16;
      if (missingFirst && a==id(5)) distance=0;
      if (independent && failCheck) distance=0;
      ++packets;
      report->rangesByGroup[item.group]=distance;
        report->originalByGroup[item.group]={{"raw_m",distance},{"channel",4}};
      feedback(item.group,distance>0 ? QStringLiteral("成功") : QStringLiteral("超时"));
    }
    report->completed=true;
    if (!simulatedRange) QApplication::processEvents();
  }
};

#include "../src/TunnelRemeasure.inc"

using Measurement=AppWindow::NetworkMeasurement;
Measurement setup(AppWindow& w,int batch,bool confirmed,int count=6,double offset=0) {
  Measurement m;
  m.epoch=w.projectEpoch_;
  m.calibration=w.property("workspaceCalibrationVersion").toString();
  m.batch=QString::number(batch);
  m.rounds=3;
  m.limit=0.5;
  m.repeatLimit=0.75;
  m.freeCoordinates=true;
  m.section.mode=m.section.id="entrance";
  m.section.walls[0]={{-2,0},{0,1},{id(1),id(3)},true,false};
  m.section.walls[1]={{ 2,0},{0,1},{id(2),id(4)},true,false};
  w.events.clear();w.sends.clear();w.networkStatus_.clear();w.packets=0;
  for (int i=1;i<=4+count;++i) {
    const bool fixed=i<=4;
    const int side=(i-1)%2;
    const QString key=id(i),ip=QString("offline-%1").arg(i);
    if (!w.lastSensors_.contains(ip)) w.lastSensors_.append(ip);
    w.tunnelOnlineIps_[key]=ip;
    w.ip_uuid_suffix_[ip]=key.right(6);
    w.tunnelDevices_[key].routeSide=side;
    m.sides[key]=side;
    const QPointF p((side?2:-2)+(fixed?0:offset),3*((i-1)/2));
    w.truth[key]=p;
    w.heights[key]=1.5+i*0.15;
    const QPointF initial=fixed || confirmed ? p : QPointF();
    m.nodes[key]={initial,initial,w.heights[key],1,fixed,fixed||confirmed,{}};
  }
  return m;
}
NetworkPreview checkNetwork(AppWindow& w,Measurement& m,int count) {
  require(!w.remeasureDialog_ && w.tunnelMeasuringKey_.isEmpty() && w.debugNetworkBatch_.isEmpty()
          && w.debugMeasurementRound_==0,"progress or debug state leaked");
  require(m.skipped.isEmpty(),"unexpected skipped nodes");
  auto out=tunnel_route::solveLive(m,m.route,m.sides);
  for (int i=5;i<=4+count;++i) {
    const auto k=id(i);
    auto r=out.results.value(k);
    require(r.accepted,k+" rejected "+r.reason+" "+out.skipped.value(k));
    require(QLineF(r.position,w.truth[k]).length()<1e-5,k+" coordinates");
  }
  require(out.liveSurveys.size()==count,"missing measurements");
  std::printf("batch %s accepted %d/%d, %d pairs, %d packets, %d anomalies, %d route changes\n",
              qPrintable(m.batch),count,count,int(m.pairs.size()),w.packets,w.events["network_anomaly"],int(m.routeChanged));
  return out;
}
void checkFreshStarts() {
  AppWindow w;
  w.setProperty("workspaceCalibrationVersion",QStringLiteral("calibration-1"));
  NetworkPreview baseline;
  for (int run=0;run<6;++run) {
    auto m=setup(w,21+run,false,18);
    if (run) {
      for (int i=5;i<=22;++i) {
        auto& old=m.nodes[id(i)];
        old.confirmed=(run%2 || i%3);
        old.current={i*run+90.,-11.*i};
        old.first={-25.*i,300.+run};
        old.fixedAt=1000*run+i;
        old.survey=baseline.surveys.value(id(i));
        old.survey["used_wall"]=true;
        old.survey["line_dx"]=1.;
        old.survey["line_dy"]=0.;
        old.survey["route_side"]=i%2;
        old.survey["wall_refs"]=QJsonArray{id(22),id(21)};
      }
    }
    const auto project=m.nodes;
    int visible=0;
    m.onStations=[&](const tunnel_network::Stations& stations) {
      if (!visible) {
        require(!w.packets && stations.size()==4,"batch did not reset the map before ranging");
      } else {
        require(stations.size()==visible || stations.size()==visible+1,"map skipped a station");
        if (stations.size()>visible)
          require(w.sends.value(id(visible+1))>=m.rounds && !w.sends.contains(id(visible+2)),
                  "map did not show the fix before ranging the next station");
      }
      visible=stations.size();
      for (int i=1;i<=visible;++i) {
        const auto it=stations.constFind(id(i));
        require(it!=stations.cend() && it->fixed==(i<=4) &&
                QLineF(it->original,w.truth.value(id(i))).length()<1e-5,"stale or missing map position");
      }
    };
    require(w.measureTunnelNetwork(m),"fresh batch stopped "+w.status.text());
    require(visible==22,"map did not show all provisional stations");
    const auto out=checkNetwork(w,m,18);
    for(auto entry:out.observations){
      auto o=entry.toObject();
      if(o["used"].toBool()) require(o["original"].toObject()["raw_m"].toDouble()==o["distance_m"].toDouble(),"raw group mismatch");
    }
    require(out.autoApply(project)==(run==0),"replacements require project preview");
    if (!run) baseline=out;
    // Logged observations include both endpoints, group number, round, raw
    // distance and whether each observation survived the network fit.
    require(out.observations==baseline.observations && out.initializations==baseline.initializations &&
            out.firstReferences==baseline.firstReferences && out.review==baseline.review,
            "history changed the sampling plan or initialization");
    bool hasPeer=false;
    for (auto it=m.nodes.cbegin();it!=m.nodes.cend();++it) {
      const auto& k=it.key();
      require(it->height==project.value(k).height,"height changed");
      if (it->initial) {
        require(it->confirmed && it->current==w.truth.value(k) && it->fixedAt==1,"control changed");
        continue;
      }
      require(!it->confirmed && !it->fixedAt && it->current.isNull() && it->first.isNull() &&
              it->survey.isEmpty(),"prior survey reached the live solver");
      require(out.results.value(k).position==baseline.results.value(k).position &&
              out.liveSurveys.value(k)["route_side"]==baseline.liveSurveys.value(k)["route_side"],
              "old position or wall affected the result");
      const auto s=out.surveys.value(k);
      require(s["measurement_id"]==m.batch && out.liveSurveys.value(k)["calibration_version"]=="calibration-1",
              "wrong batch or calibration");
      for (const auto& value:s["observations"].toArray()) {
        const auto o=value.toObject();
        const auto peer=project.value(o["station"].toString());
        hasPeer|=!peer.initial;
        require(o["anchor_fixed_ms"].toInteger()==(peer.initial ? peer.fixedAt : m.fixedMs),
                "observation refers to a stale peer version");
      }
    }
    require(hasPeer,"no advancing peers in repeatability test");
  }

  // A valid saved survey cannot fill empty radio slots in a later batch.
  auto lost=setup(w,27,true,18);
  for (int i=5;i<=22;++i) lost.nodes[id(i)].survey=baseline.surveys.value(id(i));
  bool cleared=false;
  lost.onStations=[&](const tunnel_network::Stations& stations) {
    require(stations.keys()==QStringList{id(1),id(2),id(3),id(4)},"timeout exposed a previous fix");
    if (!w.packets) cleared=true;
  };
  w.simulatedRange=[](const QString&,const QString&,bool){return 0.;};
  require(w.measureTunnelNetwork(lost) && w.packets>0,"missing measurements not exercised");
  require(cleared,"missing data left the previous batch on the map");
  const auto failed=tunnel_route::solveLive(lost,lost.route,lost.sides);
  require(failed.skipped.size()==18 && failed.liveSurveys.isEmpty() && failed.firstReferences.isEmpty() &&
          failed.participants.isEmpty(),"old observations filled missing rounds");
  for (bool collinear:{false,true}) {
    auto bad=setup(w,28,true);
    if (collinear) {
      for (int i=1;i<=4;++i) bad.nodes[id(i)].current={0.,double(i)};
    } else {
      bad.nodes.remove(id(3));
      bad.nodes.remove(id(4));
    }
    require(!w.measureTunnelNetwork(bad) && w.packets==0,
            "confirmed advancing stations bypassed entrance geometry checks");
  }
}
void checkTransition(AppWindow& w,int batch,QStringList actions,bool confirmed=false) {
  auto m=setup(w,batch,confirmed,1,1.35);
  m.route.lineEnabled=true;
  bool shown=false;
  m.onStations=[&](const tunnel_network::Stations& stations) {
    if (!shown && !stations.contains(id(5))) return;
    if (!shown) require(w.sends.value(id(5))==m.rounds,"map waited for independent verification");
    require(QLineF(stations.value(id(5)).original,w.truth.value(id(5))).length()<1e-5,
            "independent verification replaced the provisional fix");
    shown=true;
  };
  const bool accept=actions.contains("transitionConfirm");
  const bool stop=actions.contains("transitionStop");
  const int retries=actions.count("transitionRetry");
  int prompts=0;
  QTimer click;
  QObject::connect(&click,&QTimer::timeout,[&]{
    auto* dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());
    if (!dialog) return;
    auto* station=dialog->findChild<QComboBox*>("transitionStation");
    require(station && station->currentData()==id(5),"invalid automatic bend suggestion");
    require(!actions.isEmpty(),"unexpected bend confirmation");
    require(w.sends[id(5)]>=6,"asked before completing automatic remeasurement");
    auto* retry=dialog->findChild<QPushButton*>("transitionRetry");
    require(retry && retry->isEnabled()==(prompts==0),"retry enabled on second prompt or disabled too early");
    auto* button=dialog->findChild<QPushButton*>(actions.takeFirst());
    require(button && button->isEnabled(),"expected action not enabled");
    ++prompts;
    button->click();
  });
  click.start(2);
  const bool measured=w.measureTunnelNetwork(m);
  click.stop();
  require(shown,"missing provisional fix during bend check");
  require(actions.isEmpty(),"confirmation was not shown");
  require(measured==!stop,"measurement did not respect stop");
  require(!w.remeasureDialog_,"progress survived bend action");
  require(m.routeChanged==accept && m.route.turns.size()==int(accept),"unexpected staged route change");
  if (accept) require(m.route.turns[0].start==id(5),"incorrect bend start");
  require(w.sends[id(5)]>=6+3*retries,"missing independent round");
  std::printf("batch %d bend prompts %d, rounds sent %d, accepted %d, stopped %d\n",
              batch,prompts,w.sends[id(5)],int(accept),int(stop));
  if (!stop) checkNetwork(w,m,1);
}
void checkExit(AppWindow& w,bool automatic=false) {
  // The preset run starts with 24 confirmed straight positions from setup.
  // All of them must be re-established from observations on the new arc.
  auto m=setup(w,automatic ? 19 : 17,!automatic,24);
  m.route.lineEnabled=true;
  tunnel_route::Turn turn;
  turn.start=turn.left=id(5);turn.right=id(6);
  turn.angle=90;turn.direction=1;turn.centre=QPointF(0,6);turn.radius=10;
  if (automatic) {
    m.sides.clear();
    for (auto& station:w.tunnelDevices_) station.routeSide=tunnel_route::Unknown;
  } else m.route.turns.append(turn);
  for (int i=0;i<=6;++i) {
    const double a=std::acos(-1.0)*i/12;
    for (int side=0;side<2;++side) {
      const double radius=side ? 8 : 12;
      w.truth[id(5+2*i+side)]={10-radius*std::cos(a),6+radius*std::sin(a)};
    }
  }
  for (int i=0;i<5;++i) {
    w.truth[id(19+2*i)]={12.0+2*i,18};
    w.truth[id(20+2*i)]={12.0+2*i,14};
  }
  int prompts=0;
  QTimer click;
  QObject::connect(&click,&QTimer::timeout,[&]{
    auto* dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());
    if (!dialog) return;
    auto* station=dialog->findChild<QComboBox*>("transitionStation");
    auto* button=dialog->findChild<QPushButton*>("transitionConfirm");
    require(station && button && button->isEnabled(),"confirmation unavailable");
    if (automatic && !prompts) {
      require(button->text().contains("入弯") && w.tunnelMeasuringKey_>=id(9) &&
              w.tunnelMeasuringKey_<=id(13),"entry outside the arc");
      std::printf("No preset: automatically suggested entry %s\n",qPrintable(station->currentData().toString()));
    } else {
      require(station->currentData().toString()>=id(17) && button->text().contains("出弯"),
              "premature exit or repeated entry");
    }
    ++prompts;
    button->click();
  });
  click.start(2);
  require(w.measureTunnelNetwork(m),"arc failed");
  click.stop();
  require(prompts==(automatic ? 2 : 1) && m.routeChanged && m.route.turns.size()==1 && m.route.turns[0].exit>=id(17),
          "exit not staged");
  std::printf("90-degree confirmed exit: %s\n",qPrintable(m.route.turns[0].exit));
  checkNetwork(w,m,24);
}
void checkLostRounds() {
  AppWindow w;
  auto m=setup(w,20,false,6);
  QMap<QString,int> tries;
  w.simulatedRange=[&](const QString& a,const QString& b,bool) {
    if (a==id(5) || a==id(6)) {
      if (b==id(1)) return 0.;
      if (b==id(2) && ++tries[a]<=2) return 0.;
    }
    const auto p=w.truth[a]-w.truth[b];
    return std::hypot(p.x(),p.y(),w.heights[a]-w.heights[b]);
  };
  require(w.measureTunnelNetwork(m),"loss recovery aborted");
  require(w.retries==2 && tries[id(5)]==4 && tries[id(6)]==4,"retry missing slots only");
  checkNetwork(w,m,6);
}
void checkPromptResume(AppWindow& w) {
  auto m=setup(w,18,false,8);
  m.route.lineEnabled=true;
  // Right returns to line first. Only that side should be re-armed.
  const double displacements[]={1.35,1.35,1.35,0.0,1.35,1.35,1.35,1.35};
  for (int i=0;i<8;++i) w.truth[id(i+5)].rx()+=displacements[i];
  QStringList triggered;
  QTimer click;
  QObject::connect(&click,&QTimer::timeout,[&]{
    auto* dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());
    if (!dialog) return;
    triggered.append(w.tunnelMeasuringKey_);
    auto* button=dialog->findChild<QPushButton*>("transitionIgnore");
    require(button && button->isEnabled(),"ignore unavailable");
    button->click();
  });
  click.start(2);
  require(w.measureTunnelNetwork(m),"resume after ignored prompt");
  click.stop();
  require(!m.routeChanged && triggered==QStringList{id(5),id(6),id(10)},"prompt sequence "+triggered.join(","));
  std::printf("prompts after ignoring and returning straight: %s\n",qPrintable(triggered.join(",")));
  checkNetwork(w,m,8);
}
void replayLoggedBatch(int batch,bool orderedOnly=false) {
  AppWindow w;
  w.replay=true;
  w.orderedOnly=orderedOnly;
  QFile file(QString("tunnel_batch_%1.json").arg(batch));
  require(file.open(QIODevice::ReadOnly),file.fileName());
  const auto data=QJsonDocument::fromJson(file.readAll()).object();
  Measurement m;
  m.epoch=w.projectEpoch_;
  m.rounds=3;m.limit=0.5;m.repeatLimit=0.75;
  m.section.mode=m.section.id="entrance";
  m.batch=QString("logged-%1").arg(batch);
  m.freeCoordinates=true;
  const auto keyOf=[](int n){return id(n).right(6);};
  int newStations=0;
  for (const bool fixed:{true,false}) {
    const auto points=data[fixed?"fixed":"seeds"].toObject();
    for (auto it=points.begin();it!=points.end();++it) {
      const int n=it.key().toInt();
      const auto k=keyOf(n);
      const auto xy=it.value().toArray();
      const bool fresh=data["new"].toArray().contains(n);
      if (fresh) ++newStations;
      const QPointF initial=fresh ? QPointF() : QPointF(xy[0].toDouble(),xy[1].toDouble());
      m.nodes[k]={initial,initial,0,100,fixed,!fresh,{}};
      const QString ip="offline-"+k;
      w.tunnelOnlineIps_[k]=ip;
      w.ip_uuid_suffix_[ip]=k;
      w.lastSensors_.append(ip);
      w.tunnelDevices_[k].routeSide=tunnel_route::Unknown;
      m.sides[k]=tunnel_route::Unknown;
    }
  }
  require(m.nodes.size()==22,"station count");
  m.route.lineEnabled=true;
  const auto project=m.nodes;
  QSet<QString> controls;
  for (const auto& row:data["pairs"].toArray()) {
    const auto values=row.toArray();
    const auto a=keyOf(values[0].toInt()), b=keyOf(values[1].toInt());
    require(m.nodes.contains(a) && m.nodes.contains(b),"missing station");
    for (int round=1;round<=3;++round) {
      const auto k=obsKey(a,b,round);
      const auto d=values[round+1].toDouble();
      if (d<=0 || !std::isfinite(d)) continue;
      if (project.value(a).initial) controls.insert(a);
      if (project.value(b).initial) controls.insert(b);
      require(!w.recorded.contains(k),"duplicate "+k);
      w.recorded[k]=d;
    }
  }
  const int available=w.recorded.size();
  require(w.measureTunnelNetwork(m),"replay stopped "+w.status.text());
  require(!m.routeChanged && !w.events["network_route_prompt"],"unrecorded verification produced a prompt");
  require(w.matched+w.recorded.size()==available && w.matched+w.missing==m.pairs.size()*m.rounds,
          "observations lost or counted twice");
  const auto preview=tunnel_route::solveLive(m,m.route,m.sides);
  int accepted=0;
  double worst=0;
  for (auto it=preview.results.cbegin();it!=preview.results.cend();++it) {
    if (!it->accepted) continue;
    ++accepted;
    worst=std::max(worst,it->after);
  }
  QStringList verify=w.verifyStations.values();
  verify.sort();
  std::printf("Logged batch %d, fresh %d, measured pairs %d, available %d, matched %d, missing %d, unused %d, independent %d (all missing), retries %d (all missing), prompts %d, backfilled %d\n",
              batch,newStations,int(m.pairs.size()),available,w.matched,w.missing,int(w.recorded.size()),
              w.verification,w.retries,w.events["network_route_prompt"],w.events["backfill_success"]);
  std::printf("Logged batch %d, accepted %d/18, review %d, skipped %d, autoApply %d, worst %.6f, independent checks %s\n",
              batch,accepted,int(preview.review.size()),int(preview.skipped.size()),int(preview.autoApply(project)),worst,
              qPrintable(verify.join(",")));
  std::printf("  reviewed %s, reversed ranges %d, ordered only %d\n",
              qPrintable(preview.review.keys().join(",")),w.reversed,int(orderedOnly));
  require(!preview.autoApply(project),"real data applied without review");
  if (batch==7) {
    // The old proximity plan sent some packets in the opposite direction.
    // Even allowing all 209 observations, no third control was measured.
    require(newStations==4 && controls==QSet<QString>{keyOf(691),keyOf(693)},"batch 7 control coverage");
    require(available==209 && w.matched==(orderedOnly ? 102 : 209) && w.reversed==(orderedOnly ? 0 : 107),
            "batch 7 observation coverage");
    require(!accepted && preview.skipped.size()==18 && preview.liveSurveys.isEmpty() &&
            preview.firstReferences.isEmpty(),"batch 7 reused old coordinates without a third control");
    require(preview.startupIssue.contains(keyOf(691)) && preview.startupIssue.contains(keyOf(693)),
            "missing entrance diagnostic");
  } else {
    require(w.reversed==0,"the radio initiator must match the original plan");
    require(accepted==18 && preview.skipped.isEmpty() && worst<=m.limit,"recorded network fit");
    require(newStations==18 && w.matched==available && w.verification>0,"batch 8 replay and verification");
    require(w.events["backfill_success"]>0,"batch 8 missing backfill");
    const QStringList review={keyOf(713),keyOf(714),keyOf(716),keyOf(717),keyOf(718)};
    for(const auto& key:review) require(preview.review.contains(key),"batch 8 bends must be reviewed");
    for(const auto& key:preview.review.keys())
      require(review.contains(key) || preview.liveSurveys[key]["wall_fallback"].toBool(),"unexpected non-bend review");
  }
}
#include "tunnel_simulation.inc"

int main(int argc,char** argv) {
  qputenv("QT_QPA_PLATFORM","offscreen");
  QApplication app(argc,argv);
  // Keep CI from blocking on an unexpected modal dialog.
  QTimer::singleShot(60000,[] {require(false,"modal timeout");});
  if (argc==3 && QString::fromLocal8Bit(argv[1])=="--scenes")
    return simulateCases(app.arguments().at(2));
  for (int batch:{7,8}) {
    replayLoggedBatch(batch);
    replayLoggedBatch(batch,true);
  }
  AppWindow w;
  for (int i=1;i<=5;++i) {
    auto m=setup(w,i,i>1);
    w.corrupt=i==1;
    require(w.measureTunnelNetwork(m),"collection "+w.status.text());
    require(!m.routeChanged && m.route.turns.isEmpty(),"straight trajectory marked as bend");
    if (w.corrupt) require(w.events["network_anomaly"]==1 && w.events["network_supplement"]>=1,
                          "single bad range not retried");
    checkNetwork(w,m,6);
  }
  auto stopped=setup(w,6,true);
  w.interrupt=true;
  require(!w.measureTunnelNetwork(stopped) && !w.remeasureDialog_ && w.packets==0,"stop handling");
  w.interrupt=false;
  auto recovered=setup(w,7,true);
  require(w.measureTunnelNetwork(recovered),"restart failed");
  checkNetwork(w,recovered,6);
  for(int rounds:{1,2,10}) {
    AppWindow freeWindow;
    auto m=setup(freeWindow,30+rounds,true,6,1.35);
    m.rounds=rounds;m.sequentialOnly=true;
    require(freeWindow.measureTunnelNetwork(m),"free collection failed");
    auto result=checkNetwork(freeWindow,m,6);
    require(!freeWindow.events["network_route_check"] && !freeWindow.verification &&
            !m.routeChanged && result.iterations.isEmpty(),"free mode entered route or joint optimization");
  }
  checkTransition(w,8,{"transitionConfirm"});
  checkTransition(w,9,{"transitionIgnore"},true);
  checkTransition(w,10,{"transitionRetry","transitionConfirm"},true);
  checkTransition(w,11,{"transitionStop"});
  w.failCheck=true;
  checkTransition(w,12,{});
  w.failCheck=false;
  w.returnStraight=true;
  checkTransition(w,13,{});
  w.returnStraight=false;
  for (int i=14;i<=15;++i) {
    auto m=setup(w,i,i==15,18);
    require(w.measureTunnelNetwork(m),"18-station ranging");
    checkNetwork(w,m,18);
  }
  w.missingFirst=true;
  auto backfill=setup(w,16,false);
  bool recoveredOnMap=false;
  backfill.onStations=[&](const tunnel_network::Stations& stations) {
    recoveredOnMap=stations.contains(id(5));
    require(recoveredOnMap==(w.events.value("backfill_success")==1),"map out of sync with backfill");
  };
  require(w.measureTunnelNetwork(backfill),"backfill collection");
  require(w.events["backfill_success"]==1 && recoveredOnMap,"failed target not recovered on the map");
  checkNetwork(w,backfill,6);
  w.missingFirst=false;
  checkExit(w);
  checkPromptResume(w);
  checkExit(w,true);
  checkLostRounds();
  checkFreshStarts();
  for (bool missing:{false,true}) {
    AppWindow turn;
    auto m=setup(turn,60,true,6);
    m.sequentialOnly=true;
    auto& c=m.forced;
    c.enabled=true;c.width=4;c.start=id(1);c.forward=id(3);
    c.turns={{id(9),id(8),90,0}};
    c.sides={{id(1),0},{id(3),0},{id(5),0},{id(6),1},{id(7),0},
             {id(8),1},{id(9),0},{id(10),tunnel_forced::FreeStation}};
    c.segments={{id(5),2},{id(6),2},{id(7),1},{id(8),1},{id(9),1}};
    turn.truth[id(5)]={7,12};turn.truth[id(6)]={7,8};
    turn.truth[id(7)]={-2,6};turn.truth[id(8)]={2,8};
    turn.truth[id(9)]={-2,12};turn.truth[id(10)]={0,5};
    if (missing) turn.tunnelOnlineIps_.remove(id(9));
    require(turn.measureTunnelNetwork(m),"forced acquisition");
    auto result=m.solve();
    require(result.iterations.isEmpty() && !turn.events["network_route_check"],"unexpected free fit");
    for (int i=5;i<=10;++i) {
      const auto key=id(i);
      const auto r=result.results.value(key);
      if (missing && i!=7 && i!=10) {
        require(!r.accepted && result.skipped.contains(key),"missing turn reused previous fix");
      } else {
        require(r.accepted && QLineF(r.position,turn.truth[key]).length()<1e-5,
                key+" forced coordinate "+result.skipped.value(key));
      }
    }
  }
  std::puts("offline collection checks passed");
  return EXIT_SUCCESS;
}
