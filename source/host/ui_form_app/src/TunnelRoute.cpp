#include "TunnelRoute.h"
#include <array>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <limits>

namespace tunnel_route {
namespace {
using Section=tunnel_geometry::Section;
double dot(QPointF a, QPointF b) { return QPointF::dotProduct(a,b); }
double length(QPointF p) { return std::hypot(p.x(), p.y()); }
QPointF across(QPointF forward) { return {forward.y(), -forward.x()}; }
QPointF unit(QPointF p) { return length(p)>1e-8 ? p/length(p) : QPointF(); }
double headingOf(QPointF direction) { return qRadiansToDegrees(std::atan2(direction.x(),direction.y())); }
QPointF directionOf(double heading) {
    const double a=qDegreesToRadians(heading);
    return {std::sin(a),std::cos(a)};
}
double turn(QPointF before,QPointF after) {
    return qRadiansToDegrees(std::atan2(dot(after,across(before)),dot(after,before)));
}

struct StripFit {
    QPointF mid, forward;
    double span=0, worst=0;
};

// Orthogonal linear regression is invariant to rotation, including an exit
// running along X or back towards the entrance.
StripFit fitStrip(const QVector<QPointF>& points, QPointF reference)
{
    StripFit fit;
    if (points.size()<2) return fit;
    for (const auto& point:points) fit.mid+=point;
    fit.mid/=points.size();
    double xx=0,xy=0,yy=0;
    for (const auto& p:points) {
        const auto d=p-fit.mid;
        xx+=d.x()*d.x(); xy+=d.x()*d.y(); yy+=d.y()*d.y();
    }
    const double a=0.5*std::atan2(2*xy,xx-yy);
    fit.forward={std::cos(a),std::sin(a)};
    if (dot(fit.forward,reference)<0) fit.forward=-fit.forward;
    double lo=0,hi=0;
    for (const auto& p:points) {
        const auto d=p-fit.mid;
        fit.worst=std::max(fit.worst,std::abs(dot(d,across(fit.forward))));
        lo=std::min(lo,dot(d,fit.forward));
        hi=std::max(hi,dot(d,fit.forward));
    }
    fit.span=hi-lo;
    return fit;
}

struct Observation {
    QString key;
    QPointF point;
    int side;
};
using Track = QVector<Observation>;
using Tracks = std::array<Track,2>;

QString serial(const QString& key) { return key.right(6).toUpper(); }
bool valid(const Sample& sample) {
    return sample.valid && std::isfinite(sample.point.x()) && std::isfinite(sample.point.y());
}
bool paired(const Section& s) { return s.walls[0].valid && s.walls[1].valid; }
void orient(Section& s,QPointF forward) {
    s.forward=forward;
    s.heading=headingOf(forward);
    s.across=across(forward);
}
double widthAt(const Section& s,QPointF p) {
    return dot(s.project(Right,p)-s.project(Left,p),s.across);
}
void warn(Decision& d,const QString& text) {
    if (!d.warning.isEmpty()) d.warning+=" · ";
    d.warning+=text;
}

// Reject crossings, one-sided clusters, or a pair of short transverse chords.
// Check separation at BOTH ends of the observed span, not only at its midpoint.
bool fitPair(const Tracks& tracks, Section& section,double tolerance,double width,bool exiting)
{
    Section trial=section;
    for (int side:{Left,Right}) {
        QVector<QPointF> xy;
        QStringList keys;
        for (const auto& p:tracks[side]) {
            xy.append(p.point);
            keys.append(p.key);
        }
        if (xy.size()<(exiting?3:2)) return false;
        const auto fit=fitStrip(xy,section.forward);
        if (fit.span<std::max(exiting?1.0:0.5,2*tolerance) || fit.worst>tolerance ||
            dot(fit.forward,section.forward)<0.866) return false;
        if (exiting) {
            // Three collinear points on each side must also progress in order.
            const auto a=xy[1]-xy[0], b=xy[2]-xy[1];
            if (dot(a,fit.forward)<0.25 || dot(b,fit.forward)<0.25 || std::abs(turn(a,b))>6) return false;
        }
        trial.walls[side]={fit.mid,fit.forward,keys,true,false};
    }
    const auto l=trial.walls[Left].tangent,r=trial.walls[Right].tangent;
    if (std::abs(turn(l,r))>(exiting?5:10)) return false;
    orient(trial,unit(l+r));
    if (exiting) {
        const auto along=[&](const Observation& p){return dot(p.point,trial.forward);};
        const double begin=std::max(along(tracks[0].first()),along(tracks[1].first()));
        const double end=std::min(along(tracks[0].last()),along(tracks[1].last()));
        if (end<=begin) return false; // Both walls must cover the same straight.
    }
    double lo=std::numeric_limits<double>::max(),hi=0;
    for (const auto& track:tracks) {
        for (const auto& p:track) {
            const double w=widthAt(trial,p.point);
            lo=std::min(lo,w);
            hi=std::max(hi,w);
            if (width>0 && std::abs(w-width)>std::max(2*tolerance,0.2*width)) return false;
        }
    }
    if (lo<=std::max(0.3,2*tolerance) || hi-lo>std::max(2*tolerance,0.2*lo)) return false;
    section=trial;
    return true;
}

// Search for two transverse clusters. A sample with nearly equal support
// for both sides stays out of the fit. One bad initial coordinate must not
// determine the heading or make the whole entrance unusable.
bool bootstrap(const Track& samples,Section& section,double tolerance,double width)
{
    if (samples.size()<4) return false;
    int best=0;
    bool ambiguous=false;
    Section chosen;
    for (const auto& a:samples) {
        if (a.side==Right) continue;
        for (const auto& b:samples) {
            if (b.side==Left || dot(b.point-a.point,section.across)<=2*tolerance) continue;
            Tracks tracks;
            for (const auto& p:samples) {
                const double dl=std::abs(dot(p.point-a.point,section.across));
                const double dr=std::abs(dot(p.point-b.point,section.across));
                if (std::min(dl,dr)>tolerance || std::abs(dl-dr)<=tolerance*0.5) continue;
                const int side=dl<dr?Left:Right;
                if (p.side==Unknown || p.side==side) tracks[side].append(p);
            }
            const int count=tracks[0].size()+tracks[1].size();
            if (count<best) continue;
            Section trial=section;
            if (!fitPair(tracks,trial,tolerance,width,false)) continue;
            if (count==best) {
                for (int s:{Left,Right})
                    if (length(chosen.project(s,a.point)-trial.project(s,a.point))>tolerance) ambiguous=true;
                continue;
            }
            best=count;
            chosen=trial;
            ambiguous=false;
        }
    }
    if (!best || ambiguous) return false;
    section=chosen;
    return true;
}

int classify(double deltaLeft,double deltaRight,double snap)
{
    const auto gap=deltaLeft-deltaRight;
    if (gap<=0 || std::abs(std::abs(deltaLeft)-std::abs(deltaRight))<=std::min(snap,gap*0.3))
        return Unknown;
    return std::abs(deltaLeft)<std::abs(deltaRight)?Left:Right;
}

struct Bend {
    QPointF startDirection;
    std::optional<QPointF> startCentre;
    double width=0;
    Tracks tracks;
    std::optional<QPointF> stable;
    QString firstStable;

