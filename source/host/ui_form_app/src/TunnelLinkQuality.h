#pragma once

#include "TunnelPlanar.h"

namespace tunnel_link {

constexpr int supplementsPerRound = 2;

inline bool validDistance(double distance, double dz)
{
  return std::isfinite(distance) && std::isfinite(dz) && distance > std::abs(dz);
}

inline bool needsSupplement(const QVector<QPointF>& points)
{
  if (points.size() < 3) return true;
  tunnel_planar::AnchorGeometry geometry;
  for (const auto& point : points) geometry.add(point - points.first());
  return !geometry.usable();
}

// Preserve the caller's local ordering. For the third or later reference,
// only spend a ranging slot if it can restore the solver's geometry.
inline int chooseBackup(const QVector<QPointF>& successful, const QVector<QPointF>& candidates)
{
  for (int i = 0; i < candidates.size(); ++i) {
    const auto& p = candidates.at(i);
    if (!std::isfinite(p.x()) || !std::isfinite(p.y()) || successful.contains(p)) continue;
    if (successful.size() < 2) return i;
    auto trial = successful;
    trial.append(p);
    if (!needsSupplement(trial)) return i;
  }
  return -1;
}

// One target and one measurement only. Carry station order, never distances,
// from a finished round. Keep failed links as a last resort when spares run out.
inline QVector<int> nextOrder(const QVector<int>& order, const QVector<int>& attempted,
                              const QVector<int>& successful)
{
  QVector<int> result = successful;
  for (int index : order)
    if (!attempted.contains(index)) result.append(index);
  for (int index : attempted)
    if (!successful.contains(index)) result.append(index);
  return result;
}

} // namespace tunnel_link
