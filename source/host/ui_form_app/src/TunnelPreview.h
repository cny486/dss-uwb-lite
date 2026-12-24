#pragma once
#include "TunnelInference.h"
#include <QWidget>
#include <QPainter>
#include <QPainterPath>
#include <QSet>

namespace tunnel_forced {
class Preview final : public QWidget {
public:
    Config model;
    Sites measured;
    int activeSegment=1;
    QString error;
    Preview() { setMinimumSize(320,280); setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Expanding); }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        const QColor ink("#16324b"), muted("#506981"), blue("#2866cc"), teal("#008278"), amber("#bb5109");
        p.fillRect(rect(),QColor("#f3f8fc"));
        auto fontAt=[&](int px,bool bold=false){auto f=font();f.setPixelSize(px);f.setBold(bold);p.setFont(f);};
        fontAt(18,true); p.setPen(ink); p.drawText(18,31,tr("隧道预览"));
        fontAt(13); p.setPen(muted);
        double currentWidth=model.width;
        for(int i=0;i<model.turns.size() && i<activeSegment-1;++i)
            if(model.turns[i].nextWidth>0)currentWidth=model.turns[i].nextWidth;
        p.drawText(QRect(10,10,width()-28,30),Qt::AlignRight|Qt::AlignVCenter,
                   activeSegment==0 ? tr("共 %1 段").arg(model.turns.size()+1) : tr("第 %1 / %2 段   ·   宽 %3 m").arg(activeSegment).arg(model.turns.size()+1).arg(currentWidth));
        if(!error.isEmpty()) {p.drawText(rect().adjusted(24,50,-24,-36),Qt::AlignCenter|Qt::TextWordWrap,error);return;}
        const QRectF area(0,55,width(),height()-140);
        p.setPen(QColor("#dce8f1"));
        for(int x=10;x<width();x+=18) for(int y=60;y<area.bottom();y+=18) p.drawPoint(x,y);
        struct Dot {QPointF pt,normal; QString id; QColor color;};
        QVector<Dot> dots;
        QVector<QPointF> edge[2];
        QVector<QPair<QPointF,QPointF>> arrows;
        QSet<QString> corners;
        for(const auto& t:model.turns){corners.insert(t.first);corners.insert(t.second);}
        QStringList ordered,freeIds; int missing=0;
        for(auto i=model.sides.begin();i!=model.sides.end();++i) {
            if(i.key()==model.start || i.key()==model.forward) continue;
            if(i.value()==FreeStation){freeIds<<i.key().right(6);continue;}
            if(i.value()!=0 && i.value()!=1) ++missing;
            else if(!corners.contains(i.key())) ordered<<i.key();
        }
        std::sort(ordered.begin(),ordered.end(),[&](const QString& a,const QString& b){return segmentOf(model,a)!=segmentOf(model,b)?segmentOf(model,a)<segmentOf(model,b):a.right(6)<b.right(6);});
        double w=model.width;
        QPointF u(1,0),n(0,1),mid(0,0);
        edge[0]<<mid-n*w/2;edge[1]<<mid+n*w/2;
        int k=0;
        for(int j=0;j<=model.turns.size();++j){
            const bool bend=j<model.turns.size();
            const auto t=bend?model.turns[j]:Corner{};
            const double next=t.nextWidth>0?t.nextWidth:w;
            const double a=qDegreesToRadians(t.degrees), shift=bend?cornerOffset(w,next,a)/2:0;
            QStringList ids[2];
            if(!j) ids[model.sides.value(model.start)==1?1:0]<<model.start<<model.forward;
            while(k<ordered.size() && segmentOf(model,ordered[k])==j+1) {
                const auto id=ordered[k++]; ids[model.sides[id]]<<id;
            }
            const double span=std::max(12.,(std::max(ids[0].size(),ids[1].size())+1)*5.)+std::abs(shift)+QLineF(edge[0].last(),mid-n*w/2).length();
            const auto end=mid+u*span;
            arrows.append({mid+u*(span*0.54),u});
            for(int b=0;b<2;++b){
                const auto start=edge[b].last(),stop=end+(b?1:-1)*(n*w/2-u*shift);
                edge[b]<<stop;
                for(int i=0;i<ids[b].size();++i){
                    const auto id=ids[b][i];
                    const double f=(i+1.)/(ids[b].size()+1.);
                    dots.append({start+(stop-start)*f,b?n:-n,id,(id==model.start||id==model.forward)?ink:(b?teal:blue)});
                }
                if(bend){
                    const auto id=model.sides[t.first]==b?t.first:t.second;
                    if(!id.isEmpty()) dots.append({stop,b?n:-n,id,amber});
                }
            }
            mid=end;u=std::cos(a)*u+std::sin(a)*n;n={-u.y(),u.x()};w=next;
        }
        // Use real chainages when every bend has an observed control.
        bool overlay=!measured.isEmpty() && measured.contains(model.start) && measured.contains(model.forward);
        for(const auto& t:model.turns)overlay=overlay && measured.contains(t.first);
        QMap<QString,QPointF> original;
        if(overlay){
            const auto screen=[](QPointF pt){return QPointF(pt.x(),-pt.y());};
            const auto base=measured[model.start].point;
            const auto d=measured[model.forward].point-base;
            const auto unit=d/std::hypot(d.x(),d.y());
            Corridor line{base-model.sides.value(model.start)*model.width*right(unit),unit,model.width};
            edge[0].clear();edge[1].clear();dots.clear();arrows.clear();
            for(int b=0;b<2;++b)edge[b]<<screen(line.at(b,0));
            for(auto it=measured.begin();it!=measured.end();++it){
                if(it->initial)dots.append({screen(it->point),QPointF(0,-1),it.key(),ink});
                else original[it.key()]=screen(it->point);
            }
            for(int j=0;j<=model.turns.size();++j){
                const bool bend=j<model.turns.size();
                const auto t=bend?model.turns[j]:Corner{};
                const double next=t.nextWidth>0?t.nextWidth:line.w;
                const double a=qDegreesToRadians(t.degrees);
                const double shift=bend?cornerOffset(line.w,next,a):0;
                double x=bend?line.along(measured[t.first].point)+model.sides.value(t.first)*shift:
                    std::max(line.lo[0],line.lo[1])+line.w;
                for(auto i=measured.begin();i!=measured.end();++i){
                    const auto id=i.key();
                    const int b=model.sides.value(id,-1);
                    if(i->initial){
                        if(!j && !bend)x=std::max(x,line.along(i->point));
                        continue;
                    }
                    if(segmentOf(model,id)!=j+1 || b<0 || b>1)continue;
                    double s=std::max(line.lo[b],line.along(i->point));
                    if(bend)s=corners.contains(id)?x-b*shift:std::min(s,x-b*shift);
                    else x=std::max(x,s);
                    dots.append({screen(line.at(b,s)),screen((2*b-1)*right(line.u)),id,corners.contains(id)?amber:(b?teal:blue)});
                }
                for(int b=0;b<2;++b)edge[b]<<screen(line.at(b,x-b*shift));
                const auto mid=(edge[0][j]+edge[1][j]+edge[0][j+1]+edge[1][j+1])/4;
                arrows.append({mid,screen(line.u)});
                if(bend)line=line.turn(x,a,next);
            }
        }
        QPolygonF poly(edge[0]);for(auto it=edge[1].crbegin();it!=edge[1].crend();++it)poly<<*it;
        QPolygonF bounds=poly;
        for(auto point:original)bounds<<point;
        for(auto dot:dots)bounds<<dot.pt;
        const auto box=bounds.boundingRect();
        const double scale=std::min((area.width()-136)/box.width(),(area.height()-84)/box.height());
        auto map=[&](QPointF pt){return area.center()+(pt-box.center())*scale;};
        for(auto& v:poly)v=map(v);
        p.setBrush(QColor("#dcebf6"));p.setPen(Qt::NoPen);p.drawPolygon(poly);
        for(int b=0;b<2;++b){
            for(int i=1;i<edge[b].size();++i){
                QColor stroke=b?teal:blue;
                if(activeSegment && i!=activeSegment)stroke.setAlpha(110);
                p.setPen(QPen(stroke,!activeSegment || i==activeSegment?4:2));
                p.drawLine(map(edge[b][i-1]),map(edge[b][i]));
            }
        }
        auto center=[&](int i){return map((edge[0][i]+edge[1][i])/2);};
        for(int i=0;i<arrows.size();++i){
            p.setPen(QPen(QColor("#7392ad"),1.3,Qt::DashLine));p.drawLine(center(i),center(i+1));
            auto [pt,d]=arrows[i];const auto v=map(pt);QPointF normal(-d.y(),d.x());
            p.setBrush(ink);p.setPen(Qt::NoPen);p.drawPolygon(QPolygonF{v+d*8,v-d*6+normal*5,v-d*6-normal*5});
        }
        if(overlay){
            p.setPen(QPen(QColor("#75869a"),1.4,Qt::DashLine));
            for(const auto& dot:dots)if(original.contains(dot.id))p.drawLine(map(original[dot.id]),map(dot.pt));
            p.setBrush(Qt::NoBrush);
            for(auto i=original.begin();i!=original.end();++i){
                const auto pt=map(i.value());
                const bool pending=model.sides.value(i.key(),-1)<0;
                p.setPen(QPen(pending?amber:QColor("#77869a"),1.7));
                p.drawEllipse(pt,9,9);
                if(pending)p.drawText(pt+QPointF(10,-6),i.key().right(6));
            }
        }
        fontAt(12,true); QVector<QRectF> labels; int hidden=0;
        for(const auto& dot:dots){
            auto pt=map(dot.pt);p.setPen(QPen(Qt::white,2));p.setBrush(dot.color);p.drawEllipse(pt,6,6);
            const QString text=dot.id.right(6);
            const double half=p.fontMetrics().horizontalAdvance(text)/2.+5;
            bool drawn=false;
            for(int row=0;row<4 && !drawn;++row){
                QRectF r(0,0,half*2,20);r.moveCenter(pt+dot.normal*(20+std::abs(dot.normal.x())*(half-6)+row*22));
                if(!area.contains(r) || std::any_of(labels.begin(),labels.end(),[&](auto old){return old.intersects(r);})) continue;
                labels<<r;p.setPen(Qt::NoPen);p.setBrush(QColor(255,255,255,240));p.drawRoundedRect(r,4,4);p.setPen(dot.color);p.drawText(r,Qt::AlignCenter,text);drawn=true;
            }
            if(!drawn) ++hidden;
        }
        fontAt(12);int x=16;
        auto legend=[&](QColor color,QString s){p.setPen(color);p.drawText(x,height()-61,"● "+s);x+=p.fontMetrics().horizontalAdvance(s)+32;};
        legend(ink,tr("初始站"));legend(blue,tr("左侧"));legend(teal,tr("右侧"));legend(amber,tr("交点"));
        p.setPen(muted);QStringList notes;
        for(const auto& t:model.turns) notes<<(t.degrees>0?tr("右转 "):tr("左转 "))+QString::number(std::abs(t.degrees))+"°"+(t.nextWidth>0?tr(" → %1 m").arg(t.nextWidth):QString());
        if(!freeIds.isEmpty()) notes<<tr("自由站：")+freeIds.join("、");
        if(missing)notes<<tr("%1 台待指定").arg(missing);
        if(hidden)notes<<tr("%1 个标签已隐藏").arg(hidden);
        p.drawText(16,height()-38,p.fontMetrics().elidedText(notes.isEmpty()?tr("直线推进"):notes.join("  ·  "),Qt::ElideRight,width()-30));
        p.drawText(16,height()-15,overlay?tr("空心圈为自由定位，虚线连接预计约束位置。仅显示本批有效点。"):tr("段内按站号示意排列，位置与段长非实测。"));
    }
};
}
