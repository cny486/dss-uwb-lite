#include "TunnelNetwork.h"
#include <Eigen/Dense>
#include <QJsonObject>
#include <QSet>
#include <QLineF>
#include <cmath>
#include <algorithm>

namespace tunnel_network {
// New anchors have no coordinates yet. Walk the fixed-width UUID sequence,
// measuring each link once, even if both endpoints are new.
QVector<Pair> firstFixPairs(const QStringList& ordered, const QMap<QString,Station>& known)
{
    QVector<Pair> pairs;
    for (int i=0; i<ordered.size(); ++i) {
        const auto& key=ordered[i];
        if (known.contains(key)) continue;
        int count=0;
        for (int j=i-1; j>=0 && count<4; --j) {
            pairs.append({key,ordered[j]});
            ++count;
        }
        // Known stations can also be ahead of an infill station, or numbered
        // after all new stations. Later new stations schedule their own links.
        for (int j=i+1; j<ordered.size() && count<6; ++j) {
            if (!known.contains(ordered[j])) continue;
            pairs.append({key,ordered[j]});
            ++count;
        }
    }
    return pairs;
}

QVector<Pair> nearbyPairs(const QMap<QString,Station>& stations)
{
    constexpr int neighborCount = 6;
    struct Neighbor {
        QString key;
        double distance, along, across;
    };
    struct EntranceLink {
        double nearestFixed;
        Pair extra;
    };
    QVector<EntranceLink> entrance;
    QVector<Pair> pairs;
    QSet<QPair<QString,QString>> scheduled;
    for (auto it=stations.cbegin(); it!=stations.cend(); ++it) {
        if (it->fixed) continue;
        const auto forward = it->tangent.isNull() ? QPointF(0,1) : it->tangent;
        const QPointF lateral(forward.y(),-forward.x());
        QVector<Neighbor> candidates;
        for (auto peer=stations.cbegin(); peer!=stations.cend(); ++peer) {
            if (peer==it) continue;
            const auto delta=peer->original-it->original;
            candidates.append({peer.key(),std::hypot(delta.x(),delta.y()),
                               QPointF::dotProduct(delta,forward),QPointF::dotProduct(delta,lateral)});
        }
        std::stable_sort(candidates.begin(),candidates.end(),[](const Neighbor& a,const Neighbor& b){
            return a.distance<b.distance;
        });
        if (candidates.isEmpty()) continue;
        // Prefer both directions and lateral coverage, within the local neighborhood.
        const double radius=1.5*candidates.at(std::min<int>(neighborCount,candidates.size())-1).distance;
        QStringList chosen;
        const auto includeNearest=[&](auto matches) {
            for (const auto& candidate:candidates) {
                if (candidate.distance>radius) break;
                if (!matches(candidate)) continue;
                if (!chosen.contains(candidate.key)) chosen.append(candidate.key);
                break;
            }
        };
        includeNearest([](const Neighbor& p){return p.along>0.5;});
        includeNearest([](const Neighbor& p){return p.along< -0.5;});
        includeNearest([](const Neighbor& p){return p.across>0.5;});
        includeNearest([](const Neighbor& p){return p.across< -0.5;});
        for (const auto& p:candidates) {
            if (chosen.size()>=neighborCount) break;
            if (!chosen.contains(p.key)) chosen.append(p.key);
        }
        QVector<QPointF> fixed;
        for (const auto& key:chosen) {
            if (stations[key].fixed) fixed.append(stations[key].original);
            const auto id=qMakePair(std::min(it.key(),key),std::max(it.key(),key));
            if (scheduled.contains(id)) continue;
            scheduled.insert(id);
            pairs.append({it.key(),key});
        }

        // A dense entrance can leave only two fixed references in the six
        // neighbors. Look one local spacing farther for a third direction.
        const auto nearest=std::find_if(candidates.cbegin(),candidates.cend(),
            [&](const Neighbor& n){return stations[n.key].fixed;});
        if (nearest==candidates.cend()) continue;
        entrance.append(EntranceLink{nearest->distance,{it.key(),{}}});
        const auto formsTriangle=[&](QPointF point) {
            for (int i=0;i<fixed.size();++i) {
                const auto a=fixed[i]-point;
                for (int j=0;j<i;++j) {
                    const auto b=fixed[j]-point;
                    const double cross=a.x()*b.y()-a.y()*b.x();
                    const double scale=QPointF::dotProduct(a,a)+QPointF::dotProduct(b,b)
                                      +QPointF::dotProduct(a-b,a-b);
                    if (std::abs(cross)>0.01*scale) return true;
                }
            }
            return false;
        };
        if (fixed.size()<2 || std::any_of(fixed.cbegin(),fixed.cend(),formsTriangle)) continue;
        const double extraRadius=2.0*candidates.at(std::min<int>(neighborCount,candidates.size())-1).distance;
        for (const auto& n:candidates) {
            if (n.distance>extraRadius) break;
            if (chosen.contains(n.key) || !stations[n.key].fixed || !formsTriangle(stations[n.key].original)) continue;
            entrance.last().extra.second=n.key;
            break;
        }
    }
    std::stable_sort(entrance.begin(),entrance.end(),[](const auto& a,const auto& b){
        return a.nearestFixed<b.nearestFixed;
    });
    for (int i=0;i<std::min<int>(2,entrance.size());++i) {
        const auto& pair=entrance[i].extra;
        if (pair.second.isEmpty()) continue;
        const auto id=qMakePair(std::min(pair.first,pair.second),std::max(pair.first,pair.second));
        if (scheduled.contains(id)) continue;
        scheduled.insert(id);
        pairs.append(pair);
    }
    return pairs;
}

namespace {
// A fixed-height adaptation of the 0728 range residual. A wall station has
// one degree of freedom along its recorded line, a free station has two.
struct Variable {
    QString key;
    int column;
    QVector<QPointF> axes;
};

void solveComponent(const QStringList& keys, const QMap<QString,Station>& stations,
                    const QVector<Range>& ranges, double limit, QMap<QString,Result>& results,
                    QJsonArray* iterations, bool accelerate)
{
    QVector<Variable> variables;
    QMap<QString,QPointF> points;
    QSet<QString> anchors;
    int columns = 0;
    for (const auto& key : keys) {
        const auto& station = stations[key];
        QVector<QPointF> axes{{1,0},{0,1}};
        if (!station.tangent.isNull()) axes = {station.tangent};
        variables.append({key,columns,axes});
        columns += axes.size();
        points[key] = station.original;
    }
    for (const auto& edge : ranges) {
        for (const auto& key : {edge.target,edge.reference}) {
            if (stations[key].fixed) {
                anchors.insert(key);
                points[key] = stations[key].original;
            }
        }
    }
    auto reject = [&](const QString& reason) {
        for (const auto& key : keys) results[key].reason = reason;
    };
    if (anchors.isEmpty() || ranges.size()<columns) {reject(QStringLiteral("连接或独立测距不足"));return;}
    QVector<Variable> bands;
    for (const auto& v:variables)
        if (stations[v.key].band.weight>0) bands.append(v);
    const auto residual = [&](const QMap<QString,QPointF>& p) {
        Eigen::VectorXd r(ranges.size()+bands.size());
        for (int i=0;i<ranges.size();++i) {
            const auto& e=ranges[i];
            const auto delta=p[e.target]-p[e.reference];
            r(i)=std::hypot(delta.x(),delta.y(),stations[e.target].height-stations[e.reference].height)-e.distance;
        }
        int row=ranges.size();
        for (const auto& v:bands) {
            const auto& band=stations[v.key].band;
            r(row++)=band.weight*band.excess(p[v.key]);
        }
        return r;
    };
    const auto initial=residual(points);
    Eigen::VectorXd errors=initial;
    QMap<QString,int> byKey;
    for (int i=0;i<variables.size();++i) byKey.insert(variables[i].key,i);
    bool converged=false;
    for (int iteration=0;iteration<150;++iteration) {
        Eigen::MatrixXd j=Eigen::MatrixXd::Zero(errors.size(),columns);
        for (int i=0;i<ranges.size();++i) {
            const auto& e=ranges[i];
            const auto delta=points[e.target]-points[e.reference];
            const double length=errors(i)+e.distance;
            if (length<1e-9) {reject(QStringLiteral("站点重合，几何退化"));return;}
            for (const auto& key : {e.target,e.reference}) {
                if (!byKey.contains(key)) continue;
                const auto& v=variables[byKey[key]];
                const double sign=key==e.target?1:-1;
                for (int k=0;k<v.axes.size();++k)
                    j(i,v.column+k)=sign*QPointF::dotProduct(delta,v.axes[k])/length;
            }
        }
        int row=ranges.size();
        for (const auto& v:bands) {
            const auto& band=stations[v.key].band;
            if (errors(row)!=0)
                for (int k=0;k<v.axes.size();++k)
                    j(row,v.column+k)=band.weight*QPointF::dotProduct(band.gradient,v.axes[k]);
            ++row;
        }
        Eigen::ColPivHouseholderQR<Eigen::MatrixXd> qr(j);
        qr.setThreshold(1e-5);
        if (qr.rank()!=columns) {reject(QStringLiteral("测距网络几何约束不足"));return;}
        const Eigen::VectorXd step=qr.solve(-errors);
        if (!step.allFinite()) break;
        const double maxStep=step.lpNorm<Eigen::Infinity>();
        if (iterations) {
            iterations->append(QJsonObject{{"component",keys.first()},{"iteration",iteration+1},
                {"max_step_m",maxStep},{"rmse_m",std::sqrt(errors.head(ranges.size()).squaredNorm()/ranges.size())},
                {"converged",maxStep<1e-6}});
        }
        if (maxStep<1e-6) {converged=true;break;}
        const auto improve=[&](const Eigen::VectorXd& direction) {
            for (double scale=1;scale>=1.0/1024;scale*=0.5) {
                auto next=points;
                for (const auto& v : variables)
                    for (int k=0;k<v.axes.size();++k) next[v.key]+=scale*direction(v.column+k)*v.axes[k];
                const auto trial=residual(next);
                if (trial.squaredNorm()<errors.squaredNorm()) {
                    points=std::move(next);
                    errors=trial;
                    return true;
                }
            }
            return false;
        };
        // On weak cross-links Gauss-Newton can oscillate near the minimum.
        // After 50 steps try the exact slant-range Hessian. Still check
        // rank and convergence using the original undamped QR step above.
        if (accelerate && iteration>=50) {
            Eigen::MatrixXd hessian=j.transpose()*j;
            for (int i=0;i<ranges.size();++i) {
                const auto& edge=ranges[i];
                const double weight=errors(i)/(errors(i)+edge.distance);
                // d²||p-q|| = (I - u*u') / ||p-q||, restricted to free axes.
                for (const auto& a:{edge.target,edge.reference}) {
                    if (!byKey.contains(a)) continue;
                    const auto& va=variables[byKey[a]];
                    for (const auto& b:{edge.target,edge.reference}) {
                        if (!byKey.contains(b)) continue;
                        const auto& vb=variables[byKey[b]];
                        for (int k=0;k<va.axes.size();++k)
                            for (int l=0;l<vb.axes.size();++l) {
                                const int c=va.column+k,d=vb.column+l;
                                const double dot=QPointF::dotProduct(va.axes[k],vb.axes[l]);
                                hessian(c,d)+=weight*((a==b?dot:-dot)-j(i,c)*j(i,d));
                            }
                    }
                }
            }
            const Eigen::LLT<Eigen::MatrixXd> factor(hessian);
            if (factor.info()==Eigen::Success) {
                const Eigen::VectorXd correction=factor.solve(-j.transpose()*errors);
                if (correction.allFinite() && improve(correction)) continue;
            }
        }
        if (!improve(step)) break;
    }
    if (!converged) {reject(QStringLiteral("联合解未收敛"));return;}
    bool passes=true;
    for (const auto& key : keys) {
        double before=0,after=0;int count=0;
        for (int i=0;i<ranges.size();++i) {
            if (ranges[i].reference!=key && ranges[i].target!=key) continue;
            before+=initial(i)*initial(i);after+=errors(i)*errors(i);++count;
        }
        auto& result=results[key];
        result.position=points[key];
        result.before=std::sqrt(before/count);result.after=std::sqrt(after/count);
        passes=passes && result.after<=limit;
    }
    if (!passes) {reject(QStringLiteral("相连站组的残差超限"));return;}
    for (const auto& key : keys) results[key].accepted=true;
}

// A full-rank Jacobian proves only local rigidity. Two fixed controls can
// still admit a global reflection, and a narrow turn can admit a second
// local minimum. Use the same slant ranges and acceptance gates for both.
void checkOrientation(QStringList keys, const QMap<QString,Station>& stations,
                      const QVector<Range>& ranges, double limit, QMap<QString,Result>& results,
                      QJsonArray& trace)
{
    if (!results.value(keys.first()).accepted) return;
    std::sort(keys.begin(),keys.end());
    QMap<QString,Station> base;
    for (const auto& key:keys) {
        base[key]=stations[key];
        base[key].original=results[key].position;
    }
    QStringList fixed;
    for (const auto& edge:ranges) {
        for (const auto& key:{edge.target,edge.reference}) {
            if (stations[key].fixed && !base.contains(key)) {
                fixed.append(key);
                base[key]=stations[key];
            }
        }
    }
    const auto reflect=[](QPointF p,QPointF a,QPointF b) {
        const QPointF v=b-a;
        return a+2*v*(QPointF::dotProduct(p-a,v)/QPointF::dotProduct(v,v))-(p-a);
    };
    const auto rmse=[&](const QMap<QString,Result>& fit) {
        double sum=0;
        for (const auto& e:ranges) {
            const auto& a=base.value(e.target);
            const auto& b=base.value(e.reference);
            const QPointF delta=(a.fixed?a.original:fit[e.target].position)-
                                (b.fixed?b.original:fit[e.reference].position);
            const double error=std::hypot(delta.x(),delta.y(),a.height-b.height)-e.distance;
            sum+=error*error;
        }
        return std::sqrt(sum/ranges.size());
    };
    // Bound the extra QR work, independent of the length of the tunnel.
    // UUID order only proposes starts. It is never a geometric constraint.
    constexpr double reviewDistance=0.5;
    double best=rmse(results);
    if (keys.size()<=32) {
        for (int cut=keys.size()-1; cut>=2 && cut>=keys.size()-8; --cut) {
            if (!base[keys[cut]].tangent.isNull()) break;
            const auto a=base[keys[cut-2]].original,b=base[keys[cut-1]].original;
            if (QLineF(a,b).length()<0.1) continue;
            auto alternate=base;
            double moved=0;
            for (int i=cut;i<keys.size();++i) {
                auto& p=alternate[keys[i]].original;
                const auto mirror=reflect(p,a,b);
                moved=std::max(moved,QLineF(p,mirror).length());
                p=mirror;
            }
            if (moved<=reviewDistance) continue;
            QMap<QString,Result> trial;
            QJsonArray steps;
            solveComponent(keys,alternate,ranges,limit,trial,&steps,true);
            if (!trial.value(keys.first()).accepted) continue;
            const double score=rmse(trial);
            const double margin=std::max(0.01,0.10*std::min(best,score));
            if (score>best+margin) continue;
            if (score+margin<best) {
                // Only replace the entire component with a materially better
                // accepted solution. Require review for any large change.
                for (const auto& key:keys) {
                    const auto old=results.value(key);
                    auto& r=trial[key];
                    r.before=old.before;
                    r.changedBranch=old.changedBranch || QLineF(r.position,old.position).length()>reviewDistance;
                    results[key]=r;
                }
                trace=steps;
                best=score;
            } else {
                for (const auto& key:keys) {
                    auto& r=results[key];
                    const auto other=trial[key].position;
                    if (QLineF(r.position,other).length()<=reviewDistance) continue;
                    r.ambiguous=true;
                    r.alternative=other;
                }
            }
        }
    }
    // A whole free component can be flipped exactly across collinear controls.
    // This check is cheap even for large components and needs no extra solve.
    if (fixed.size()<2 || std::any_of(keys.cbegin(),keys.cend(),
        [&](const QString& key){return !base[key].tangent.isNull();})) return;
    const auto a=base[fixed.first()].original;
    QPointF b=a;
    for (const auto& key:fixed)
        if (QLineF(a,base[key].original).length()>QLineF(a,b).length()) b=base[key].original;
    if (QLineF(a,b).length()<1e-8) return;
    for (const auto& key:fixed) {
        const auto p=base[key].original;
        if (QLineF(p,reflect(p,a,b)).length()>1e-6) return;
    }
    for (const auto& key:keys) {
        auto& r=results[key];
        const auto other=reflect(r.position,a,b);
        if (QLineF(r.position,other).length()<=reviewDistance || r.ambiguous) continue;
        r.ambiguous=true;
        r.alternative=other;
    }
}
}

QMap<QString,Result> optimize(const QMap<QString,Station>& stations, const QVector<Range>& ranges,
                              double limit, QJsonArray* iterations, bool checkBends)
{
    QMap<QString,Result> results;
    QMap<QString,QVector<int>> links;
    for (int i=0;i<ranges.size();++i) {
        const auto& r=ranges[i];
        if (!stations.contains(r.target)||!stations.contains(r.reference)||r.target==r.reference||
            !std::isfinite(r.distance)||r.distance<=0) continue;
        links[r.target].append(i);links[r.reference].append(i);
    }
    QSet<QString> visited;
    for (auto it=stations.cbegin();it!=stations.cend();++it) {
        if (it->fixed || visited.contains(it.key())) continue;
        QStringList keys{it.key()};
        QSet<int> edges;
        visited.insert(it.key());
        for (int i=0;i<keys.size();++i) {
            for (int index : links.value(keys[i])) {
                edges.insert(index);
                const auto& e=ranges[index];
                const QString next=e.target==keys[i]?e.reference:e.target;
                if (!stations[next].fixed && !visited.contains(next)) {visited.insert(next);keys.append(next);}
            }
        }
        auto indices=edges.values();
        std::sort(indices.begin(),indices.end());
        QVector<Range> part;
        for (int i : indices) part.append(ranges[i]);
        QJsonArray trace;
        solveComponent(keys,stations,part,limit,results,iterations ? &trace : nullptr,checkBends);
        if (checkBends) checkOrientation(keys,stations,part,limit,results,trace);
        if (iterations) for (const auto& step:trace) iterations->append(step);
    }
    return results;
}
}
