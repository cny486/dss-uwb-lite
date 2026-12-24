#include "TunnelSurvey.h"
#include "RangeJoint.h"
#include "TunnelRounds.h"
#include "../../common/DistanceProfile.h"
#include "TunnelRouteFit.h"
#include <QFile>
#include <QJsonDocument>
#include <QLineF>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

using namespace tunnel_network;

namespace {
void check(bool pass, const char* message)
{
    if (!pass) {
        std::fprintf(stderr, "FAIL %s\n",message);
        std::exit(EXIT_FAILURE);
    }
}

void add(Measurement& m, QString a, QString b, QVector<double> samples)
{
    const int group=m.pairs.size();
    m.pairs.append({a,b});
    m.links[a].insert(b,group);
    m.links[b].insert(a,group);
    m.distances.append(samples);
}

// Baseline for comparing the prior proximity plan with a fresh start.
// The collection test runs the actual current acquisition code.
Measurement legacyPlan(const Measurement& recorded)
{
    auto m=recorded;
    m.links.clear();
    m.distances.clear();
    m.pairs.clear();
    Stations stations,controls;
    for (auto it=m.nodes.cbegin();it!=m.nodes.cend();++it) {
        if (!it->confirmed) continue;
        stations[it.key()]={it->current,{},it->height,it->initial};
        if (it->initial) controls[it.key()]=stations[it.key()];
    }
    const auto ordered=m.nodes.keys();
    auto plan=firstFixPairs(ordered,stations);
    plan+=nearbyPairs(stations);
    QMap<QString,QStringList> tasks;
    for (const auto& p:plan) tasks[p.first].append(p.second);
    const auto collect=[&](const QString& key,const QString& ref) {
        const int group=recorded.links.value(key).value(ref,-1);
        add(m,key,ref,group<0?QVector<double>(m.rounds,0):recorded.distances[group]);
    };
    for (const auto& key:tasks.keys()) {
        for (const auto& ref:tasks.value(key)) collect(key,ref);
        for (int round=0;round<m.rounds;++round) {
            const auto check=m.checkRound(key,round,controls);
            for (auto it=check.rejected.cbegin();it!=check.rejected.cend();++it)
                m.exclusions[{it.key(),round}]=it.value();
        }
        if (m.nodes[key].confirmed) continue;
        const auto ready=[&] {
            NetworkPreview trial;
            stations.remove(key);
            return m.initializeStation(key,stations,trial);
        };
        const bool bridge=m.needsBridge(key,stations);
        if (ready() && !bridge) continue;
        int added=0;
        for (int j=ordered.indexOf(key)-1;j>=0 && added<2;--j) {
            const auto ref=ordered[j];
            if (!stations.contains(ref) || m.links.value(key).contains(ref)) continue;
            ++added;
            collect(key,ref);
            if (ready() && !bridge) break;
        }
    }
    return m;
}

void replay(int n)
{
    QFile file(QString("tunnel_batch_%1.json").arg(n));
    check(file.open(QIODevice::ReadOnly),"open field fixture");
    const auto data=QJsonDocument::fromJson(file.readAll()).object();
    Measurement m;
    m.rounds=3;
    m.limit=0.5;
    m.repeatLimit=0.75;
    m.section.mode=m.section.id="entrance";
    m.batch=QString::number(n);
    m.fixedMs=200;
    Stations seeds;
    for (bool fixed:{true,false}) {
        const auto points=data[fixed?"fixed":"seeds"].toObject();
        for (auto it=points.begin();it!=points.end();++it) {
            const auto xy=it.value().toArray();
            const QPointF point(xy[0].toDouble(),xy[1].toDouble());
            const bool fresh=data["new"].toArray().contains(it.key().toInt());
            seeds[it.key()]={point,{},0,fixed};
            const QPointF current=fresh?QPointF():point;
            m.nodes[it.key()]={current,current,0,100,fixed,!fresh,{}};
        }
    }
    QVector<Range> logged;
    for (const auto& row:data["pairs"].toArray()) {
        const auto values=row.toArray();
        const auto a=QString::number(values[0].toInt()), b=QString::number(values[1].toInt());
        QVector<double> distances;
        for (int r=0;r<3;++r) {
            const double d=values[r+2].toDouble();
            distances.append(d);
            if (values.size()==6 && (values[5].toInt() & (1<<r))) logged.append({a,b,d});
        }
        add(m,a,b,distances);
    }
    if (n==8) {
        QJsonArray trace;
        const auto exact=optimize(seeds,logged,m.limit,&trace);
        check(logged.size()==195 && trace.size()>=50 && !trace[49].toObject()["converged"].toBool(),
              "original cut-off reached before convergence");
        const auto last=trace.last().toObject();
        std::printf("Old seeds, %d observations: step at 50 %.7f m, converged at %d, RMSE %.9f m\n",
                    int(logged.size()),trace[49].toObject()["max_step_m"].toDouble(),int(trace.size()),
                    last["rmse_m"].toDouble());
        check(exact.size()==18 && last["converged"].toBool() &&
              last["max_step_m"].toDouble(1.0)<1e-6 &&
              std::abs(last["rmse_m"].toDouble()-0.069343348)<1e-5,"long network convergence");
        for (const auto& station:exact)
            check(station.accepted && station.after<0.10,"all recorded stations converge");
    }
    const auto preview=m.solve();
    const auto again=m.solve();
    const auto scheduled=legacyPlan(m);
    tunnel_route::Config routes;
    const auto freeRun=tunnel_route::solveLive(scheduled,{},{});
    for(const auto& v:freeRun.liveSurveys)
        check(!v.contains("deviation_m") && !v["used_wall"].toBool(),"free run must not inspect walls");
    routes.lineEnabled=true;
    const auto run=n==7 ? scheduled.solve() : tunnel_route::solveLive(scheduled,routes,{});
    tunnel_route::Turn t;
    t.start="713";
    routes.turns.append(t);
    const auto atTurn=tunnel_route::solveLive(m,routes,{});
    int alerts=0, fallbacks=0;
    for (const auto& v:run.liveSurveys) {
        if (std::abs(v["deviation_m"].toDouble())>1.0) ++alerts;
        if (v["wall_fallback"].toBool()) ++fallbacks;
    }
    std::printf("Batch %d route fit: %d offsets above 1 m, %d wall fallbacks\n",n,alerts,fallbacks);
    if (n==8) {
        check(alerts==3 && run.liveSurveys["712"]["route_side"].toInt(-1)==-1,
              "unassigned station stays clear of both tracks");
        for (const auto& key:QStringList{"710","711","713","717","718"})
            check(!run.liveSurveys[key]["used_wall"].toBool() &&
                  std::abs(run.liveSurveys[key]["deviation_m"].toDouble())>0.5,
                  "over-limit station retains its free offset");
    } else {
        check(alerts==0 && run.review.size()==18,"unresolved mirror must not create a route alert");
    }
    if (n==7) {
        check(atTurn.liveSurveys.isEmpty() && atTurn.skipped.size()==18 && !atTurn.startupIssue.isEmpty(),
              "a turn and old coordinates cannot replace the third control");
    } else check(atTurn.liveSurveys.size()==18,"configured turn retains the whole recorded network");
    for (auto it=atTurn.liveSurveys.cbegin();it!=atTurn.liveSurveys.cend();++it) {
        if (it.key()>="713")
            check(!it->value("used_wall").toBool(),"no entrance projections past a configured turn");
    }
    int count=0;
    double worstScheduled=0;
    for (const auto& r:run.results) if (r.accepted) {
        ++count;
        worstScheduled=std::max(worstScheduled,r.after);
    }
    std::printf("Legacy plan fixture %d: pairs %d, accepted %d, worst %.5f, review %d\n",n,
                int(scheduled.pairs.size()),count,worstScheduled,int(run.review.size()));
    check(count==18 && run.skipped.isEmpty() && worstScheduled<=m.limit && !run.autoApply(),
          "rescheduled field data: all 18 fit and preview remains open for review");
    if (n==8) {
        for (const QString key:QStringList{"713","714","716","717","718"})
            check(run.review.contains(key),"large shift or offset flagged at bend");
    }
    // Same recorded links every time. Previously accepted coordinates and
    // even arbitrary project displacements must have no effect on the fit.
    auto next=m;
    const auto fresh=tunnel_route::solveLive(m,{},{});
    for (int i=0;i<10;++i) {
        for (auto it=next.nodes.begin();it!=next.nodes.end();++it) {
            if (it->initial) continue;
            it->confirmed=true;
            it->fixedAt=next.fixedMs;
            it->current=preview.results.value(it.key()).position+QPointF(i*10,-2*i);
            it->survey=preview.surveys.value(it.key());
        }
        next.fixedMs++;
        const auto latest=tunnel_route::solveLive(next,{},{});
        check(latest.liveSurveys.size()==(n==7 ? 0 : 18) && !latest.autoApply(next.nodes) &&
              latest.skipped==fresh.skipped && latest.review==fresh.review &&
              latest.observations==fresh.observations && latest.initializations==fresh.initializations,
              "fresh replay must be independent of the project snapshot");
        for (auto it=fresh.results.cbegin();it!=fresh.results.cend();++it)
            check(it->position==latest.results.value(it.key()).position,"fresh coordinates drifted");
    }
    std::printf("Batch %d: 10 independent fits, %d/18 per run\n",n,int(fresh.liveSurveys.size()));
    double maxShift=0;
    for (const auto& key:m.nodes.keys())
        if (!m.nodes[key].confirmed) maxShift=std::max(maxShift,preview.liveSurveys.value(key)["shift_m"].toDouble());
    std::printf("Baseline solver %d: review %d, max seed shift %.3f m, auto apply %d\n",
        n,int(preview.review.size()),maxShift,int(preview.autoApply()));
    if (n==7) check(preview.results.value("696").ambiguous && !preview.autoApply(),
                    "two active fixed controls need a direction check");
    if (maxShift>m.repeatLimit) check(!preview.autoApply(),"large first fix change requires confirmation");
    int used=0, accepted=0;
    double worst=0;
    for (const auto& entry:preview.observations) used+=entry.toObject()["used"].toBool();
    for (auto it=m.nodes.cbegin();it!=m.nodes.cend();++it) {
        if (it->initial) continue;
        const auto r=preview.results.value(it.key());
        const auto repeat=again.results.value(it.key());
        check(r.accepted && repeat.accepted && std::isfinite(r.after) && r.after<=m.limit &&
              QLineF(r.position,repeat.position).length()<1e-8 &&
              std::abs(r.after-repeat.after)<1e-8,"repeatable accepted field fix");
        if (r.accepted) ++accepted;
        worst=std::max(worst,r.after);
    }
    check(accepted==18 && preview.liveSurveys.size()==18 && preview.skipped.isEmpty(),
          "all 18 advancing stations can be applied");
    std::printf("Baseline solver %d: used %d, accepted %d, worst station RMSE %.5f m\n",n,used,accepted,worst);
}

Measurement survey(QPointF target, bool confirmed=false)
{
    Measurement m;
    m.rounds=3;
    m.limit=0.5;
    m.repeatLimit=0.75;
    m.fixedMs=200;
    m.section.mode=m.section.id="bend";
    const QMap<QString,QPointF> controls{{"A",{0,0}},{"B",{4,0}},{"C",{0,3}},{"D",{4,3}}};
    for (auto it=controls.cbegin();it!=controls.cend();++it) {
        m.nodes[it.key()]={*it,*it,0,100,true,true,{}};
        const double d=QLineF(target,*it).length();
        add(m,"P",it.key(),{d,d,d});
    }
    const auto old=confirmed ? QPointF(1,1) : QPointF();
    m.nodes["P"]={old,old,0,100,false,confirmed,{}};
    return m;
}

void testRouteFit()
{
    using namespace tunnel_route;
    auto m=survey({3.81,4.5});
    m.section.mode=m.section.id="entrance";
    m.section.walls[0]={{0,0},{0,1},{"A","C"},true};
    m.section.walls[1]={{4,0},{0,1},{"B","D"},true};
    Config line;
    line.lineEnabled=true;
    const auto free=solveLive(m,{},{});
    check(!free.liveSurveys["P"]["used_wall"].toBool() &&
          std::abs(free.results["P"].position.x()-3.81)<1e-5,"default free despite walls");
    const auto rejected=solveLive(m,line,{});
    check(rejected.liveSurveys["P"]["wall_fallback"].toBool(),"reject degraded residual");
    m=survey({3.97,4.5});
    m.section.mode=m.section.id="entrance";
    m.section.walls[0]={{0,0},{0,1},{"A","C"},true};
    m.section.walls[1]={{4,0},{0,1},{"B","D"},true};
    const auto straight=solveLive(m,line,{});
    const auto live=straight.liveSurveys.value("P");
    check(live["used_wall"].toBool() && std::abs(live["free_x_m"].toDouble()-3.97)<1e-5 &&
          std::abs(straight.results["P"].position.x()-4)<1e-6 &&
          straight.firstReferences["P"].contains("D"),"free point recorded before valid snap");
    Config narrow=line;
    narrow.snap=0.01;
    auto kept=solveLive(m,narrow,{});
    check(!kept.liveSurveys["P"]["used_wall"].toBool() &&
          std::abs(kept.results["P"].position.x()-3.97)<1e-5,"snap tolerance independent of RMSE");
    const auto held=solveLive(m,line,{{"P",Unassigned}});
    check(held.results["P"].accepted && !held.liveSurveys["P"]["used_wall"].toBool() &&
          !held.liveSurveys["P"].contains("deviation_m"),"held station retains a free survey");
    const auto conflict=solveLive(m,line,{{"P",Left}});
    check(!conflict.autoApply() && conflict.review.contains("P") &&
          !conflict.liveSurveys["P"]["used_wall"].toBool(),"manual side does not bypass distance gate");
    m.nodes["P"]={{4,4},{4,4},0,100,false,true,straight.surveys["P"]};
    m.nodes["P"].survey["line_dy"]=0;
    Config cfg=line;
    Turn t;
    t.start="P";
    cfg.turns.append(t);
    const auto turn=solveLive(m,cfg,{});
    check(turn.results["P"].accepted && turn.liveSurveys["P"]["mode"]=="bend" &&
          !turn.liveSurveys["P"]["used_wall"].toBool() &&
          turn.surveys["P"]["mode"]=="bend" && !turn.surveys["P"].contains("line_dy") &&
          m.nodes["P"].survey.contains("line_dy") && !turn.autoApply(m.nodes) &&
          std::abs(turn.results["P"].position.x()-3.97)<1e-5,
          "stale old tangent dropped while original project is untouched");
    auto clean=m;
    clean.section={};
    clean.section.mode=clean.section.id="entrance";
    const auto rebuilt=solveLive(clean,cfg,{});
    m.section.mode="manual";
    m.section.from="P";
    m.section.heading=-90;
    m.section.forward={-1,0};
    m.section.across={0,1};
    m.section.walls[0]={{50,100},{-1,0},{"P","A"},true};
    const auto stale=solveLive(m,cfg,{});
    check(stale.liveSurveys==rebuilt.liveSurveys && stale.review==rebuilt.review &&
          stale.results.value("P").position==turn.results.value("P").position &&
          std::abs(stale.liveSurveys.value("P")["heading_deg"].toDouble())<1e-10,
          "an old manual section cannot override a configured turn");
    m.skipped["A"]="expired";
    m.skipped["D"]="offline";
    check(!solveLive(m,cfg,{{"P",Right}}).results["P"].accepted,"a turn cannot rescue missing links");
}

void testMeasurements()
{
    const QPointF target(1,2);
    auto m=survey(target);
    m.distances[3]={100,100,100};
    const auto clean=m.solve();
    const auto p=clean.results.value("P");
    check(p.accepted && QLineF(p.position,target).length()<1e-6 &&
          !clean.firstReferences.value("P").contains("D"),"isolate one contradictory reference");

    m.distances[0][1]=std::numeric_limits<double>::quiet_NaN();
    m.distances[1][1]=std::numeric_limits<double>::infinity();
    m.distances[2][1]=-1;
    const auto partial=m.solve();
    check(partial.results.value("P").accepted &&
          partial.surveys.value("P")["accepted_round_ids"].toArray()==QJsonArray{1,3},
          "ignore invalid samples without replacing a missing round");
    for (auto& distances:m.distances) distances[2]=0;
    const auto rejected=m.solve();
    check(!rejected.results.value("P").accepted && rejected.skipped.contains("P") &&
          !rejected.participants.contains("P") && rejected.liveSurveys.isEmpty(),
          "one good round cannot reuse a previous result");

    auto confirmed=survey(target,true);
    confirmed.distances[0][1]=100;
    confirmed.exclusions[{1,2}]="invalid_height";
    const auto filtered=confirmed.solve();
    check(filtered.results.value("P").accepted && filtered.results.value("P").after<1e-6 &&
          !filtered.observations[1].toObject()["used"].toBool() &&
          !filtered.observations[5].toObject()["used"].toBool(),
          "confirmed stations retain median filtering and explicit exclusions");
    confirmed.skipped["A"]="expired";
    confirmed.skipped["B"]="offline";
    const auto missing=confirmed.solve();
    check(missing.skipped.contains("P") && !missing.results.value("P").accepted &&
          missing.participants.isEmpty(),"expired controls cannot count towards three neighbors");
}

void testStaleCoordinates()
{
    const QPointF moved(2.4,4.5), next(2,6);
    auto m=survey(moved,true);
    m.nodes["Q"]={{},{},0,0,false,false,{}};
    for (const QString key:QStringList{"A","B","P"}) {
        const auto ref=key=="P" ? moved : m.nodes.value(key).current;
        const double d=QLineF(next,ref).length();
        add(m,"Q",key,{d,d,d});
    }
    const auto preview=m.solve();
    const auto p=preview.results.value("P"), q=preview.results.value("Q");
    check(p.accepted && q.accepted && QLineF(p.position,moved).length()<1e-5 &&
          QLineF(q.position,next).length()<1e-5,"fit old positions before using them for new stations");
    check(p.before>1 && preview.liveSurveys["P"]["start_x"]==1 && preview.liveSurveys["P"]["start_y"]==1,
          "report project coordinates and RMSE before the prefit");
    check(m.nodes.value("P").current==QPointF(1,1) && !m.nodes.value("Q").confirmed,
          "preview leaves original coordinates and confirmation untouched");
}

void testIndependentGroups()
{
    // X, Y and Z have three neighbors each, but their triangle can rotate
    // about A. P shares only the fixed control A with this component.
    Stations s;
    s["A"]={{0,0},{},0,true};
    s["B"]={{4,0},{},0,true};
    s["C"]={{0,3},{},0,true};
    s["P"]={{1,2},{},0,false};
    s["X"]={{-2,1},{},0,false};
    s["Y"]={{-2,3},{},0,false};
    s["Z"]={{-4,2},{},0,false};
    QVector<Range> ranges;
    for (const auto& pair:QVector<Pair>{{"P","A"},{"P","B"},{"P","C"},{"X","A"},{"Y","A"},
                                      {"Z","A"},{"X","Y"},{"Y","Z"},{"Z","X"}}) {
        const double d=QLineF(s[pair.first].original,s[pair.second].original).length();
        ranges.append({pair.first,pair.second,d});
    }
    const auto result=optimize(s,ranges,0.5);
    check(result.value("P").accepted,"a separate rigid component still passes");
    for (const auto& key:QStringList{"X","Y","Z"})
        check(!result.value(key).accepted && !result.value(key).reason.isEmpty(),
              "reject single-pivot geometry even with zero residual");
}

void testEntrancePlan()
{
    Stations s;
    s["A"]={{-1,0},{},0,true};
    s["B"]={{ 1,0},{},0,true};
    s["C"]={{-1,-2},{},0,true};
    s["D"]={{ 1,-2},{},0,true};
    for (int i=0;i<6;++i)
        s[QString("P%1").arg(i+1)]={{i%2?1.:-1.,i>=4?4.2:2.+i/2},{},0,false};
    const auto edges=[&] {
        QSet<QPair<QString,QString>> seen;
        for (const auto& pair:nearbyPairs(s)) {
            const auto id=qMakePair(std::min(pair.first,pair.second),std::max(pair.first,pair.second));
            check(!seen.contains(id) && !s[pair.first].fixed,"unique scheduled links from advancing stations");
            seen.insert(id);
        }
        return seen;
    };
    const auto close=edges();
    check(close.contains(QPair<QString,QString>{"C","P1"}) && close.contains(QPair<QString,QString>{"D","P2"}),"two local transverse controls");
    s["C"].original.setY(-100);
    s["D"].original.setY(-100);
    const auto far=edges();
    check(far.size()+2==close.size() && !far.contains(QPair<QString,QString>{"C","P1"}) && !far.contains(QPair<QString,QString>{"D","P2"}),
          "do not schedule distant entrance links");
}

void testReview()
{
    Stations s;
    s["A"]={{0,0},{},0,true};
    s["B"]={{4,0},{},0,true};
    s["C"]={{0,4},{},0,true};
    s["P"]={{1,2},{},0,false};
    s["Q"]={{3,2},{},0,false};
    s["R"]={{2,4},{},0,false};
    s["S"]={{4,5},{},0,false};
    QVector<Range> edges;
    for (const Pair& pair:QVector<Pair>{{"P","A"},{"P","B"},{"P","C"},{"Q","A"},{"Q","B"},{"Q","C"},
                                       {"R","P"},{"R","Q"},{"S","P"},{"S","Q"},{"S","R"}})
        edges.append({pair.first,pair.second,QLineF(s[pair.first].original,s[pair.second].original).length()});
    const auto result=optimize(s,edges,0.5,nullptr,true);
    check(result["R"].accepted && result["R"].ambiguous && result["S"].ambiguous &&
          QLineF(result["R"].alternative,{2,0}).length()<1e-6 &&
          result["R"].position==s["R"].original,"same-distance reflection keeps first fit and warns");
    check(!result["P"].ambiguous && !result["Q"].ambiguous,"unchanged stations need no warning");
    edges.append({"R","C",2});
    const auto unique=optimize(s,edges,0.5,nullptr,true);
    check(unique["R"].accepted && !unique["R"].ambiguous,"cross-turn edge resolves reflection");

    auto automatic=survey({1,2}).solve();
    check(automatic.autoApply(),"unambiguous new station still auto applies");
    automatic.review["P"]="mirror";
    check(!automatic.autoApply(),"operator must review flagged new stations");
    check(!survey({1,2},true).solve().autoApply(),"operator confirms replacements");

    // A previously fixed point cannot pass with a persistent contradictory
    // edge merely because it was repeatable across all three rounds.
    auto wrong=survey({1,2},true);
    wrong.distances[3]={20,20,20};
    const auto invalid=wrong.solve();
    check(!invalid.results.value("P").accepted && !invalid.autoApply(),
          "inconsistent confirmed ranges must not pass");
    auto bridge=survey({1,2});
    Stations known;
    for (const auto& key:QStringList{"A","C","D"})
        known[key]={bridge.nodes[key].current,{},0,true};
    check(bridge.needsBridge("P",known),"a gap in local references calls for cross-links");
    known["B"]={bridge.nodes["B"].current,{},0,true};
    check(!bridge.needsBridge("P",known),"full coverage needs no cross-links");
}

void testWalls()
{
    const QPointF target(3.8,5);
    auto m=survey(target);
    m.freeCoordinates=false; // Exercise the explicit legacy wall-seed path.
    const auto bend=m.solve();
    check(bend.results.value("P").accepted && !bend.surveys.value("P")["used_wall"].toBool() &&
          QLineF(bend.results.value("P").position,target).length()<1e-6,"free point on a bend");
    m.section.mode=m.section.id="manual";
    m.section.walls[0]={{0,0},{0,1},{"A","C"},true,false};
    m.section.walls[1]={{4,0},{0,1},{"B","D"},true,false};
    auto stale=m;
    stale.section.mode="bend";
    const auto curve=stale.solve();
    check(!curve.surveys.value("P")["used_wall"].toBool() &&
          QLineF(curve.results.value("P").position,target).length()<1e-6,
          "bend cannot reuse previous wall settings");
    const auto straight=m.solve();
    check(straight.results.value("P").accepted && straight.surveys.value("P")["used_wall"].toBool() &&
          std::abs(straight.results.value("P").position.x()-4)<1e-9,"preserve the selected wall");
    auto missing=m;
    missing.section.walls[1].anchors={"B","X"};
    missing.nodes["X"]={{4,6},{4,6},0,100,false,true,{}};
    const auto excluded=missing.solve();
    check(!excluded.results.value("P").accepted && !excluded.participants.contains("X") &&
          !excluded.autoApply(),"pruned wall control cannot become a saved reference");

    // A separate triangle attached to a single pivot has enough neighbors
    // but fails the rank check. Recompute P without this side line.
    missing.nodes["Y"]={{3,7},{3,7},0,100,false,true,{}};
    missing.nodes["Z"]={{5,7},{5,7},0,100,false,true,{}};
    for (const auto& pair:QVector<Pair>{{"X","D"},{"Y","D"},{"Z","D"},{"X","Y"},{"Y","Z"},{"Z","X"}}) {
        const double d=QLineF(missing.nodes[pair.first].current,missing.nodes[pair.second].current).length();
        add(missing,pair.first,pair.second,{d,d,d});
    }
    const auto recovered=missing.solve();
    check(recovered.results.value("P").accepted && recovered.review.contains("P") &&
          !recovered.autoApply() && !recovered.firstReferences.value("P").contains("X") &&
          !recovered.surveys.value("P")["used_wall"].toBool() &&
          QLineF(recovered.results.value("P").position,target).length()<1e-6,
          "failed independent side control triggers a reviewed free fit");

    m.nodes["P"]={{4,4},{4,4},0,100,false,true,straight.surveys.value("P")};
    const auto refit=m.solve().results.value("P");
    check(refit.accepted && QLineF(refit.position,target).length()<1e-6,
          "remeasure discards historical tangent");
    m.nodes["P"].survey["line_dy"]=0;
    const auto invalid=m.solve();
    check(invalid.results.value("P").accepted && QLineF(invalid.results.value("P").position,target).length()<1e-6,
          "invalid historical axis cannot block free remeasurement");
}
}
void checkSelfCalibration(){
    using namespace range_joint;
    check(distance_profile::defaultRounds==10,"default paired rounds");
    for(int mode:{1,2}){
        Input in;
        auto& m=in.model;
        m.mode=mode;m.varyA=m.varyB=true;
        for(double d:{2.,6.,10.,16.,25.}) in.knots[d]=mode==1?-.005*d-.1:-.04*std::log(d)-.1;
        check(m.fit(in.knots) && std::abs(m.b+.1)<1e-10,"fit");
        check(Model::decode(m.encode()).encode()==m.encode(),"model roundtrip");
        check(m.correction(in.knots,50)==m.correction(in.knots,25),"clamp");
        m.extend=true;
        check(m.correction(in.knots,50)<m.correction(in.knots,25),"extend");
        in.points={{"1",{0,0}},{"2",{5,0}},{"3",{0,-6}},{"4",{5,-6}},{"5",{12,0}},{"6",{16,-6}}};
        in.controls={"1","2","3","4"};
        for(auto a:in.points.keys())for(auto b:in.points.keys())if(a>b && !in.controls.contains(a)){
            double d=QLineF(in.points[a],in.points[b]).length(),raw=d;
            for(int i=0;i<14;++i)raw=d-m.correction(in.knots,raw);
            in.edges.append({a,b,raw});
        }
        for(bool forced:{false,true}){
            in.forced.enabled=forced;in.forced.start="1";in.forced.forward="2";in.forced.width=6;
            in.forced.sides={{"5",0},{"6",1}};
            in.points["5"]={12.21,0};in.points["6"]={15.86,-6};
            auto out=range_joint::solve(in);
            check(out.fixed.ok(),qPrintable(out.fixed.issue));
            check(out.joint.ok(),qPrintable(out.joint.issue));
            check(out.joint.rms<1e-5 && out.joint.model.valid() && out.joint.points["1"]==in.points["1"],"known geometry");
            auto shifted=in;
            for(auto& e:shifted.edges)e.raw+=.018;
            auto drift=range_joint::solve(shifted);
            check(drift.joint.ok() && drift.joint.rms<drift.fixed.rms && drift.joint.model.valid(),"recover drift");
            auto replay=range_joint::solve(shifted);
            check(replay.joint.model.encode()==drift.joint.model.encode(),"deterministic raw replay");
        }
        auto locked=in;
        locked.model.varyA=false;
        auto onlyB=range_joint::solve(locked);
        check(onlyB.joint.ok() && onlyB.joint.model.a==m.a,"locked A");
        locked.knots.erase(locked.knots.begin());
        locked.knots.erase(locked.knots.begin());
        locked.knots.erase(locked.knots.begin());
        auto sparse=range_joint::solve(locked);
        check(sparse.fixed.ok() && !sparse.joint.ok(),"sparse fallback");
        in.edges.clear();check(!range_joint::solve(in).fixed.ok(),"no observations");
        in.forced.turns={{"5","6",90}};
        in.points["5"]={20,0};in.points["6"]={14,-6};in.points["7"]={20,-14};
        in.forced.sides["7"]=0;
        for(auto a:in.points.keys())for(auto b:in.points.keys())if(a>b && !in.controls.contains(a)){
            double d=QLineF(in.points[a],in.points[b]).length(),raw=d;
            for(int i=0;i<14;++i)raw=d-m.correction(in.knots,raw);
            in.edges.append({a,b,raw});
        }
        auto turn=range_joint::solve(in);
        check(turn.fixed.ok() && turn.joint.ok() && turn.joint.rms<1e-5,"paired forced bend");
    }
}
int main()
{
    checkSelfCalibration();
    for(int n=1;n<=10;++n) {
        check(tunnel_rounds::required(n)==std::max(1,n-1),"advancing round threshold");
        auto m=survey({1,2});
        m.rounds=n;
        for(auto& row:m.distances) {const double d=row.front();row.fill(d,n);}
        check(m.solve().results.value("P").accepted,"advancing 1-10 valid rounds");
        for(auto& row:m.distances) row.fill(0);
        check(!m.solve().results.value("P").accepted,"empty observation set rejected");
        check(distance_profile::validBatch(n,n) && !distance_profile::validBatch(n,n+1) &&
              !distance_profile::validBatch(n,std::min(n,3)-1),"pair calibration round threshold");
    }
    check(!distance_profile::validBatch(0,0) && !distance_profile::validBatch(1.5,1) &&
          !distance_profile::validBatch(11,3),"invalid new calibration plan");
    check(distance_profile::trimmedMean({7})==7 && distance_profile::trimmedMean({2,4})==3 &&
          distance_profile::trimmedMean({2,4,80})==4 &&
          distance_profile::trimmedMean(std::vector<double>(30,3))==3,"short and legacy calibration estimates");
    replay(8);
    replay(7);
    testMeasurements();
    testRouteFit();
    testStaleCoordinates();
    testIndependentGroups();
    testEntrancePlan();
    testReview();
    testWalls();
    return 0;
}
