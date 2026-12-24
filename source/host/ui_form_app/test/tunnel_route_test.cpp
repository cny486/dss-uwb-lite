#include "../src/TunnelRoute.h"
#include <QtMath>
#include <cmath>
#include <cstdio>
#include <cstdlib>
using namespace tunnel_route;
namespace {
void check(bool condition,const char* what) {
    if (condition) return;
    std::fprintf(stderr,"Failed: %s\n",what);
    std::exit(EXIT_FAILURE);
}
QString id(int n) { return QString("DSS-UWB-B-%1").arg(n,6,10,QChar('0')); }
tunnel_geometry::Section entrance() {
    tunnel_geometry::Section s;
    s.mode=s.id="entrance";
    s.walls[0]={{-2,0},{0,1},{id(1),id(4)},true,false};
    s.walls[1]={{2,0},{0,1},{id(2),id(3)},true,false};
    return s;
}
void testWidthSteps(){
    Config cfg;
    cfg.widthEnabled=true;
    cfg.width=4;cfg.tolerance=0.2;
    cfg.widths={{id(11),3.6,0.1},{id(13),4.5,0.3}};
    Samples points;
    points[id(1)]={{-2,0},Left,true};
    points[id(2)]={{2,0},Right,true};
    points[id(3)]={{2,6},Right,true};
    points[id(4)]={{-2,6},Left,true};
    for(int n=10;n<=13;++n)points[id(n)]={{-2,double(n-9)},Left};
    const auto result=analyze(cfg,entrance(),points);
    for(int n=10;n<=13;++n){
        const auto band=result.value(id(n)).band;
        const double expected=n==10?4:n==13?4.5:3.6;
        const double tol=n==10?0.2:n==13?0.3:0.1;
        check(band.weight>0 && std::abs(band.lower-expected+tol)<1e-8 &&
              std::abs(band.upper-expected-tol)<1e-8,"width-only inclusive boundary");
    }
    cfg.widthEnabled=false;
    check(analyze(cfg,entrance(),points)[id(11)].band.weight==0,"disabled step");
}
void testDetection() {
    Config cfg;
    Samples stations;
    stations[id(10)]={{-1.5,1}};
    stations[id(11)]={{-1.3,2}};
    stations[id(12)]={{2.8,3}};
    stations[id(13)]={{-1.2,4}};
    stations[id(14)]={{-3.1,5}};
    stations[id(15)]={{0.1,6}};
    stations[id(16)]={{2.3,7},Left};
    auto r=analyze(cfg,entrance(),stations);
    check(r[id(10)].side==Left && r[id(11)].side==Left,"no UUID parity assumption");
    check(!r[id(11)].trend && !r[id(12)].trend,"different sides cannot trigger a trend");
    check(r[id(13)].trend && r[id(13)].suggestedStart==id(11),
          "continuous signed deviations and strict snap limit");
    check(r[id(12)].section.mode=="entrance" && r[id(12)].section.walls[0].centre.x()==-2,
          "no automatic section change or moving reference line");
    check(r[id(14)].suspect && !r[id(14)].trend,"opposite single deviation");
    check(r[id(15)].side==Unknown && !r[id(15)].hasDeviation,"ambiguous side");
    check(r[id(16)].side==Left && !r[id(16)].warning.isEmpty(),"manual side wins with warning");
    cfg.detect=false;
    r=analyze(cfg,entrance(),stations);
    check(!r[id(13)].trend && !r[id(14)].suspect,"detection disabled");
    cfg.detect=true;
    stations[id(11)].point.setX(-2);
    check(!analyze(cfg,entrance(),stations)[id(13)].trend,"remeasure clears old trend");
}

void testThresholdsAndManualBoundary() {
    Config cfg;
    Samples samples;
    samples[id(100)]={{-2.5,1}};
    samples[id(101)]={{-3,2}};
    samples[id(102)]={{-3.001,3}};
    samples[id(103)]={{-3.5,4},Unassigned};
    samples[id(104)]={{-2.7,5}};
    const auto r=analyze(cfg,entrance(),samples);
    check(!r[id(101)].trend && !r[id(101)].suspect && r[id(102)].suspect &&
          r[id(102)].suggestedStart==id(101),"snap inclusive and alert strictly exceeded");
    check(r[id(103)].side==Unknown && !r[id(103)].hasDeviation && !r[id(104)].trend,
          "held station excluded from offset and trend");

    Turn first,second;
    first.start=id(101);
    second.start=id(104);
    cfg.turns={first,second};
    auto manual=entrance();
    manual.mode="manual";
    manual.id="new-straight";
    manual.from=id(102);
    const auto sections=analyze(cfg,manual,samples);
    check(sections[id(101)].section.mode=="bend" && sections[id(102)].section.id=="new-straight" &&
          sections[id(103)].turn==-1 && sections[id(104)].turn==1,
          "manual boundary preserves earlier and later turns");
}
void testEntrance() {
    tunnel_geometry::Section base;
    base.mode=base.id="entrance";
    Samples points;
    points[id(691)]={{0,3},Unknown,true};
    points[id(693)]={{2,3},Unknown,true};
    points[id(699)]={{0,0},Unknown,true};
    points[id(700)]={{1,0},Unknown,true};
    points[id(696)]={{1.97,4.7}};
    points[id(702)]={{0.06,4.79}};
    points[id(703)]={{1.81,6.64}};
    const auto result=analyze({},base,points);
    check(result.size()==3 && !result[id(696)].hasDeviation,"insufficient entrance evidence");
    check(result[id(702)].side==Left && result[id(703)].side==Right,"recover two entrance tracks");
    for (const auto& wall:result[id(702)].section.walls) {
        check(wall.valid && !wall.anchors.contains(id(702)) && !wall.anchors.contains(id(700)),
              "reject centre outlier and self reference");
    }
    points[id(696)].valid=false;
    check(!analyze({},base,points)[id(702)].hasDeviation,"invalid station cannot define a wall");
}

Samples arc() {
    // Right turn around (10,0). Alternate which side is installed first.
    Samples samples;
    for (int i=0;i<=6;++i) {
        const auto a=qDegreesToRadians(15.0*i);
        for (int k=0;k<2;++k) {
            const auto radius=((i+k)%2==0)?12.0:8.0;
            samples[id(100+2*i+k)]={{10-radius*std::cos(a),radius*std::sin(a)}};
        }
    }
    for (int i=0;i<5;++i) {
        samples[id(114+2*i)]={{12.0+2*i,8.0}};
        samples[id(115+2*i)]={{12.0+2*i,12.0}};
    }
    return samples;
}
Turn turnSpec() {
    Turn t;
    t.start=t.left=id(100);
    t.right=id(101);
    t.direction=1;
    t.angle=90;
    t.radius=10;
    t.centre=QPointF(0,0);
    return t;
}
void testBends() {
    Config cfg;
    cfg.turns.append(turnSpec());
    auto samples=arc();
    auto result=analyze(cfg,entrance(),samples);
    tunnel_geometry::Section empty;
    empty.mode="entrance";
    const auto noEntrance=analyze(cfg,empty,samples);
    check(noEntrance[id(111)].section.heading>60 && noEntrance[id(123)].exitReady,
          "known left and right starts recover width without entrance walls");
    auto reflected=arc();
    for (auto& p:reflected) p.point.setX(-p.point.x());
    Config left=cfg;
    left.turns[0].direction=-1;
    std::swap(left.turns[0].left,left.turns[0].right);
    const auto mirror=analyze(left,entrance(),reflected);
    check(mirror[id(111)].section.heading < -60 && mirror[id(123)].exitReady &&
          mirror[id(113)].side==Left,"mirrored left bend and stable exit");
    for (int i=100;i<114;++i) {
        const auto d=result[id(i)];
        check(d.section.mode=="bend" && !d.section.walls[Left].valid && !d.hasDeviation,
              "no stale projection inside bend");
        check(!d.exitReady,"no straight exit on circular arc");
        check(d.side==(((i-100)/2+i)%2==0?Left:Right),"follow both walls through turn");
    }
    check(result[id(111)].section.heading>60 && result[id(111)].section.heading<75,
          "heading follows same-side chords");
    check(result[id(123)].exitReady && std::abs(result[id(123)].section.heading-90)<1e-6 &&
          result[id(123)].suggestedStart>=id(112),"exit requires persistent stable fits");
    auto gap=samples;
    for (int i=115;i<=123;i+=2) gap[id(i)].valid=false;
    check(!analyze(cfg,entrance(),gap)[id(122)].exitReady,"missing side blocks exit");
    cfg.turns[0].exit=id(114);
    result=analyze(cfg,entrance(),samples);
    check(result[id(114)].section.mode=="manual" && !result[id(114)].section.walls[0].valid,
          "first straight station starts from scratch");
    for (int i=114;i<118;++i) {
        const auto d=result[id(i)];
        check(d.side==(i%2?Left:Right) && !d.hasDeviation,
              "classify post-exit samples without projecting them onto a stale wall");
    }
    const auto post=result[id(118)];
    check(post.section.walls[0].valid && post.section.walls[1].valid && post.side==Right,
          "refit both sides with exit-only stations");
    for (const auto& wall:post.section.walls) {
        for (const auto& key:wall.anchors) check(key>=id(114) && key<id(118),"post-turn references");
    }
    Turn second;
    second.start=id(120);
    second.left=id(121);
    second.right=id(122);
    second.direction=-1;
    cfg.turns.prepend(second);
    result=analyze(cfg,entrance(),samples);
    check(result[id(120)].section.mode=="bend" && !result[id(120)].hasDeviation && result[id(121)].section.mode=="bend" &&
          result[id(121)].turn==0 && result[id(121)].side==Left,"side-specific starts for second turn");
    cfg.turns[0].enabled=false;
    check(analyze(cfg,entrance(),samples)[id(122)].section.mode=="manual","disabled second turn");
    cfg.turns[1].centre=QPointF(30,0);
    cfg.turns[1].direction=-1;
    result=analyze(cfg,entrance(),samples);
    check(!result[id(100)].warning.isEmpty() && !result[id(109)].warning.isEmpty(),"heading and centre review");
    cfg.detect=false;
    check(analyze(cfg,entrance(),samples)[id(102)].section.mode=="bend","explicit bend with detection off");
    auto manual=entrance();
    manual.mode="bend";
    check(analyze({},manual,samples)[id(101)].section.mode=="bend","manual bend retained");
    Samples straight;
    for (int i=0;i<10;++i) straight[id(100+i)]={{i%2 ? 2. : -2.,double(i/2)},i%2};
    check(!analyze({},manual,straight)[id(109)].exitReady,"no exit prompt without a configured bend");
}

void testContinuousBends() {
    Config cfg;
    Turn first,second;
    first.start=id(100);
    second.start=id(110);
    cfg.turns={first,second};
    const auto result=analyze(cfg,entrance(),arc());
    for (int i=110;i<=113;++i) {
        const auto& d=result[id(i)];
        check(d.turn==1 && d.side==(((i-100)/2+i)%2==0?Left:Right) &&
              !d.hasDeviation && !d.exitReady, "second bend retains a local transverse reference only");
    }
    check(result[id(123)].exitReady,"recover after consecutive starts");
}

void testGentleCurve() {
    // Both walls satisfy the old 6 degree single-wall check throughout the arc.
    auto base=entrance();
    base.walls[0].centre={-3.5,0};
    base.walls[1].centre={3.5,0};
    Config cfg;
    Turn t;
    t.start=id(107);
    cfg.turns={t};
    Samples samples;
    const double angle=qDegreesToRadians(35.0);
    const double end=18+100*angle;
    for (int i=3;i<=18;++i) {
        const double s=i*6., a=std::min(angle,(s-18)/100), tail=std::max(0.,s-end);
        for (int side:{Left,Right}) {
            const double r=side==Left ? 96.5 : 103.5;
            samples[id(101+2*i+side)]={{-100+r*std::cos(a)-tail*std::sin(a),
                                        18+r*std::sin(a)+tail*std::cos(a)}};
        }
    }
    auto result=analyze(cfg,base,samples);
    bool detected=false;
    for (int i=107;i<=138;++i) {
        const auto d=result[id(i)];
        check(d.side==(i-101)%2,"gentle curve side");
        if (!d.exitReady) continue;
        detected=true;
        check(i>=129 && d.suggestedStart>=id(127),"no mid-arc exit or premature boundary");
    }
    check(detected,"straight exit after a gentle curve");
}
} // namespace
int main() {
    testWidthSteps();
    testDetection();
    testThresholdsAndManualBoundary();
    testEntrance();
    testBends();
    testContinuousBends();
    testGentleCurve();
    std::puts("Tunnel route tests passed: raw offsets, uncertain entrance, 90-degree bend, stable exit, multiple segments.");
    return EXIT_SUCCESS;
}
