#include "RangeJoint.h"
#include <Eigen/Dense>
#include <QLineF>

namespace range_joint {
namespace {
using V=Eigen::VectorXd;
using M=Eigen::MatrixXd;
struct Problem {
    const Input& in;
    QStringList order;
    QMap<QString,int> columns;
    QMap<QString,QPointF> direction;
    tunnel_route::Decisions route;
    QSet<QString> seconds;
    int n=0;
    QVector<double> weights;
    QString prepare(){
        tunnel_network::Measurement measurement;
        measurement.forced=in.forced;
        tunnel_forced::Sites sites;
        tunnel_route::Samples samples;
        for(auto it=in.points.begin();it!=in.points.end();++it){
            auto id=it.key();bool fixed=in.controls.contains(id);
            sites[id]={it.value(),fixed,true,true};
            samples[id]={it.value(),in.sides.value(id,-1),fixed,true};
            if(!fixed)order<<id;
        }
        if(order.isEmpty() || in.edges.isEmpty() || in.knots.empty())return "缺少推进站、标定点或有效原始测距";
        if(in.forced.enabled){
            auto why=tunnel_forced::validate(in.forced,sites);
            if(!why.isEmpty())return why;
            measurement.orderForced(order);
            for(auto t:in.forced.turns)if(!t.second.isEmpty())seconds.insert(t.second);
        } else if(in.route.lineEnabled || in.route.widthEnabled)
            route=tunnel_route::analyze(in.route,in.section,samples);
        QSet<QString> connected=in.controls;
        QMap<QPair<QString,QString>,int> count;
        QMap<QString,QSet<QString>> adjacent;
        for(auto e:in.edges){
            if(!sites.contains(e.a)||!sites.contains(e.b)||e.a==e.b||!(e.raw>0&&e.raw<=1000))return "测距端点或原始距离无效";
            adjacent[e.a].insert(e.b);adjacent[e.b].insert(e.a);
            ++count[std::minmax(e.a,e.b)];
        }
        for(auto e:in.edges) weights<<1/std::sqrt(double(count.value(std::minmax(e.a,e.b))));
        // Require an unambiguous propagation from the controls. Repetitions
        // on one link cannot replace independent geometry.
        for(int pass=0;pass<order.size();++pass){
            int before=connected.size();
            for(auto id:order){
                if(connected.contains(id)) continue;
                auto refs=adjacent.value(id);refs.intersect(connected);
                if(refs.size()<3) continue;
                auto first=in.points[*refs.begin()];
                bool triangle=false;
                for(auto a:refs)for(auto b:refs){
                    auto x=in.points[a]-first,y=in.points[b]-first;
                    if(std::abs(x.x()*y.y()-y.x()*x.y())>1e-4)triangle=true;
                }
                if(triangle || (in.forced.enabled && !tunnel_forced::isFree(in.forced,id)))connected.insert(id);
            }
            if(connected.size()==before)break;
        }
        for(auto id:order){
            if(!connected.contains(id))return id.right(6)+" 缺少与固定站相连的可靠交叉测距，存在断网或镜像风险";
            if(seconds.contains(id)) continue;
            if(in.forced.enabled && !tunnel_forced::isFree(in.forced,id)){
                tunnel_forced::Axis axis;
                auto why=tunnel_forced::axisFor(in.forced,sites,id,axis);
                if(!why.isEmpty())return why;
                if(!axis.contains(in.points[id]))return id.right(6)+" 已偏离当前强制分段，请重新测距";
                direction[id]=axis.u;
            } else if(route.contains(id) && route[id].canSnap(in.route)){
                const auto& d=route[id];
                direction[id]=d.section.walls[d.side].tangent;
            }
            columns[id]=n;
            n+=direction.contains(id)?1:2;
        }
        return {};
    }

