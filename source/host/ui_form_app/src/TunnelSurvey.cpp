#include "TunnelSurvey.h"
#include "TunnelRounds.h"
#include <QLineF>
#include <QObject>
#include <utility>

namespace tunnel_network {
using tunnel_planar::RangeObservation;
using tunnel_planar::solvePlanarPosition;
using tunnel_planar::rangeResidual;

namespace {
struct RoundEstimate {
  int number;
  QPointF position;
  double rmse;
};

// Each range may have an error of up to limit. Compare slant ranges with
// the 3D separation of their two references, including different heights.
bool compatible(const RangeObservation& a, const RangeObservation& b, double limit)
{
  const auto delta=a.anchor-b.anchor;
  const double separation=std::hypot(delta.x(),delta.y(),a.heightDifference-b.heightDifference);
  return std::abs(a.distance-b.distance)<=separation+2*limit &&
         a.distance+b.distance+2*limit>=separation;
}
} // namespace

// Both acquisition and offline replay pass through this boundary. Keep the
// current range slots intact when entering the solver after acquisition.
void Measurement::useFixedControlsOnly()
{
  freeCoordinates=true;
  for (auto& node:nodes) {
    if (node.initial) {
      node.first=node.current;
      node.survey={};
    } else {
      node={{},{},node.height,0,false,false,{}};
    }
  }
  // A manual segment's heading and boundary may have been derived from a
  // previous advance. Only a line defined entirely by fixed controls is safe.
  if (section.mode=="bend" || !section.manualKeys[0].isEmpty() || !section.manualKeys[1].isEmpty()) {
    section.walls[0]={};
    section.walls[1]={};
    return;
  }
  bool reset=!section.from.isEmpty();
  for (const auto& wall:section.walls) {
    if (wall.valid && wall.anchors.isEmpty()) reset=true;
    for (const auto& key:wall.anchors) {
      const auto ref=nodes.constFind(key);
      if (ref==nodes.cend() || !ref->initial || !ref->confirmed) reset=true;
    }
  }
  if (reset) {
    section={};
    section.mode=section.id="entrance";
  }
}

CheckedRound Measurement::checkRound(
    const QString& key, int round, const Stations& stations) const
{
  CheckedRound fit;
  const auto neighbors=links.value(key);
  const double height=nodes.value(key).height;
  for (auto it=neighbors.cbegin(); it!=neighbors.cend(); ++it) {
    const auto ref=stations.constFind(it.key());
    const int group=it.value();
    if (ref==stations.cend() || skipped.contains(it.key()) || exclusions.contains({group,round})) continue;
    const double d=distances[group][round];
    if (!std::isfinite(d) || d<=0) continue;
    if (d<=std::abs(ref->height-height)) {
      fit.rejected[group]="invalid_height";
      continue;
    }
    fit.ranges.append({ref->original,ref->height-height,d});
    fit.anchors.append(it.key());
  }

  // A single conflicting pair cannot identify the bad endpoint. Only remove
  // a unique outlier supported by two or more contradictory observations.
  while (fit.ranges.size()>=2) {
    QVector<int> conflicts(fit.ranges.size(),0);
    for (int i=0;i<fit.ranges.size();++i) {
      for (int j=0;j<i;++j) {
        if (compatible(fit.ranges[i],fit.ranges[j],limit)) continue;
        ++conflicts[i];
        ++conflicts[j];
      }
    }
    const int most=*std::max_element(conflicts.begin(),conflicts.end());
    if (!most) break;
    if (most<2 || conflicts.count(most)>1) {
      for (int i=0;i<conflicts.size();++i)
        if (conflicts[i]) fit.rejected[neighbors.value(fit.anchors[i])]="ambiguous_triangle";
      return fit;
    }
    const int index=conflicts.indexOf(most);
    fit.rejected[neighbors.value(fit.anchors.takeAt(index))]="triangle_conflict";
    fit.ranges.removeAt(index);
  }
  fit.solved=solvePlanarPosition(fit.ranges,fit.point,fit.residual,&fit.equations);
  if (fit.ranges.size()<4 || (fit.solved && fit.residual<=limit)) return fit;

  // A smaller bias can satisfy the triangle test. Only accept a leave-one-out
  // solution when exactly one exclusion explains the excessive residual.
  int suspect=-1;
  for (int i=0;i<fit.ranges.size();++i) {
    auto trial=fit.ranges;
    const auto omitted=trial.takeAt(i);
    QPointF point;
    double residual=0;
    if (!solvePlanarPosition(trial,point,residual,nullptr) || residual>limit ||
        rangeResidual({omitted},point)<=2*limit) continue;
    if (suspect>=0) return fit;
    suspect=i;
  }
  if (suspect>=0) {
    fit.rejected[neighbors.value(fit.anchors.takeAt(suspect))]="range_residual";
    fit.ranges.removeAt(suspect);
    fit.solved=solvePlanarPosition(fit.ranges,fit.point,fit.residual,&fit.equations);
  }
  return fit;
}

// When an earlier station in the local chain could not be fixed, retain
// cross-links to the far side of the gap even if three ranges happen to fit.
// The scheduler still limits supplements to two per target.
bool Measurement::needsBridge(const QString& key, const Stations& stations) const
{
  if (!freeCoordinates && section.mode!="bend" && section.walls[0].valid && section.walls[1].valid) return false;
  const auto neighbors=links.value(key);
  for (auto it=neighbors.cbegin();it!=neighbors.cend();++it) {
    if (it.key()<key && !stations.contains(it.key())) return true;
  }
  return false;
}

// A new station only becomes a reference once several independent rounds
// agree. The caller owns this temporary network until the batch is applied.
void Measurement::orderForced(QStringList& keys) const
{
  if (!forced.enabled) return;
  const auto priority=[&](const QString& key) {
    if (nodes.value(key).initial) return 0;
    if (tunnel_forced::isFree(forced,key)) return 1;
    const int segment=tunnel_forced::segmentOf(forced,key);
    if (segment>0 && segment<=forced.turns.size()) {
      const auto& turn=forced.turns[segment-1];
      if (turn.first==key) return 3*segment+1;
      if (turn.second==key) return 3*segment+2;
    }
    return 3*segment;
  };
  std::stable_sort(keys.begin(),keys.end(),[&](const auto& a,const auto& b){
    const int x=priority(a),y=priority(b);
    return x==y ? a.right(6)<b.right(6) : x<y;
  });
}

tunnel_forced::Sites Measurement::batchSites(const Stations& stations) const
{
  tunnel_forced::Sites sites;
  for (auto it=nodes.cbegin();it!=nodes.cend();++it)
    sites[it.key()]={stations.value(it.key()).original,it->initial,stations.contains(it.key()),true};
  return sites;
}

bool Measurement::initializeStation(
    const QString& key, Stations& stations, NetworkPreview& preview) const
{
  const auto node=nodes.value(key);
  QVector<RoundEstimate> estimates;
  QVector<QVector<RangeObservation>> roundRanges;
  QJsonArray observations, acceptedIds, results;
  QStringList references;
  for (int round=0;round<rounds;++round) {
    const auto fit=checkRound(key,round,stations);
    const bool pass=fit.solved && fit.residual<=limit;
    QJsonObject result{{"round",round+1},{"pass",pass},{"anchors",QJsonArray::fromStringList(fit.anchors)},
                       {"equations",fit.equations}};
    if (fit.solved) {
      result["x_m"]=fit.point.x();
      result["y_m"]=fit.point.y();
      result["rmse_m"]=fit.residual;
    }
    results.append(result);
    if (!pass) continue;
    estimates.append({round+1,fit.point,fit.residual});
    roundRanges.append(fit.ranges);
    acceptedIds.append(round+1);
    references+=fit.anchors;
    for (int i=0;i<fit.anchors.size();++i) {
      const auto& ref=fit.anchors[i];
      const auto peer=nodes.value(ref);
      const auto& range=fit.ranges[i];
      observations.append(QJsonObject{{"station",ref},{"round",round+1},{"group",links.value(key).value(ref)+1},
          {"original",original.value({links.value(key).value(ref),round})},
          {"distance_m",range.distance},{"anchor_z_m",peer.height},{"anchor_fixed_ms",peer.confirmed ? peer.fixedAt : fixedMs},
          {"anchor_x_m",range.anchor.x()},{"anchor_y_m",range.anchor.y()}});
    }
  }

  QJsonObject decision{{"target",key},{"round_results",results},{"accepted_round_ids",acceptedIds},
      {"max_rmse_m",limit},{"max_repeat_error_m",repeatLimit},{"section_id",section.id}};
  const auto reject=[&](const QString& reason) {
    preview.skipped[key]=reason;
    decision["reason"]=reason;
    decision["accepted"]=false;
    preview.initializations.append(decision);
    return false;
  };
  if (estimates.size()<tunnel_rounds::required(rounds))
    return reject(QObject::tr("本批初算合格 %1/%2 轮，至少需要 %3 轮").arg(estimates.size()).arg(rounds).arg(tunnel_rounds::required(rounds)));

  QPointF mean;
  for (const auto& estimate:estimates) mean+=estimate.position;
  mean/=estimates.size();
  for (const auto& estimate:estimates) {
    if (QLineF(estimate.position,mean).length()>repeatLimit)
      return reject(QObject::tr("本批初算轮次间偏差超限"));
  }
  const auto bestIt=std::min_element(estimates.cbegin(),estimates.cend(),
      [](const auto& a,const auto& b){return a.rmse<b.rmse;});
  const auto& best=*bestIt;
  auto seed=best.position;
  QPointF axis;
  QJsonObject survey{{"source","automatic"},{"measurement_id",batch},{"target",key},{"target_z_m",node.height},
      {"rounds",rounds},{"accepted_rounds",estimates.size()},{"accepted_round_ids",acceptedIds},
      {"selected_round",best.number},{"round_results",results},{"observations",observations},
      {"raw_x_m",seed.x()},{"raw_y_m",seed.y()},{"max_rmse_m",limit},{"section",section.id},{"mode",section.mode}};
  if (!freeCoordinates && section.mode!="bend" && section.walls[0].valid && section.walls[1].valid) {
    const auto left=section.project(0,seed), right=section.project(1,seed);
    const double dl=QLineF(left,seed).length(), dr=QLineF(right,seed).length();
    const int side=dr<dl ? 1 : 0;
    const auto wall=side ? right : left;
    // No operator is present to resolve a tie or a possible bend.
    const auto& wallKeys=section.walls[side].anchors;
    const bool available=std::all_of(wallKeys.cbegin(),wallKeys.cend(),
        [&](const QString& ref) {
          return stations.contains(ref) && !skipped.contains(ref) &&
                 QLineF(stations[ref].original,nodes.value(ref).current).length()<=limit;
        });
    if (available && QPointF::dotProduct(right-left,section.across)>0 && std::abs(dl-dr)>limit &&
        std::min(dl,dr)<=limit && std::all_of(roundRanges.cbegin(),roundRanges.cend(),
            [&](const auto& ranges){return rangeResidual(ranges,wall)<=limit;})) {
      seed=wall;
      axis=section.walls[side].tangent;
      survey["side"]=side ? "right" : "left";
      survey["line_dx"]=axis.x();
      survey["line_dy"]=axis.y();
      survey["wall_refs"]=QJsonArray::fromStringList(section.walls[side].anchors);
      references+=section.walls[side].anchors;
    }
  }
  if (forced.enabled) {
    survey["forced_config"]=QString::fromUtf8(tunnel_forced::encode(forced));
    survey["constraint_mode"]="free";
    survey["free_rmse_m"]=best.rmse;
    for (const auto& ranges:roundRanges)
      if (!(rangeResidual(ranges,best.position)<=limit)) return reject(QObject::tr("初算点跨轮残差超限，请复测"));
    if (!tunnel_forced::isFree(forced,key)) {
      tunnel_forced::Axis line;
      auto error=tunnel_forced::axisFor(forced,batchSites(stations),key,line);
      if (!error.isEmpty()) return reject(error);
      error=tunnel_forced::solve(line,key,best.position,node.height,observations,acceptedIds,limit,seed);
      if (!error.isEmpty()) return reject(error);
      for (const auto& ranges:roundRanges)
        if (!(rangeResidual(ranges,seed)<=limit)) return reject(QObject::tr("强制点跨轮残差超限，请复测"));
      axis=line.u;
      references+=line.refs;
      survey["wall_refs"]=QJsonArray::fromStringList(line.refs);
      survey["constraint_mode"]="forced";
      survey["segment"]=line.segment;
      survey["route_side"]=forced.sides.value(key);
      survey["candidate_rmse_m"]=rangeResidual(roundRanges[bestIt-estimates.cbegin()],seed);
    }
  }
  references.removeDuplicates();
  survey["used_wall"]=!axis.isNull();
  survey["original_x"]=seed.x();
  survey["original_y"]=seed.y();
  survey["selected_rmse_m"]=survey["candidate_rmse_m"].toDouble(best.rmse);
  decision["accepted"]=true;
  decision["selected_round"]=best.number;
  decision["seed_x_m"]=seed.x();
  decision["seed_y_m"]=seed.y();
  decision["used_wall"]=!axis.isNull();
  preview.initializations.append(decision);
  preview.skipped.remove(key);
  preview.firstReferences[key]=references;
  preview.surveys[key]=survey;
  stations[key]={seed,axis,node.height,false};
  return true;
}

NetworkPreview Measurement::solve(const QMap<QString,QJsonObject>& recovered) const
{
  NetworkPreview preview;
  preview.skipped=skipped;
  preview.surveys=recovered;
  for (auto it=nodes.cbegin();it!=nodes.cend();++it)
    if (!it->survey.isEmpty()) preview.surveys[it.key()]=it->survey;
  QMap<QString,Station> stations;
  for (auto it=nodes.cbegin();it!=nodes.cend();++it) {
    if (preview.skipped.contains(it.key()) || !it->confirmed) continue;
    // Historical projection axes are never evidence for a new solution.
    stations[it.key()]={it->current,{},it->height,it->initial};
  }

  // Old advancing coordinates are starting values, never fixed controls.
  // Resolve them against this batch before using them to initialize new stations.
  const auto updateSeeds=[&](const NetworkPreview& fitted) {
    for (auto it=fitted.results.cbegin();it!=fitted.results.cend();++it)
      if (it->accepted && stations.contains(it.key())) stations[it.key()].original=it->position;
  };
  const bool newStations=stations.size()+preview.skipped.size()<nodes.size();
  if (!newStations) return fitNetwork(stations,preview);
  NetworkPreview confirmed;
  if (std::any_of(stations.cbegin(),stations.cend(),[](const Station& s){return !s.fixed;})) {
    confirmed=fitNetwork(stations,preview);
    updateSeeds(confirmed);
  }

  fillMissing(stations,preview);
  auto fitted=fitNetwork(stations,preview);
  if (sequentialOnly) return fitted;
  // A nearly collinear set of provisional references can become usable after
  // fitting. Retry once with the same observations and identical acceptance gates.
  if (stations.size()+skipped.size()<nodes.size() && !fitted.participants.isEmpty()) {
    const auto before=stations.size();
    updateSeeds(fitted);
    fillMissing(stations,preview);
    if (stations.size()>before) {
      auto retry=fitNetwork(stations,preview);
      if (retry.participants.contains(fitted.participants) &&
          retry.participants.size()>fitted.participants.size()) {
        for (auto it=fitted.review.cbegin();it!=fitted.review.cend();++it) {
          if (retry.review.contains(it.key()) || !retry.results.value(it.key()).accepted) continue;
          retry.review[it.key()]=QObject::tr("补算前方向或位移需核对");
          retry.liveSurveys[it.key()]["review_reason"]=retry.review.value(it.key());
        }
        fitted=std::move(retry);
      }
    }
  }
  // If an extension invalidates the whole fit, keep the independently
  // checked original component with its own ranges, never a mixture of fits.
  if (fitted.participants.isEmpty() && !confirmed.participants.isEmpty()) {
    confirmed.initializations=fitted.initializations;
    for (auto it=nodes.cbegin();it!=nodes.cend();++it) {
      if (it->confirmed || skipped.contains(it.key())) continue;
      const auto failure=fitted.skipped.value(it.key(),fitted.results.value(it.key()).reason);
      confirmed.skipped[it.key()]=QObject::tr("新站未纳入，保留复测组 · %1").arg(failure);
    }
    return confirmed;
  }
  return fitted;
}

void Measurement::fillMissing(Stations& stations, NetworkPreview& preview) const
{
  QStringList unresolved;
  for (auto it=nodes.cbegin();it!=nodes.cend();++it)
    if (!it->confirmed && !skipped.contains(it.key()) && !stations.contains(it.key()))
      unresolved.append(it.key());
  orderForced(unresolved);
  if (forced.enabled) {
    // Keep the same dependency order as live acquisition, including failed corners.
    for (const auto& key:std::as_const(unresolved)) {
      if (!tunnel_forced::isFree(forced,key)) {
        tunnel_forced::Axis axis;
        const auto issue=tunnel_forced::axisFor(forced,batchSites(stations),key,axis);
        if (!issue.isEmpty()) { preview.skipped[key]=issue; continue; }
      }
      initializeStation(key,stations,preview);
    }
    // A newly measured turn closes the upper bound of the preceding segment.
    const auto sites=batchSites(stations);
    for (const auto& key:std::as_const(unresolved)) {
      if (!stations.contains(key) || tunnel_forced::isFree(forced,key)) continue;
      tunnel_forced::Axis axis;
      if (!tunnel_forced::axisFor(forced,sites,key,axis).isEmpty() ||
          !axis.contains(stations.value(key).original)) {
        preview.skipped[key]=QObject::tr("坐标超出本批交点范围，请核对段号");
        stations.remove(key);
      }
    }
    return;
  }
  QMap<QString,int> tried;
  bool advanced=true;
  while (advanced && !unresolved.isEmpty()) {
    advanced=false;
    for (const auto& key:std::as_const(unresolved)) {
      if (stations.contains(key)) continue;
      int ready=0;
      const auto neighbors=links.value(key);
      for (auto it=neighbors.cbegin();it!=neighbors.cend();++it) {
        if (!stations.contains(it.key())) continue;
        const int group=it.value();
        const double dz=std::abs(nodes.value(key).height-nodes.value(it.key()).height);
        for (int round=0;round<rounds;++round) {
          if (distances[group][round]>dz && !exclusions.contains({group,round})) {
            ++ready;
            break;
          }
        }
      }
      if (ready<3 || ready==tried.value(key)) continue;
      tried[key]=ready;
      if (initializeStation(key,stations,preview)) advanced=true;
    }
  }

}

NetworkPreview Measurement::fitNetwork(Stations stations, NetworkPreview preview) const
{
  // First fixes use observations from accepted rounds only.
  QVector<QVector<bool>> keep(pairs.size(),QVector<bool>(rounds,false));
  for (auto it=nodes.cbegin();it!=nodes.cend();++it) {
    const auto& key=it.key();
    if (it->confirmed || skipped.contains(key)) continue;
    if (!stations.contains(key)) {
      if (preview.skipped.contains(key)) continue;
      const auto neighbors=links.value(key);
      const bool received=std::any_of(neighbors.cbegin(),neighbors.cend(),[&](int group) {
        const auto& samples=distances[group];
        return std::any_of(samples.cbegin(),samples.cend(),[](double d){return d>0;});
      });
      preview.skipped[key]=received ? QObject::tr("本批有效参考站不足 3 台，请检查初始站和前序站的测距")
                                    : QObject::tr("没有通过多轮筛选的测距，请检查设备和遮挡");
      continue;
    }
    for (const auto& value:preview.surveys.value(key)["observations"].toArray()) {
      const auto sample=value.toObject();
      keep[sample["group"].toInt()-1][sample["round"].toInt()-1]=true;
    }
  }

  QMap<QString,QSet<QString>> peers;
  for (int i=0;i<pairs.size();++i) {
    const auto& pair=pairs[i];
    if (!stations.contains(pair.first) || !stations.contains(pair.second)) continue;
    // For two previously confirmed endpoints, retain the original multi-round
    // median filter. Neither endpoint requires a new initial position.
    if (nodes.value(pair.first).confirmed && nodes.value(pair.second).confirmed) {
      const double dz=std::abs(nodes.value(pair.first).height-nodes.value(pair.second).height);
      QVector<double> samples;
      for (int round=0;round<rounds;++round) {
        const double d=distances[i][round];
        if (std::isfinite(d) && d>dz && !exclusions.contains({i,round})) samples.append(d);
      }
      if (samples.size()<tunnel_rounds::required(rounds)) continue;
      std::sort(samples.begin(),samples.end());
      const double median=(samples[(samples.size()-1)/2]+samples[samples.size()/2])/2;
      for (int round=0;round<rounds;++round) {
        const double d=distances[i][round];
        keep[i][round]=d>dz && !exclusions.contains({i,round}) && std::abs(d-median)<=limit;
      }
      if (keep[i].count(true)<tunnel_rounds::required(rounds)) keep[i].fill(false);
    }
    if (!keep[i].contains(true)) continue;
    peers[pair.first].insert(pair.second);
    peers[pair.second].insert(pair.first);
  }

  // Removing one underconstrained point can leave its neighbors short of links.
  QMap<QString,QStringList> dependents;
  for (auto it=preview.firstReferences.cbegin();it!=preview.firstReferences.cend();++it)
    for (const auto& ref:it.value()) dependents[ref].append(it.key());
  QStringList pending=stations.keys();
  while (!pending.isEmpty()) {
    const auto key=pending.takeLast();
    if (!stations.contains(key) || stations.value(key).fixed) continue;
    const auto refs=preview.firstReferences.value(key);
    const bool lostRef=std::any_of(refs.cbegin(),refs.cend(),[&](const auto& ref){return !stations.contains(ref);});
    if (!lostRef && peers.value(key).size()>=3) continue;
    preview.skipped[key]=lostRef ? QObject::tr("本批初算所用参考站已排除") : QObject::tr("有效邻站不足 3 台");
    stations.remove(key);
    pending+=dependents.value(key);
    for (const auto& peer:peers.take(key)) {
      peers[peer].remove(key);
      pending.append(peer);
    }
  }

  QVector<Range> ranges;
  QMap<QString,QJsonArray> byStation;
  for (int i=0;i<pairs.size();++i) {
    const auto& pair=pairs[i];
    const auto& a=pair.first;
    const auto& b=pair.second;
    for (int round=0;round<rounds;++round) {
      const double distance=distances[i][round];
      QString reason;
      if (!std::isfinite(distance) || distance<=0) reason="no_result";
      else if (distance<=std::abs(nodes.value(a).height-nodes.value(b).height)) reason="invalid_height";
      else if (exclusions.contains({i,round})) reason=exclusions.value({i,round});
      else if (!stations.contains(a) || !stations.contains(b)) reason="station_excluded";
      else if (!keep[i][round]) reason="inconsistent_or_insufficient_rounds";
      QJsonObject observation{{"group",i+1},{"round",round+1},{"target",a},{"station",b},
          {"original",original.value({i,round})},{"az",nodes.value(a).height},{"bz",nodes.value(b).height},
          {"distance_m",distance},{"used",reason.isEmpty()},{"skip_reason",reason}};
      preview.observations.append(observation);
      // Deployment stamps belong to persisted observations, not solver diagnostics.
      observation["a_fixed"]=nodes.value(a).initial?nodes.value(a).fixedAt:fixedMs;
      observation["b_fixed"]=nodes.value(b).initial?nodes.value(b).fixedAt:fixedMs;
      byStation[a].append(observation);
      byStation[b].append(observation);
      if (reason.isEmpty()) ranges.append({a,b,distance});
    }
  }
  // Compute "before" on exactly the same admitted edges, using project
  // positions and first seeds, not the internal prefit or alternate start.
  QMap<QString,QPointF> starts;
  for (auto it=stations.cbegin();it!=stations.cend();++it) {
    const auto node=nodes.value(it.key());
    const auto survey=preview.surveys.value(it.key());
    starts[it.key()]=node.confirmed ? node.current :
        QPointF(survey["original_x"].toDouble(),survey["original_y"].toDouble());
  }
  QMap<QString,double> squared;
  for (const auto& e:ranges) {
    const auto delta=starts[e.target]-starts[e.reference];
    const double dz=stations[e.target].height-stations[e.reference].height;
    const double error=std::hypot(delta.x(),delta.y(),dz)-e.distance;
    for (const auto& key:{e.target,e.reference}) {
      squared[key]+=error*error;
      ++preview.usedCounts[key];
    }
  }
  if (sequentialOnly) {
    // Only seeds admitted by initializeStation can be used as later references.
    for (auto it=preview.firstReferences.cbegin();it!=preview.firstReferences.cend();++it) {
      const auto key=it.key();
      if (!stations.contains(key) || !preview.usedCounts.value(key)) continue;
      auto& result=preview.results[key];
      result.position=stations.value(key).original;
      result.after=std::sqrt(squared.value(key)/preview.usedCounts.value(key));
      result.accepted=true;
    }
  } else preview.results=optimize(stations,ranges,limit,&preview.iterations,true);
  // A wall can refer to a different component that failed independently.
  // Refit once without new projections if any defining control is unreliable.
    if (!freeCoordinates && section.mode!="bend" && section.walls[0].valid && section.walls[1].valid) {
    for (auto it=preview.firstReferences.cbegin();it!=preview.firstReferences.cend();++it) {
      if (!preview.results.value(it.key()).accepted) continue;
      for (const auto& value:preview.surveys.value(it.key())["wall_refs"].toArray()) {
        const auto ref=value.toString();
        const auto control=nodes.value(ref);
        if (control.initial) continue;
        const auto fitted=preview.results.value(ref);
        if (fitted.accepted && QLineF(control.current,fitted.position).length()<=limit) continue;
        auto freeSurvey=*this;
        freeSurvey.section.walls[0].valid=freeSurvey.section.walls[1].valid=false;
        QMap<QString,QJsonObject> recovered;
        for (auto n=nodes.cbegin();n!=nodes.cend();++n)
          if (n->confirmed) recovered[n.key()]=preview.surveys.value(n.key());
        auto freeFit=freeSurvey.solve(recovered);
        for (auto r=freeFit.liveSurveys.begin();r!=freeFit.liveSurveys.end();++r) {
          if (!r.value()["first_fix"].toBool()) continue;
          auto& warning=freeFit.review[r.key()];
          if (!warning.isEmpty()) warning+=" · ";
          warning+=QObject::tr("侧线参考变化，已按自由点重算");
          r.value()["review_reason"]=warning;
        }
        return freeFit;
      }
    }
  }
  for (auto it=preview.results.begin();it!=preview.results.end();++it) {
    if (!it->accepted) continue;
    const auto& key=it.key();
    const auto node=nodes.value(key);
    preview.participants.insert(key);
    preview.participants.unite(peers.value(key));
    for (const auto& ref:preview.firstReferences.value(key)) preview.participants.insert(ref);
    preview.skipped.remove(key);
    const auto start=starts.value(key);
    const auto shift=QLineF(start,it->position).length();
    it->before=std::sqrt(squared.value(key)/preview.usedCounts.value(key));
    QStringList warnings;
    if (it->ambiguous) warnings<<QObject::tr("存在镜像解，请核对方向");
    if (it->changedBranch) warnings<<QObject::tr("弯段方向已调整");
    if (!node.confirmed && shift>repeatLimit) warnings<<QObject::tr("初算点偏移较大");
    if (!warnings.isEmpty()) preview.review[key]=warnings.join(" · ");
    QJsonObject live{{"batch_id",batch},{"rounds",rounds},{"calibration_version",calibration},
        {"first_fix",!node.confirmed},{"start_x",start.x()},{"start_y",start.y()},{"height",node.height},
        {"max_rmse_m",limit},{"rmse_before_m",it->before},{"rmse_after_m",it->after},
        {"shift_m",shift},{"review_reason",preview.review.value(key)},
        {"observations",byStation.value(key)}};
    if (node.confirmed && node.survey["source"]!="automatic") {
      live["manual_x"]=node.first.x();
      live["manual_y"]=node.first.y();
    }
    if (forced.enabled) {
      const auto survey=preview.surveys.value(key);
      live["free_x_m"]=survey["raw_x_m"];
      live["free_y_m"]=survey["raw_y_m"];
      live["free_rmse_m"]=survey["free_rmse_m"];
      live["candidate_x_m"]=it->position.x();
      live["candidate_y_m"]=it->position.y();
      live["candidate_rmse_m"]=survey["selected_rmse_m"];
      for (const auto& field:{"constraint_mode","segment","route_side","used_wall"})
        if (survey.contains(field)) live[field]=survey[field];
    }
    preview.liveSurveys[key]=live;
  }
  return preview;
}
} // namespace tunnel_network
