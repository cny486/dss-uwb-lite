#pragma once
#include "TunnelForced.h"
#include <algorithm>

namespace tunnel_forced {
struct Suggestion {
    Config config;
    Sites points;
    QSet<QString> review;
    QString message;
};
inline bool usable(const Site& s){
    return s.valid && s.confirmed && std::isfinite(s.point.x()) && std::isfinite(s.point.y());
}
inline double dot(QPointF a,QPointF b){return QPointF::dotProduct(a,b);}
struct Corridor {
    QPointF left,u;
    double w;
    // Right and left walls generally start at different stations after a turn.
    double lo[2]={0,0};
    double along(QPointF p)const{return dot(p-left,u);}
    double across(QPointF p)const{return dot(p-left,right(u));}
    QPointF at(int b,double s)const{return left+s*u+b*w*right(u);}
    double tolerance()const{return std::clamp(.26*w,.08,.65);}
    int wall(QPointF p)const{
        const double y=across(p);
        const int b=y>w/2;
        return std::abs(y-b*w)<=std::min(.38*w,tolerance()) && along(p)>=lo[b]-tolerance()?b:-1;
    }
    Corridor turn(double x,double angle,double width)const{
        const auto v=u*std::cos(angle)+right(u)*std::sin(angle);
        const auto l=at(0,x),r=at(1,x-cornerOffset(w,width,angle));
        return {l,v,width,{0,dot(r-l,v)}};
    }
};
inline bool entrance(const Sites& initial,const Sites& targets,Config& c){
    for(auto it=initial.begin();it!=initial.end();++it)if(QLineF({},it->point).length()<.001){
        if(!c.start.isEmpty())return false;
        c.start=it.key();
    }
    if(c.start.isEmpty())return false;
    const auto origin=initial[c.start].point;
    double best=-1e9;
    for(auto it=initial.begin();it!=initial.end();++it){
        const auto d=it->point-origin;
        const double len=std::hypot(d.x(),d.y());
        if(len<.001)continue;
        const auto u=d/len;
        QVector<double> widths;
        bool reversed=false;
        for(auto a:initial){
            const auto y=dot(a.point-origin,right(u));
            if(y<-.05 || dot(a.point-origin,u)<-.15)reversed=true;
            if(y>.05)widths<<y;
        }
        if(reversed)continue;
        const bool fallback=widths.isEmpty();
        if(fallback)for(auto a:targets){
            const auto y=dot(a.point-origin,right(u));
            if(y>.25)widths<<y;
        }
        if(widths.isEmpty() || (fallback && widths.size()<2))continue;
        std::sort(widths.begin(),widths.end());
        const int m=widths.size()/2;
        const double width=(widths[m]+widths[(widths.size()-1)/2])/2;
        if(width>500)continue;
        Corridor line{origin,u,width};
        double score=0;
        for(auto a:initial)score+=line.wall(a.point)<0?-20:4;
        for(auto a:targets)score+=line.wall(a.point)>=0?1:0;
        if(score>best){
            best=score;c.width=width;c.forward=it.key();
        }
    }
    if(c.forward.isEmpty())return false;
    c.sides[c.start]=c.sides[c.forward]=0;
    return true;
}
struct Bend {
    QString key[2];
    double x=0,angle=0,width=0,score=0;
    bool found()const{return !key[0].isEmpty() || !key[1].isEmpty();}
};
// Fit a new pair of rays through an observed corner. Compare the support gained
// off the old walls against stations that would be lost by ending them here.
inline Bend nextBend(const Corridor& line,const Sites& remaining,double minimum){
    Bend best;
    QStringList walls[2],outside;
    for(auto i=remaining.begin();i!=remaining.end();++i){
        const int b=line.wall(i->point);
        if(b<0)outside<<i.key();else walls[b]<<i.key();
    }
    if(outside.size()<2)return best;
    for(int b=0;b<2;++b){
        std::sort(walls[b].begin(),walls[b].end(),[&](const auto& a,const auto& z){
            return line.along(remaining[a].point)>line.along(remaining[z].point);
        });
        // Limit hypotheses on long straight deployments.
        for(const auto& id:walls[b].mid(0,8)){
            const double s=line.along(remaining[id].point);
            const auto at=line.at(b,s);
            if(s<line.lo[b]+.15)continue;
            for(const auto& far:outside){
                const auto ray=remaining[far].point-at;
                const double angle=std::atan2(dot(ray,right(line.u)),dot(ray,line.u));
                const double deg=std::abs(qRadiansToDegrees(angle));
                if(deg<12 || deg>155)continue;
                QVector<double> options{line.w};
                for(const auto& other:walls[1-b]){
                    const double offset=(1-2*b)*(s-line.along(remaining[other].point));
                    const double w=line.w*std::cos(angle)+offset*std::sin(angle);
                    if(w>=.25*line.w && w<=4*line.w && w<=500 && std::abs(w-line.w)>.025)options<<w;
                }
                for(double width:options){
                    const double shift=cornerOffset(line.w,width,angle);
                    const double x=s+b*shift;
                    if(x<minimum-.05 || x-shift<line.lo[1] || x<line.lo[0])continue;
                    auto next=line.turn(x,angle,width);
                    Bend fit;
                    fit.x=x;fit.angle=angle;fit.width=width;fit.key[b]=id;
                    double closest=line.tolerance();
                    for(const auto& other:walls[1-b]){
                        const double dist=std::abs(line.along(remaining[other].point)-(x-(1-b)*shift));
                        if(dist<closest){closest=dist;fit.key[1-b]=other;}
                    }
                    const bool pair=!fit.key[1-b].isEmpty();
                    double span=0;
                    int support[2]={0,0};
                    fit.score=(pair?1.1-closest/line.tolerance():0)-.3*std::abs(std::log(width/line.w));
                    for(auto i=remaining.begin();i!=remaining.end();++i){
                        if(i.key()==fit.key[0] || i.key()==fit.key[1])continue;
                        const auto pt=i->point;
                        const int prior=line.wall(pt);
                        if(prior>=0 && line.along(pt)<=x-prior*shift+line.tolerance())continue;
                        const int side=next.wall(pt);
                        if(side<0){if(prior>=0)fit.score-=1.5;continue;}
                        const auto reach=next.along(pt)-next.lo[side];
                        if(reach<.15)continue;
                        if(prior<0){
                            ++support[side];
                            span=std::max(span,reach);
                            fit.score+=1.-.6*std::abs(next.across(pt)-side*width)/next.tolerance();
                        }
                    }
                    if(span<std::max(.4,.55*width) || support[0]+support[1]<2)continue;
                    if(support[0] && support[1])fit.score+=.6;
                    else if(!pair || support[0]+support[1]<3)continue;
                    if(fit.score>std::max(1.6,best.score))best=fit;
                }
            }
        }
    }
    return best;
}
inline Suggestion infer(const Sites& sites){
    Suggestion result;
    Sites initial,remaining;
    for(auto i=sites.begin();i!=sites.end();++i)if(usable(*i)){
        (i->initial?initial:remaining).insert(i.key(),*i);
        result.points.insert(i.key(),*i);
    }
    auto& c=result.config;
    if(remaining.isEmpty() || !entrance(initial,remaining,c)){
        result.message=remaining.isEmpty()?QStringLiteral("暂无可用的自由推进结果，请先完成并应用自由模式的全部重新推进。"):
            QStringLiteral("无法确定原点、同侧前方站或段宽，请核对初始站坐标。");
        c={};return result;
    }
    const auto origin=initial[c.start].point;
    const auto axis=initial[c.forward].point-origin;
    Corridor line{origin,axis/std::hypot(axis.x(),axis.y()),c.width};
    double minimum=0;
    bool opposite=false;
    for(auto a:initial){
        minimum=std::max(minimum,line.along(a.point));
        if(line.wall(a.point)==1)opposite=true;
    }
    if(!opposite)result.message=QStringLiteral("首段宽度由推进站估算，请核对。");
    while(!remaining.isEmpty()){
        const auto bend=nextBend(line,remaining,minimum);
        const double offset=bend.found()?cornerOffset(line.w,bend.width,bend.angle):0;
        const int segment=c.turns.size()+1;
        for(auto it=remaining.begin();it!=remaining.end();){
            const auto p=it->point;
            const int b=line.wall(p);
            if(b<0 || (bend.found() && line.along(p)>bend.x-b*offset+line.tolerance())){++it;continue;}
            c.sides[it.key()]=b;c.segments[it.key()]=segment;
            if(std::abs(line.across(p)-b*line.w)>.55*line.tolerance())result.review.insert(it.key());
            it=remaining.erase(it);
        }
        if(!bend.found())break;
        QString a=bend.key[0],b=bend.key[1];
        if(a.isEmpty())std::swap(a,b);
        result.review.insert(a);
        if(!b.isEmpty())result.review.insert(b);
        c.turns.append({a,b,qRadiansToDegrees(bend.angle),bend.width});
        line=line.turn(bend.x,bend.angle,bend.width);
        minimum=0;
    }
    for(auto it=remaining.begin();it!=remaining.end();++it)result.review.insert(it.key());
    if(!remaining.isEmpty())result.message+=QStringLiteral("有点偏离两侧，请核对分段或手动指定交点。");
    return result;
}
}