    bool place(const V& x,Points& p,bool check)const{
        p=in.points;
        tunnel_forced::Sites sites;
        if(in.forced.enabled)for(auto i=p.begin();i!=p.end();++i){
            bool fixed=in.controls.contains(i.key());
            sites[i.key()]={i.value(),fixed,fixed,true};
        }
        for(auto id:order){
            int j=columns.value(id);
            if(in.forced.enabled && !tunnel_forced::isFree(in.forced,id)){
                tunnel_forced::Axis axis;
                if(!tunnel_forced::axisFor(in.forced,sites,id,axis).isEmpty())return false;
                p[id]=axis.project(in.points[id]+(seconds.contains(id)?QPointF():axis.u*x(j)));
                sites[id]={p[id],false,true,true};
            } else if(direction.contains(id)){
                auto d=route.value(id);
                p[id]=d.section.project(d.side,in.points[id])+direction[id]*x(j);
            } else p[id]+=QPointF(x(j),x(j+1));
        }
        if(check && in.forced.enabled)for(auto id:order){
            if(tunnel_forced::isFree(in.forced,id))continue;
            tunnel_forced::Axis axis;
            if(!tunnel_forced::axisFor(in.forced,sites,id,axis).isEmpty() || !axis.contains(p[id]))return false;
        }
        return true;
    }