    std::optional<QPointF> localCentre(const Section& s) const {
        // Predict lateral coordinates from the newest same-wall observation.
        // Opposite-side links often point across the tunnel, not along it.
        if (width<=0) return {};
        if (!tracks[0].isEmpty() && !tracks[1].isEmpty())
            return (tracks[0].last().point+tracks[1].last().point)/2;
        if (!tracks[0].isEmpty()) return tracks[0].last().point+s.across*width/2;
        if (!tracks[1].isEmpty()) return tracks[1].last().point-s.across*width/2;
        return startCentre;
    }

    int classifyPoint(QPointF point,const Section& s,double snap) const {
        const auto centre=localCentre(s);
        if (!centre) return Unknown;
        const double d=dot(point-*centre,s.across);
        return classify(d+width/2,d-width/2,snap);
    }

    void observe(const Observation& p,Section& s,const Turn& spec,Decision& d,
                 const Config& cfg) {
        if (p.side==Unknown) {
            stable.reset();
            return;
        }
        auto& track=tracks[p.side];
        if (!track.isEmpty()) {
            const auto delta=p.point-track.last().point;
            if (length(delta)<0.25 || dot(delta,s.forward)<0.25*length(delta)) {
                warn(d,QStringLiteral("同侧站顺序或间距异常，请复核"));
                stable.reset();
                return;
            }
            auto tangent=unit(delta);
            const auto& other=tracks[1-p.side];
            if (other.size()>=2) {
                const auto previous=unit(other.last().point-other[other.size()-2].point);
                if (dot(previous,tangent)>0.85) tangent=unit(previous+tangent);
            }
            orient(s,tangent);
        }
        track.append(p);
        if (track.size()>3) track.removeFirst();
        if (width<=0 && !tracks[Left].isEmpty() && !tracks[Right].isEmpty()) {
            // Explicit left/right starters can supply the first trustworthy
            // cross-section even if the entrance has too few control points.
            const auto gap=tracks[Right].last().point-tracks[Left].last().point;
            const double span=dot(gap,s.across);
            if (span>2*cfg.snap && std::abs(dot(gap,s.forward))<span) width=span;
            else if (span<=0) warn(d,QStringLiteral("指定左右首站顺序与前进方向不符"));
        }
        const double angle=turn(startDirection,s.forward);
        if (spec.direction && spec.direction*angle < -10 && std::abs(angle)<175)
            warn(d,QStringLiteral("实测转向与指定方向相反"));
        if (spec.angle && std::abs(angle)>*spec.angle+12)
            warn(d,QStringLiteral("实测转角超过指定角度"));
        if (spec.radius && (spec.centre || startCentre) && spec.direction) {
            const auto centre=spec.centre ? *spec.centre : *startCentre;
            const auto origin=centre+across(startDirection)*(*spec.radius*spec.direction);
            const double expected=*spec.radius+(p.side==Left?1:-1)*spec.direction*width/2;
            if (std::abs(length(p.point-origin)-expected)>std::max(cfg.alert,0.1 * *spec.radius))
                warn(d,QStringLiteral("实测点与设定圆弧不符"));
        }

        if (!cfg.detect || d.turn<0 || !spec.exit.isEmpty()) return;
        Section trial=s;
        if (!fitPair(tracks,trial,std::min(cfg.snap,0.2),width,true) ||
            (spec.angle && std::abs(std::abs(angle)-*spec.angle)>10) ||
            (spec.direction && spec.direction*angle < -10 && std::abs(angle)<175)) {
            stable.reset();
            return;
        }
        // On a wide-radius arc both walls can look straight over three
        // samples. Reject coherent curvature even when each wall passes
        // the individual chord and fit tolerances.
        const auto rotation=[](const Track& t) {
            return turn(t[1].point-t[0].point,t[2].point-t[1].point);
        };
        const double left=rotation(tracks[Left]), right=rotation(tracks[Right]);
        if (left*right>0 && std::abs(left+right)>2.0) {
            stable.reset();
            return;
        }
        if (stable && std::abs(turn(*stable,trial.forward))<4) {
            d.exitReady=true;
            d.suggestedStart=firstStable;
        } else {
            // A fit straddling the end of a curve can contain one point
            // from the arc. Prefer the first common, stable cross-section.
            const auto index=std::max(std::abs(left),std::abs(right))>0.25 ? 1 : 0;
            const auto l=tracks[Left][index].key, r=tracks[Right][index].key;
            firstStable=serial(l)<serial(r)?l:r;
        }
        stable=trial.forward;
    }
};
} // namespace

Decisions analyze(const Config& cfg,const Section& base,const Samples& samples)
{
    Track pending,ordered;
    QSet<QString> held;
    for (auto it=samples.cbegin();it!=samples.cend();++it) {
        if (!valid(it.value())) continue;
        if (it->side==Unassigned) {
            if (it->initial) continue;
            held.insert(it.key());
        }
        auto& items=it->initial?pending:ordered;
        const int side=(it->side==Left || it->side==Right)?it->side:Unknown;
        items.append({it.key(),it->point,side});
    }
    const auto sortById=[](const Observation& a,const Observation& b){return serial(a.key)<serial(b.key);};
    std::stable_sort(ordered.begin(),ordered.end(),sortById);
    std::stable_sort(pending.begin(),pending.end(),sortById);
    const double tolerance=std::clamp(cfg.snap,0.05,0.5);
    // Manual changes take effect from their own UUID. Earlier turns remain
    // reproducible on remeasurement, including when a lower UUID is backfilled.
    bool manualPending=!base.from.isEmpty();
    Section active=manualPending ? Section{} : base;
    if (active.mode.isEmpty()) active.mode="entrance";
    if (active.mode=="bend") {
        active.walls[0]={};
        active.walls[1]={};
    }
    QVector<int> indices;
    for (int i=0;i<cfg.turns.size();++i)
        if (cfg.turns[i].enabled && !cfg.turns[i].start.isEmpty()) indices.append(i);
    std::stable_sort(indices.begin(),indices.end(),[&](int a,int b){
        return serial(cfg.turns[a].start)<serial(cfg.turns[b].start);
    });
    Decisions out;
    int current=-1,next=0;
    Section before;
    Bend bend;
    bend.startDirection=active.forward;
    std::array<double,2> priorDeviation{};
    std::array<QString,2> firstDeviation;
    for (const auto& station:ordered) {
        Decision d;
        const auto key=serial(station.key);
        const auto point=station.point;
        d.side=station.side;
        if (manualPending && key>=serial(base.from)) {
            manualPending=false;
            while (next<indices.size() && serial(cfg.turns[indices[next]].start)<=serial(base.from)) ++next;
            current=-1;
            active=base;
            bend=Bend{};
            bend.startDirection=active.forward;
            pending.clear();
            priorDeviation={};
            firstDeviation={};
        }
        while (next<indices.size() && serial(cfg.turns[indices[next]].start)<=key) {
            current=indices[next++];
            const auto& spec=cfg.turns[current];
            if (!paired(active) && active.mode!="bend" && !pending.isEmpty())
                bootstrap(pending,active,tolerance,bend.width);
            before=active;
            const double lastWidth=bend.width;
            const auto lastCentre=bend.localCentre(before);
            bend=Bend{};
            bend.startDirection=before.forward;
            bend.width=lastWidth;
            if (paired(before) && widthAt(before,point)>0) {
                bend.width=widthAt(before,point);
                bend.startCentre=(before.project(0,point)+before.project(1,point))/2;
            }
            if (spec.centre) {
                if (bend.startCentre && std::abs(dot(*bend.startCentre-*spec.centre,before.across))>cfg.alert)
                    warn(d,QStringLiteral("弯道起点与入口中心线偏差较大"));
                if (key==serial(spec.start) && length(point-*spec.centre)>std::max(3*cfg.alert,bend.width*1.5))
                    warn(d,QStringLiteral("弯道起点坐标与首站相距较远"));
                if (!bend.startCentre) bend.startCentre=spec.centre;
            }
            // Consecutive bends may have no intervening fitted straight.
            // Carry a transverse reference, never the previous exit votes.
            if (!bend.startCentre && lastCentre)
                bend.startCentre=*lastCentre+before.forward*dot(point-*lastCentre,before.forward);
            active.mode="bend";
            active.id="bend-"+serial(spec.start);
            active.walls[0]={};
            active.walls[1]={};
            pending.clear();
            priorDeviation={};
            firstDeviation={};
        }
        const Turn spec=current<0?Turn{}:cfg.turns[current];
        d.turn=current;
        if (current>=0 && active.mode=="bend" && !spec.exit.isEmpty() && key>=serial(spec.exit)) {
            // No line from the previous straight may constrain this part.
            active.mode="manual";
            active.id="exit-"+serial(spec.exit);
            if (spec.angle && spec.direction) {
                const auto predicted=directionOf(headingOf(bend.startDirection)+spec.direction * *spec.angle);
                if (std::abs(turn(active.forward,predicted))>15)
                    warn(d,QStringLiteral("出弯实测方向与设定转角不符，请复核"));
                if (bend.tracks[0].size()<2 && bend.tracks[1].size()<2)
                    orient(active,predicted);
            }
            pending.clear();
        }
        if (held.contains(station.key)) {
            // Keep the UUID boundary, but never use this sample to estimate a
            // wall, lateral trend, heading or stable exit.
            d.section=active;
            priorDeviation={};
            bend.stable.reset();
            out.insert(station.key,d);
            continue;
        }
        bool entering=active.mode=="bend";
        if (entering) {
            const int first=key==serial(spec.left)?Left:key==serial(spec.right)?Right:Unknown;
            if (first!=Unknown) {
                if (d.side!=Unknown && d.side!=first) warn(d,QStringLiteral("站点侧别与指定首站冲突"));
                else d.side=first;
            }
            if (d.side==Unknown) d.side=bend.classifyPoint(point,active,cfg.snap);
            const auto sideStart=d.side==Left?spec.left:d.side==Right?spec.right:QString();
            if (!sideStart.isEmpty() && key<serial(sideStart)) entering=false;
        }
        if (entering) {
            bend.observe({station.key,point,d.side},active,spec,d,cfg);
            d.section=active;
        } else {
            const bool early=active.mode=="bend";
            d.section=early?before:active;
            if (!paired(d.section) && !early && (current>=0 || (cfg.detect && active.mode=="entrance"))) {
                if (bootstrap(pending,active,tolerance,bend.width)) {
                    if (current>=0) active.mode="manual";
                    d.section=active;
                } else {
                    // Before the new straight has enough observations, retain
                    // only the bend's local heading and side predictor. Line
                    // fitting uses exclusively classified post-exit samples.
                    if (current>=0) {
                        if (d.side==Unknown) d.side=bend.classifyPoint(point,active,cfg.snap);
                        if (d.side!=Unknown) {
                            Decision local;
                            bend.observe({station.key,point,d.side},active,Turn{},local,cfg);
                            d.section=active;
                            if (!local.warning.isEmpty()) warn(d,local.warning);
                        }
                    }
                    if (current<0 || (d.side!=Unknown && d.warning.isEmpty())) {
                        while (pending.size()>=12) pending.removeFirst();
                        pending.append({station.key,point,d.side});
                    }
                }
            }
            const auto& s=d.section;
            if (paired(s) && widthAt(s,point)>0) {
                const double dl=dot(point-s.project(Left,point),s.across);
                const double dr=dot(point-s.project(Right,point),s.across);
                const auto inferred=classify(dl,dr,cfg.snap);
                if (d.side==Unknown) d.side=inferred;
                else if (inferred!=Unknown && inferred!=d.side)
                    warn(d,QStringLiteral("人工侧别与测距位置不一致，请复核"));
                if (d.side!=Unknown) {
                    d.hasDeviation=true;
                    d.deviation=d.side==Left?dl:dr;
                    d.suspect=cfg.detect && !early && std::abs(d.deviation)>cfg.alert;
                    if (d.suspect) warn(d,QStringLiteral("单站横向偏差超限，建议复测"));
                    if (!early && cfg.detect && std::abs(d.deviation)>cfg.snap) {
                        d.trend=priorDeviation[d.side]*d.deviation>0;
                        if (!d.trend) firstDeviation[d.side]=station.key;
                        else {
                            d.suggestedStart=firstDeviation[d.side];
                            warn(d,QStringLiteral("连续同向偏移，可能进入弯段"));
                        }
                        priorDeviation[d.side]=d.deviation;
                    } else priorDeviation[d.side]=0;
                } else priorDeviation={};
            } else priorDeviation={};
        }
        out.insert(station.key,d);
    }
    return out;
}

} // namespace tunnel_route
