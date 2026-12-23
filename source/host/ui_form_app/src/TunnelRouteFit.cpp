#include "TunnelRouteFit.h"
#include <QLineF>
#include <QObject>
#include <cmath>

namespace tunnel_route {
using namespace tunnel_network;
namespace {
void review(NetworkPreview& preview,const QString& key,const QString& text)
{
    if (text.isEmpty()) return;
    auto& note=preview.review[key];
    if (!note.isEmpty()) note+=" · ";
    note+=text;
}
}

NetworkPreview solveLive(Measurement field,const Config& config,const Sides& sides)
{
    field.useFixedControlsOnly();
    auto out=field.solve();
    Stations stations;
    for (auto it=field.nodes.cbegin();it!=field.nodes.cend();++it) {
        if (field.skipped.contains(it.key())) continue;
        if (it->initial && it->confirmed)
            stations[it.key()]={it->current,{},it->height,true};
        else if (out.results.value(it.key()).accepted)
            stations[it.key()]={out.results.value(it.key()).position,{},it->height,false};
    }
    if (out.firstReferences.isEmpty()) {
        // Before any station can be initialized, at least one target must
        // see three fixed controls in the same round. Count direct links only.
        QString target;
        QStringList best;
        for (auto it=field.nodes.cbegin();it!=field.nodes.cend();++it) {
            if (it->initial || field.skipped.contains(it.key())) continue;
            for (int round=0;round<field.rounds;++round) {
                const auto fit=field.checkRound(it.key(),round,stations);
                if (fit.anchors.size()<=best.size()) continue;
                target=it.key();
                best=fit.anchors;
            }
        }
        if (best.isEmpty()) {
            out.startupIssue=QObject::tr("本批没有可用于起算的初始站测距，请检查入口附近设备和遮挡。");
        } else if (best.size()<3) {
            for (auto& name:best) name=name.right(6);
            out.startupIssue=QObject::tr("本批单轮最多连到 %1 台初始站（%2 → %3），还差 %4 台。请让入口推进站能测到至少 3 台不共线的初始站。")
                .arg(best.size()).arg(target.right(6),best.join("、")).arg(3-best.size());
        }
    }
    QVector<Range> ranges;
    for (const auto& value:std::as_const(out.observations)) {
        const auto o=value.toObject();
        if (o["used"].toBool())
            ranges.append({o["target"].toString(),o["station"].toString(),o["distance_m"].toDouble()});
    }
    if (config.widthEnabled || config.lineEnabled)
        refine(out,stations,ranges,field.limit,field.section,config,sides);
    for (auto it=out.liveSurveys.begin();it!=out.liveSurveys.end();++it) {
        it.value()["fresh_start"]=true;
        it.value()["joint_optimization"]=!field.sequentialOnly;
        if (!it->value("first_fix").toBool() || it->value("shift_m").toDouble()<=field.repeatLimit ||
            out.review.contains(it.key())) continue;
        review(out,it.key(),QObject::tr("初算点偏移较大"));
        it.value()["review_reason"]=out.review.value(it.key());
    }
    return out;
}

void refine(NetworkPreview& out,const Stations& stations,const QVector<Range>& ranges,
            double limit,const tunnel_geometry::Section& base,const Config& config,const Sides& sides)
{
    // Only rehabilitate a line using the current free solution. A side or a turn
    // must never supply a missing observation, resolve a reflection, or rescue a failed fit.
    Samples samples;
    Stations working;
    for (auto it=stations.cbegin();it!=stations.cend();++it) {
        const auto r=out.results.value(it.key());
        if (!it->fixed && !r.accepted) continue;
        const auto point=it->fixed ? it->original : r.position;
        samples[it.key()]={point,sides.value(it.key(),Unknown),it->fixed,!r.ambiguous};
        working[it.key()]={point,{},it->height,it->fixed};
        if (r.ambiguous && !out.review.contains(it.key()))
            review(out,it.key(),QObject::tr("存在镜像解，请核对方向"));
    }
    auto origin=base;
    // The free fit supplies all moving coordinates. Never import a previous
    // tangent or a wall inferred from a saved width.
    for (auto& wall:origin.walls) {
        if (wall.inferred || wall.anchors.size()<2) wall.valid=false;
        for (const auto& key:wall.anchors)
            if (!samples.contains(key) || !samples.value(key).initial || !samples.value(key).valid ||
                samples.value(key).side==Unassigned)
                wall.valid=false;
    }
    const auto decisions=analyze(config,origin,samples);
    QSet<QString> projected,adjusting;
    const auto freeResults=out.results;
    QMap<QString,Result> constrained;
    Decisions finalGeometry;
    QString fallback;
    for (auto it=decisions.cbegin();it!=decisions.cend();++it) {
        const auto& d=it.value();
        const auto key=it.key();
        review(out,key,d.warning);
        if (d.exitReady) review(out,key,QObject::tr("两侧已趋于平直，可核对出弯站 %1").arg(d.suggestedStart.right(6)));
        if (d.band.weight>0) {
            working[key].band=d.band;
            if (std::abs(d.band.excess(working.value(key).original))>1e-8)
                adjusting.insert(key);
        }
        if (!d.canSnap(config)) continue;
        const auto& line=d.section.walls[d.side];
        if (!line.valid || line.anchors.isEmpty() || line.anchors.contains(key)) continue;
        const auto point=d.section.project(d.side,samples.value(key).point);
        if (!std::isfinite(point.x()) || !std::isfinite(point.y()) ||
            QLineF(point,samples.value(key).point).length()>config.snap+1e-8) continue;
        working[key].original=point;
        working[key].tangent=line.tangent;
        projected.insert(key);
    }
    adjusting.unite(projected);
    if (!adjusting.isEmpty()) {
        QJsonArray trace;
        constrained=optimize(working,ranges,limit,&trace,true);
        if (config.widthEnabled) {
            auto updated=samples;
            for (auto it=constrained.cbegin();it!=constrained.cend();++it)
                if (it->accepted) updated[it.key()].point=it->position;
            finalGeometry=analyze(config,origin,updated);
        }
        for (auto it=out.results.cbegin();it!=out.results.cend();++it) {
            if (!it->accepted) continue;
            const auto after=constrained.value(it.key());
            const auto d=decisions.value(it.key());
            if (!after.accepted || after.ambiguous || after.changedBranch || it->ambiguous)
                fallback=after.reason.isEmpty()?QObject::tr("联合解几何不可靠"):after.reason;
            else if (projected.contains(it.key()) && QLineF(it->position,after.position).length()>config.snap+1e-8)
                fallback=QObject::tr("贴线移动超限");
            else
                fallback=d.rejection(it->position,after.position,projected.contains(it.key()),it->after,after.after,limit);
            if (fallback.isEmpty() && d.band.weight>0) {
                const auto revised=finalGeometry.value(it.key());
                if (revised.band.weight<=0 || revised.side!=d.side || revised.section.id!=d.section.id)
                    fallback=QObject::tr("优化后局部宽度依据不可靠");
                else if (std::abs(revised.band.excess(after.position))>
                         (projected.contains(it.key()) ? 0 : std::abs(d.band.excess(it->position)))+1e-6)
                    fallback=QObject::tr("优化后局部宽度与约束冲突");
            }
            if (!fallback.isEmpty()) {
                fallback=it.key().right(6)+" · "+fallback+QObject::tr("，保留自由解");
                break;
            }
        }
        if (!fallback.isEmpty()) {
            for (const auto& key:std::as_const(adjusting)) {
                out.liveSurveys[key]["wall_fallback"]=true;
                review(out,key,fallback);
            }
        } else {
            for (auto it=out.results.begin();it!=out.results.end();++it) {
                if (!it->accepted) continue;
                it->position=constrained.value(it.key()).position;
                it->after=constrained.value(it.key()).after;
            }
            for (const auto& value:std::as_const(trace)) {
                auto step=value.toObject();
                step["phase"]="route_refit";
                out.iterations.append(step);
            }
        }
    }
    for (auto it=out.results.cbegin();it!=out.results.cend();++it) {
        if (!it->accepted) continue;
        const auto key=it.key();
        const auto freePoint=samples.value(key).point;
        const auto d=decisions.value(key);
        const bool snapped=fallback.isEmpty() && projected.contains(key);
        auto& live=out.liveSurveys[key];
        auto trial=constrained.value(key,*it);
        if (!trial.accepted) {
            trial.position=working.value(key).original;
            double squared=0;
            int count=0;
            for (const auto& edge:ranges) {
                if (edge.target!=key && edge.reference!=key) continue;
                if (!working.contains(edge.target) || !working.contains(edge.reference)) continue;
                const auto& a=working.value(edge.target);
                const auto& b=working.value(edge.reference);
                const auto delta=a.original-b.original;
                const double error=std::hypot(delta.x(),delta.y(),a.height-b.height)-edge.distance;
                squared+=error*error;
                ++count;
            }
            if (count) trial.after=std::sqrt(squared/count);
        }
        const auto info=d.record(config,freePoint,trial.position,projected.contains(key),
                                 freeResults.value(key).after,trial.after,fallback);
        for (auto field=info.begin();field!=info.end();++field) live[field.key()]=field.value();
        if (d.band.weight>0 && trial.accepted && finalGeometry.value(key).band.weight>0)
            live["width_after_m"]=finalGeometry.value(key).band.at(trial.position);
        live["final_x_m"]=it->position.x();
        live["final_y_m"]=it->position.y();
        if (live["used_width"].toBool()) {
            for (const auto& ref:d.band.references) out.participants.insert(ref);
        }
        live["heading_deg"]=d.section.heading;
        live["mode"]=d.section.mode;
        live["section"]=d.section.id;
        live["route_side"]=d.side;
        live["side_override"]=sides.value(key,Unknown);
        live["used_wall"]=snapped;
        live["rmse_after_m"]=it->after;
        live["review_reason"]=out.review.value(key);
        if (d.hasDeviation) live["deviation_m"]=d.deviation;
        if (live.contains("start_x"))
            live["shift_m"]=QLineF({live["start_x"].toDouble(),live["start_y"].toDouble()},it->position).length();
        if (snapped) {
            const auto& wall=d.section.walls[d.side];
            live["wall_refs"]=QJsonArray::fromStringList(wall.anchors);
            live["line_dx"]=wall.tangent.x();
            live["line_dy"]=wall.tangent.y();
            for (const auto& ref:wall.anchors) out.participants.insert(ref);
        }
        // Historical manual positions and original observations are immutable.
        // Only a brand new automatic survey can acquire a new set of wall refs.
        if (!live["first_fix"].toBool()) continue;
        auto& source=out.surveys[key];
        for (const auto& name:{"section","mode","heading_deg","route_side","used_wall",
                               "wall_refs","line_dx","line_dy","free_x_m","free_y_m"})
            if (live.contains(name)) source[name]=live.value(name);
        if (live["used_width"].toBool()) {
            auto& refs=out.firstReferences[key];
            refs+=d.band.references;
            refs.removeDuplicates();
        }
        if (snapped) {
            source["side"]=d.side==Left ? "left" : "right";
            auto& refs=out.firstReferences[key];
            refs+=d.section.walls[d.side].anchors;
            refs.removeDuplicates();
        }
    }
}
} // namespace tunnel_route