    Fit fit(Model m,bool va,bool vb,int start)const{
        Fit out;
        auto fail=[&](QString msg){out.issue=msg;return out;};
        const int ia=va?n:-1,ib=vb?n+int(va):-1,dim=n+int(va)+int(vb);
        const int ne=in.edges.size(),nc=in.knots.size();
        V x=V::Zero(dim);
        if(va)x(ia)=start<0?m.loA:start>0?m.hiA:m.a;
        if(vb)x(ib)=start<0?m.hiB:start>0?m.loB:m.b;
        for(int j=0;j<n;++j)x(j)=start*.012*(j%2?-1:1);
        auto eval=[&](const V& v,V& r,bool check){
            Points p;
            if(!place(v,p,check))return false;
            Model f=m;
            if(va)f.a=v(ia);
            if(vb)f.b=v(ib);
            r.resize(ne+nc+route.size()+2);
            int i=0;
            auto robust=[](double y){
                constexpr double cut=.08;
                return std::abs(y)<=cut?y:std::copysign(std::sqrt(cut*(2*std::abs(y)-cut)),y);
            };
            for(const auto& e:in.edges){
                auto diff=p[e.a]-p[e.b];
                double dz=in.heights[e.a]-in.heights[e.b],d=e.raw+f.correction(in.knots,e.raw);
                if(!(d>std::abs(dz) && d<=1000))return false;
                double err=std::hypot(diff.x(),diff.y(),dz)-d;
                r(i)=weights[i]*robust(err);++i;
            }
            for(auto [raw,c]:in.knots) r(i++)=robust(f.correction(in.knots,raw)-c);
            for(auto it=route.begin();it!=route.end();++it)
                r(i++)=std::sqrt(std::max(0.,it->band.weight))*it->band.excess(p[it.key()]);
            r(i++)=va?.01*(f.a-m.a0)/(m.hiA-m.loA):0;
            r(i++)=vb?.01*(f.b-m.b0)/(m.hiB-m.loB):0;
            return r.allFinite();
        };
        V r;
        if(!eval(x,r,true)){
            x.head(n).setZero();
            if(!eval(x,r,true))return fail("初始几何或修正距离无效");
        }
        double lambda=.001;
        bool converged=false;
        for(int iter=0;iter<65;++iter){
            M jac(r.size(),dim);
            for(int j=0;j<dim;++j){
                V trial=x,z;
                double h=j==ia?1e-7:1e-5;
                trial(j)+=h;
                if(!eval(trial,z,false))return fail("几何约束退化");
                jac.col(j)=(z-r)/h;
            }
            // Test measured links alone, before adding priors and damping.
            M data=jac.topRows(ne);
            for(int j=0;j<dim;++j){
                double norm=data.col(j).norm();
                if(norm<1e-8)return fail("有效距离跨度或参考站不足");
                data.col(j)/=norm;
            }
            auto qr=data.colPivHouseholderQr();qr.setThreshold(1e-4);
            if(qr.rank()!=dim)return fail("坐标与补偿参数无法独立确定");
            M normal=jac.transpose()*jac;
            normal.diagonal().array()+=lambda*(1+normal.diagonal().array());
            V step=normal.ldlt().solve(-jac.transpose()*r);
            if(!step.allFinite())return fail("求解失败");
            V next=x+step;
            if(va)next(ia)=std::clamp(next(ia),m.loA,m.hiA);
            if(vb)next(ib)=std::clamp(next(ib),m.loB,m.hiB);
            if((next-x).norm()<1e-7 && lambda<1e4){converged=true;break;}
            V z;
            if(eval(next,z,true) && z.squaredNorm()<r.squaredNorm()){
                double delta=r.squaredNorm()-z.squaredNorm();
                x=next;r=z;lambda=std::max(1e-9,lambda*.35);
                if(delta<1e-12){converged=true;break;}
            }else lambda*=5;
        }
        if(!converged || !place(x,out.points,true))return fail("未稳定收敛或超出隧道几何范围");
        if(va)m.a=x(ia);
        if(vb)m.b=x(ib);
        out.model=m;out.cost=r.squaredNorm();
        QMap<QString,double> sq;
        QMap<QString,int> counts;
        for(auto e:in.edges){
            auto dp=out.points[e.a]-out.points[e.b];
            double err=std::hypot(dp.x(),dp.y(),in.heights[e.a]-in.heights[e.b])-e.raw-m.correction(in.knots,e.raw);
            out.errors<<err;
            out.maximum=std::max(out.maximum,std::abs(err));
            out.rms+=err*err;
            for(auto id:{e.a,e.b}){sq[id]+=err*err;counts[id]++;}
        }
        out.rms=std::sqrt(out.rms/ne);
        for(auto [d,c]:in.knots)out.cal+=std::pow(m.correction(in.knots,d)-c,2);
        out.cal=std::sqrt(out.cal/nc);
        for(auto id:order){
            if(std::sqrt(sq[id]/counts[id])>in.limit)return fail(id.right(6)+" 残差超限");
            if(route.contains(id)){
                auto d=route.value(id);
                if(d.band.weight>0 && std::abs(d.band.excess(out.points[id]))>std::abs(d.band.excess(in.points[id]))+1e-5)
                    return fail(id.right(6)+" 宽度偏差增大");
            }
        }
        if((va && std::min(m.hiA-m.a,m.a-m.loA)<1e-7) || (vb && std::min(m.hiB-m.b,m.b-m.loB)<1e-7))
            out.note="参数达到边界，请核查";
        return out;
    }
    Fit stable(Model m,bool va,bool vb)const{
        auto best=fit(m,va,vb,0);
        if(!best.ok())return best;
        for(int start:{-1,1}){
            auto other=fit(m,va,vb,start);
            bool unstable=!other.ok() || std::abs(best.model.a-other.model.a)>1e-5 || std::abs(best.model.b-other.model.b)>.001;
            for(auto id:order) unstable|=QLineF(best.points[id],other.points.value(id)).length()>.01;
            if(unstable){best.issue="多初值结果不一致或未收敛，存在多解风险";break;}
        }
        return best;
    }
};
}
Comparison solve(const Input& in){
    Problem p{in};Comparison result;
    auto issue=p.prepare();
    if(!issue.isEmpty()){result.fixed.issue=issue;return result;}
    auto m=in.model;
    if(m.varyA)m.a=m.a0;
    if(m.varyB)m.b=m.b0;
    result.fixed=p.stable(m,false,false);
    if(!result.fixed.ok()) return result;
    bool a=m.mode && m.varyA && m.hiA>m.loA;
    bool b=m.mode && m.varyB && m.hiB>m.loB;
    if(!a && !b){result.joint.issue="参数固定，仅优化坐标";return result;}
    if(in.knots.size()<3){result.joint.issue="标定点少于三个，仅优化坐标";return result;}
    result.joint=p.stable(m,a,b);
    if(!result.joint.ok() && a && b){
        auto why=result.joint.issue;
        result.joint=p.stable(m,false,true);
        result.joint.note=why+"，已锁定 A。"+result.joint.note;
    }
    if(result.joint.ok() && result.joint.cal>result.fixed.cal+.02)
        result.joint.issue="标定 RMSE 增加超过 2 cm，建议复测";
    return result;
}
}
