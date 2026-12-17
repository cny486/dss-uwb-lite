#pragma once

#include <QPointF>
#include <QString>
#include <QVector>
#include <algorithm>
#include <cmath>
#include <utility>

namespace tunnel_selection {

inline constexpr int quickAnchorCount = 4;

inline bool useLocalReferences(const QString& mode, bool leftValid, bool rightValid)
{
  return mode == "bend" || (mode == "entrance" && (!leftValid || !rightValid));
}

struct Reference {
  QPointF position;
  qint64 fixedAtMs;
  bool advancing;
};

// All candidates have already passed the online, identity and confirmation
// checks. A batch confirms its new stations at the same instant, in UUID order.
template<class Device, class Lookup>
QString sortLocal(QVector<Device>& online, const Lookup& lookup, const QPointF* previous, const QString& target={})
{
  if (online.isEmpty()) return {};
  QPointF centre;
  QString latest;
  if (previous) {
    centre = *previous;
  } else {
    qint64 mostRecent = 0;
    QPointF sum;
    for (const auto& device : std::as_const(online)) {
      const auto ref = lookup(device);
      sum += ref.position;
      if (!ref.advancing) continue;
      // A late backfill must not move the front of the tunnel back to that UUID.
      const bool byOrder=!target.isEmpty();
      const bool behind=device.uuid6<target, priorBehind=latest<target;
      const bool closer=behind!=priorBehind ? behind :
          behind ? device.uuid6>latest : device.uuid6<latest;
      if (latest.isEmpty() || (byOrder ? closer :
          ref.fixedAtMs>mostRecent || (ref.fixedAtMs==mostRecent && device.uuid6>latest))) {
        latest = device.uuid6;
        mostRecent = ref.fixedAtMs;
        centre = ref.position;
      }
    }
    if (latest.isEmpty()) centre = sum / online.size();
  }
  const auto distanceSquared = [centre](const QPointF& position) {
    const auto delta = position - centre;
    return QPointF::dotProduct(delta, delta);
  };
  std::stable_sort(online.begin(), online.end(), [&](const auto& a, const auto& b) {
    const auto ra = lookup(a), rb = lookup(b);
    const double da = distanceSquared(ra.position), db = distanceSquared(rb.position);
    if (da != db) return da < db;
    if (ra.advancing != rb.advancing) return ra.advancing;
    if (ra.fixedAtMs != rb.fixedAtMs) return ra.fixedAtMs > rb.fixedAtMs;
    return a.uuid6 > b.uuid6;
  });
  return latest;
}

// Keep the first three anchors. If their neighbors form a narrow triangle,
// replace only the fourth entry, searching the same eight candidates as before.
template<class Device, class PointFor>
void improveGeometry(QVector<Device>& online, const PointFor& pointFor)
{
  if (online.size() <= quickAnchorCount) return;
  const auto reference = pointFor(online.at(0));
  const auto area = [reference, &online, &pointFor](int index) {
    double largest = 0;
    const auto p = pointFor(online.at(index)) - reference;
    // Score only triangles that survive replacement of the fourth reference.
    for (int i = 1; i < std::min(index, quickAnchorCount - 1); ++i) {
      const auto q = pointFor(online.at(i)) - reference;
      largest = std::max(largest, std::abs(p.x() * q.y() - p.y() * q.x()));
    }
    return largest;
  };
  if (std::max(area(2), area(3)) < 1.0) {
    int best = 3;
    const int geometryCandidates = std::min<int>(8, online.size());
    for (int i = quickAnchorCount; i < geometryCandidates; ++i) {
      if (area(i) > area(best)) best = i;
    }
    if (best != 3) online.swapItemsAt(3, best);
  }
}

} // namespace tunnel_selection
