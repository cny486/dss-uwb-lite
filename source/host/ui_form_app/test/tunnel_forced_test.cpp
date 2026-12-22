#include "TunnelForced.h"
#include <QTemporaryDir>
#include <QDebug>
#define CHECK(x) do { if(!(x)) { qCritical()<<__LINE__<<#x; return 1; } } while(false)
using namespace tunnel_forced;
int main() {
    Config c; c.enabled=true; c.width=6; c.start="01"; c.forward="02";
    Sites s; s["01"]={{0,0},true,true}; s["02"]={{10,0},true,true};
    for(auto k:{"03","04","05","06"}) s[k]={};
    c.sides={{"03",1},{"04",0},{"05",1},{"06",0}};
    c.turns={{"04","05",90}};
    QTemporaryDir dir; CHECK(dir.isValid());
    auto path=dir.filePath("project.ini"); CHECK(!load(path).enabled);
    QSettings(path,QSettings::IniFormat).setValue(storageKey,encode(c));
    CHECK(encode(load(path))==encode(c) && !load(dir.filePath("other.ini")).enabled);
    Axis a;
    CHECK(!axisFor(c,s,"06",a).isEmpty());
    CHECK(axisFor(c,s,"04",a).isEmpty() && !a.contains({4,0}));
    s["04"]={{20,0},false,true};
    CHECK(axisFor(c,s,"03",a).isEmpty() && a.contains({10,-6}) && !a.contains({16,-6}));
    CHECK(axisFor(c,s,"05",a).isEmpty() && a.fixed && a.contains({14,-6}));
    QJsonArray obs;
    for(auto p:{QPointF(0,0),QPointF(10,0),QPointF(0,-6)})
        obs.append(QJsonObject{{"station",QString::number(obs.size())},{"round",1},{"anchor_z_m",0},
            {"anchor_x_m",p.x()},{"anchor_y_m",p.y()},{"distance_m",QLineF(p,{14,-6}).length()}});
    QPointF out;
    CHECK(solve(a,"05",{},0,obs,{1},0.2,out).isEmpty());
    CHECK(!solve(a,"05",{},4,obs,{1},0.2,out).isEmpty());
    s["05"]={{14,-6},false,true};
    CHECK(axisFor(c,s,"06",a).isEmpty() && a.contains({20,-12}));
    c.turns={{"04",{},-90}};
    CHECK(axisFor(c,s,"06",a).isEmpty() && a.contains({20,12}));
    c.turns.clear();
    CHECK(axisFor(c,s,"03",a).isEmpty());
    CHECK(solve(a,"03",{13,-5},0,obs,{1},0.2,out).isEmpty() && QLineF(out,{14,-6}).length()<0.001);
    s["02"].point={0,10};
    CHECK(axisFor(c,s,"03",a).isEmpty() && a.contains({6,14}));
    c.width=1.5;c.turns={{"04","05",-90,1}};
    s["04"].point={0,4};s["05"].point={1.5,5};
    CHECK(axisFor(c,s,"05",a).isEmpty() && a.contains({1.5,5}));
    c.sides["06"]=1;CHECK(axisFor(c,s,"06",a).isEmpty() && a.contains({-2,5}) && !a.contains({-2,5.5}));
    c.sides.remove("03"); CHECK(!axisFor(c,s,"03",a).isEmpty());
    c.turns={{"missing",{},45}}; CHECK(!validate(c,s).isEmpty());
    return 0;
}
