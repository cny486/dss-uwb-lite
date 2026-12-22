#pragma once
#include "TunnelNetwork.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineF>
#include <QSettings>
#include <QSet>
#include <QtMath>
#include <cmath>
#include <limits>

namespace tunnel_forced {
inline constexpr int FreeStation=2;
struct Corner { QString first, second; double degrees=0, nextWidth=0; }; // 0 inherits previous width
inline double cornerOffset(double w,double next,double angle) {
    return (next-w*std::cos(angle))/std::sin(angle);
}
struct Config {
    bool enabled=false;
    QString start, forward;
    double width=0;
    QMap<QString,int> sides;
    QMap<QString,int> segments; // one-based; absent in legacy configurations
    QVector<Corner> turns;
    bool corrupt=false;
};
inline bool isFree(const Config& c,const QString& key) {
    if(!c.enabled || c.corrupt || c.sides.value(key,-1)!=FreeStation || key==c.start || key==c.forward) return false;
    for(const auto& t:c.turns) if(key==t.first || key==t.second) return false;
    return true;
}
inline QByteArray encode(const Config& c) {
    QJsonObject sides;
    for(auto i=c.sides.begin();i!=c.sides.end();++i) sides[i.key()]=i.value();
    QJsonObject segments;
    for(auto i=c.segments.begin();i!=c.segments.end();++i) segments[i.key()]=i.value();
    QJsonArray turns;
    for(const auto& t:c.turns) turns.append(QJsonObject{{"first",t.first},{"second",t.second},{"angle",t.degrees},{"nextWidth",t.nextWidth}});
    return QJsonDocument(QJsonObject{{"enabled",c.enabled},{"start",c.start},{"forward",c.forward},
        {"width",c.width},{"sides",sides},{"segments",segments},{"turns",turns}}).toJson(QJsonDocument::Compact);
}
inline constexpr auto storageKey="section/forcedV1";
inline Config load(const QString& path) {
    QSettings ini(path,QSettings::IniFormat);
    if(!ini.contains(storageKey) && ini.status()==QSettings::NoError) return {};
    const auto obj=QJsonDocument::fromJson(ini.value(storageKey).toByteArray()).object();
    Config c;
    c.corrupt=ini.status()!=QSettings::NoError || !obj["enabled"].isBool() || !obj["turns"].isArray() || !obj["sides"].isObject();
    c.start=obj["start"].toString(); c.forward=obj["forward"].toString(); c.width=obj["width"].toDouble();
    const auto sides=obj["sides"].toObject();
    const auto segments=obj["segments"].toObject();
    if(obj.contains("segments") && !obj["segments"].isObject()) c.corrupt=true;
    for(auto i=segments.begin();i!=segments.end();++i) c.segments[i.key()]=i.value().toInt(-1);
    for(auto i=sides.begin();i!=sides.end();++i) c.sides[i.key()]=i.value().toInt(-1);
    for(const auto v:obj["turns"].toArray()) {
        const auto t=v.toObject();
        if(!t["second"].isString()) c.corrupt=true;
        c.turns.append(Corner{t["first"].toString(),t["second"].toString(),t["angle"].toDouble(),t["nextWidth"].toDouble()});
    }
    c.enabled=c.corrupt || obj["enabled"].toBool();
    return c;
}
struct Site { QPointF point; bool initial=false, confirmed=false, valid=true; };
using Sites=QMap<QString,Site>;
inline int segmentOf(const Config& c,const QString& key) {
    if(!c.segments.isEmpty()) return c.segments.value(key,0);
    int index=1;
    for(const auto& t:c.turns) {
        if(key.right(6)<=t.first.right(6) || key==t.second) break;
        ++index;
    }
    return index;
}
inline QString validate(const Config& c,const Sites& sites) {
    if(c.corrupt) return QStringLiteral("强制配置损坏，请检查后重新应用。");
    if(!std::isfinite(c.width) || c.width<=0 || c.width>500) return QStringLiteral("请输入 0 到 500 米之间的有效宽度。");
    for(const auto& k:{c.start,c.forward}) {
        const auto a=sites.value(k);
        if(k.isEmpty() || !a.valid || !a.confirmed || !a.initial || !std::isfinite(a.point.x()) || !std::isfinite(a.point.y()))
            return QStringLiteral("%1：请选择已确认且有效的初始控制站。").arg(k);
    }
    if(QLineF(sites[c.start].point,sites[c.forward].point).length()<0.001)
        return QStringLiteral("起点与定向站重合，请选同侧前方的另一初始站。");
    for(auto i=c.segments.begin();i!=c.segments.end();++i)
        if(i.value()<1 || i.value()>c.turns.size()+1) return QStringLiteral("%1：请重新选择所属段。").arg(i.key());
    QString last; QSet<QString> used; int segment=0;
    for(const auto& t:c.turns) {
        ++segment;
        if(!std::isfinite(t.nextWidth)||t.nextWidth<0||t.nextWidth>500) return QStringLiteral("请核对下一段宽度。");
        if(!std::isfinite(t.degrees) || std::abs(t.degrees)<0.1 || std::abs(t.degrees)>=180)
            return QStringLiteral("%1：请补充 0.1° 至 179.9° 的转角。").arg(t.first);
        for(const auto& k:t.second.isEmpty()?QStringList{t.first}:QStringList{t.first,t.second}) {
            if(k.isEmpty() || !sites.contains(k) || sites[k].initial || !sites[k].valid || used.contains(k) ||
                (c.segments.isEmpty()?k.right(6)<=last:c.segments.value(k)!=segment) ||
                (c.sides.value(k,-1)!=0 && c.sides.value(k,-1)!=1))
                return QStringLiteral("第 %1 段：请选择有效交点，不能重复使用同一基站。%2").arg(segment).arg(k);
            used.insert(k);
            last=k.right(6);
        }
        if(!t.second.isEmpty() && c.sides[t.first]==c.sides[t.second]) return QStringLiteral("%1 与 %2 必须是相对两侧交点。").arg(t.first,t.second);
    }
    return {};
}
struct Axis {
    QPointF origin, u;
    QStringList refs;
    int segment=1;
    bool fixed=false;
    double minimum=0;
    double maximum=std::numeric_limits<double>::infinity();
    QPointF project(QPointF p) const { return fixed ? origin : origin+u*QPointF::dotProduct(p-origin,u); }
    bool contains(QPointF p) const {
        const double s=QPointF::dotProduct(p-origin,u);
        return QLineF(p,project(p)).length()<1e-6 && (fixed || (s>=minimum-1e-6 && s<=maximum+1e-6));
    }
};
inline QPointF right(QPointF u) { return {u.y(),-u.x()}; }
inline QString axisFor(const Config& c,const Sites& sites,const QString& key,Axis& a) {
    const auto issue=validate(c,sites);
    if(!issue.isEmpty()) return issue;
    const int side=c.sides.value(key,-1);
    if(!sites.contains(key) || !sites[key].valid || sites[key].initial || (side!=0 && side!=1))
        return QStringLiteral("%1：请在强制隧道中指定有效推进站的左右侧。").arg(key);
    a={}; a.refs={c.start,c.forward};
    QPointF left=sites[c.start].point;
    const QLineF base(left,sites[c.forward].point);
    a.u=(base.p2()-base.p1())/base.length();
    if(c.sides.value(c.start)==1) left-=right(a.u)*c.width;
    const int assigned=segmentOf(c,key);
    if(!assigned) return QStringLiteral("%1：请指定所属段。").arg(key);
    double lower[2]={0,0};
    double w=c.width;
    for(const auto& t:c.turns) {
        const int b=c.sides[t.first];
        const auto control=sites[t.first];
        const auto n=right(a.u);
        const double s=QPointF::dotProduct(control.point-left,a.u);
        const double angle=qDegreesToRadians(t.degrees);
        const double next=t.nextWidth>0?t.nextWidth:w;
        const double offset=cornerOffset(w,next,angle);
        const double leftS=s+b*offset;
        if(key==t.first) {
            lower[side]=std::max(lower[0],lower[1]+offset)-b*offset;
            if(!t.second.isEmpty() && sites[t.second].confirmed) {
                const auto other=sites[t.second].point;
                const double along=QPointF::dotProduct(other-left,a.u);
                if(!(QLineF(other,left+along*a.u+(1-b)*w*n).length()<1e-6))
                    return QStringLiteral("对侧交点不在本段边线上，请重新核对。");
                a.origin=left+(along+(1-2*b)*offset)*a.u+b*w*n;
                if(QPointF::dotProduct(a.origin-left,a.u)<lower[side]-1e-6) return QStringLiteral("对侧段长不足，请核对交点。");
                a.fixed=true; a.refs<<t.second; return {};
            }
            break;
        }
        if(key!=t.second && assigned==a.segment) {
            if(control.confirmed) {
                a.maximum=leftS-side*offset;
                a.refs<<t.first;
            }
            break;
        }
        const auto l=left+leftS*a.u;
        const auto r=l+w*n-offset*a.u;
        if(!control.confirmed || leftS<lower[0]-1e-6 || leftS-offset<lower[1]-1e-6 ||
           !(QLineF(control.point,b?r:l).length()<1e-6))
            return QStringLiteral("%1：请先沿前段测量并确认交点，检查转角与段长。").arg(t.first);
        a.refs<<t.first;
        if(!t.second.isEmpty()) {
            if(key==t.second) { a.origin=b?l:r; a.fixed=true; return {}; }
            if(c.segments.isEmpty() && key.right(6)<t.second.right(6)) return QStringLiteral("请先完成连续的两侧交点 %1、%2，核对站号。").arg(t.first,t.second);
            const auto other=sites[t.second];
            if(!other.confirmed || !(QLineF(other.point,b?l:r).length()<1e-6))
                return QStringLiteral("%1：请先测量对侧交点并确认宽度、角度。").arg(t.second);
            a.refs<<t.second;
        }
        a.u=std::cos(angle)*a.u+std::sin(angle)*n;
        left=l;
        w=next;
        lower[1]=QPointF::dotProduct(r-l,a.u);
        ++a.segment;
    }
    a.origin=left+side*w*right(a.u);
    a.minimum=lower[side];
    return {};
}
inline QString solve(const Axis& a,const QString& key,QPointF raw,double height,const QJsonArray& obs,
                     const QJsonArray& accepted,double limit,QPointF& point) {
    QMap<QString,tunnel_network::Station> stations;
    stations[key]={a.project(raw),a.u,height,false};
    QVector<tunnel_network::Range> ranges;
    for(const auto entry:obs) {
        const auto o=entry.toObject();
        if(!accepted.contains(o["round"])) continue;
        const auto ref=o["station"].toString();
        if(ref.isEmpty() || ref==key || !o["distance_m"].isDouble() || !o["anchor_z_m"].isDouble() ||
           !o["anchor_x_m"].isDouble() || !o["anchor_y_m"].isDouble()) return QStringLiteral("参考数据无效，请复测。");
        stations[ref]={{o["anchor_x_m"].toDouble(),o["anchor_y_m"].toDouble()},{},o["anchor_z_m"].toDouble(),true};
        ranges.append({key,ref,o["distance_m"].toDouble()});
    }
    if(stations.size()<4) return QStringLiteral("有效参考站不足 3 台，请复测。");
    if(a.fixed) point=a.origin;
    else {
        const auto r=tunnel_network::optimize(stations,ranges,limit).value(key);
        if(!r.accepted) return r.reason.isEmpty()?QStringLiteral("强制沿线定位失败，请复测。"):r.reason;
        point=r.position;
        // Check the other branch from each reference's reflected seed.
        for(auto it=stations.cbegin();it!=stations.cend();++it) {
            if(!it->fixed) continue;
            auto trial=stations;
            trial[key].original=2*a.project(it->original)-point;
            const auto alt=tunnel_network::optimize(trial,ranges,limit).value(key);
            if(alt.accepted && a.contains(alt.position) && QLineF(alt.position,point).length()>0.05 && alt.after<=r.after+0.01)
                return QStringLiteral("沿线存在多解，请增加纵向分散的参考站后复测。");
        }
    }
    if(!a.contains(point)) return QStringLiteral("定位超出本段范围，请核对推进方向和交点。");
    double squared=0;
    for(const auto& edge:ranges) {
        const auto ref=stations.value(edge.reference);
        const auto d=point-ref.original;
        const double e=std::hypot(d.x(),d.y(),height-ref.height)-edge.distance;
        squared+=e*e;
    }
    return std::sqrt(squared/ranges.size())<=limit ? QString() : QStringLiteral("交点测距残差超限，请复测。");
}
} // namespace tunnel_forced
