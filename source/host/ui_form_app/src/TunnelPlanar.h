#pragma once

#include <QJsonObject>
#include <QPointF>
#include <QVector>
#include <algorithm>
#include <cmath>

namespace tunnel_planar {

struct RangeObservation {
  QPointF anchor;
  double heightDifference;
  double distance;
};

inline double rangeResidual(const QVector<RangeObservation>& ranges, const QPointF& position)
{
  double squaredError = 0;
  for (const auto& range : ranges) {
    const auto delta = position - range.anchor;
    const double error = std::hypot(delta.x(), delta.y(), range.heightDifference) - range.distance;
    squaredError += error * error;
  }
  return std::sqrt(squaredError / ranges.size());
}

struct AnchorGeometry {
  double xx = 0, xy = 0, yy = 0;

  void add(const QPointF& delta)
  {
    xx += delta.x() * delta.x();
    xy += delta.x() * delta.y();
    yy += delta.y() * delta.y();
  }

  double determinant() const { return xx * yy - xy * xy; }
  double minimum() const { return 0.0001 * (xx + yy) * (xx + yy); }
  bool usable() const { return determinant() > minimum(); }
};

// Minimize the same slant-range errors that determine acceptance. Retain the
// last improving point if the Jacobian is ill-conditioned or a step stalls.
inline int refineSlantRanges(const QVector<RangeObservation>& ranges, QPointF& position,
                             double& residual)
{
  int steps = 0;
  while (steps < 20 && residual > 1e-9) {
    AnchorGeometry normal;
    QPointF rhs;
    for (const auto& range : ranges) {
      const QPointF delta = position - range.anchor;
      const double length = std::hypot(delta.x(), delta.y(), range.heightDifference);
      if (length < 1e-9 || !std::isfinite(length)) return steps;
      const QPointF gradient = delta / length;
      normal.add(gradient);
      rhs += (range.distance - length) * gradient;
    }
    if (!normal.usable()) break;
    const auto& [xx, xy, yy] = normal;
    const QPointF step = QPointF(yy * rhs.x() - xy * rhs.y(), xx * rhs.y() - xy * rhs.x())
                         / normal.determinant();
    const double norm = std::hypot(step.x(), step.y());
    if (!std::isfinite(norm) || norm < 1e-6) break;

    // Weak transverse coverage can make the linearized step unrealistically
    // large. Bound it by the current error scale before backtracking.
    double scale = std::min(1.0, 2.0 * residual / norm);
    bool improved = false;
    for (int attempt = 0; attempt < 6; ++attempt, scale *= 0.5) {
      const QPointF trial = position + scale * step;
      const double error = rangeResidual(ranges, trial);
      if (!std::isfinite(error) || error >= residual) continue;
      position = trial;
      residual = error;
      ++steps;
      improved = true;
      break;
    }
    if (!improved) break;
  }
  return steps;
}

inline bool solvePlanarPosition(const QVector<RangeObservation>& ranges, QPointF& position,
                                double& residual, QJsonObject* details, bool refine = true)
{
  if (ranges.size() < 3) return false;
  for (const auto& range : ranges) {
    if (!std::isfinite(range.anchor.x()) || !std::isfinite(range.anchor.y()) ||
        !std::isfinite(range.distance) || !std::isfinite(range.heightDifference) ||
        range.distance <= std::abs(range.heightDifference)) return false;
  }
  const auto& origin = ranges.front();
  AnchorGeometry geometry;
  double xb = 0, yb = 0;
  const double originSquared = origin.distance * origin.distance -
      origin.heightDifference * origin.heightDifference;
  for (qsizetype i = 1; i < ranges.size(); ++i) {
    const auto& range = ranges[i];
    const QPointF delta = range.anchor - origin.anchor;
    const double squared = range.distance * range.distance -
        range.heightDifference * range.heightDifference;
    const double b = (QPointF::dotProduct(delta, delta) + originSquared - squared) / 2.0;
    geometry.add(delta);
    xb += delta.x() * b;
    yb += delta.y() * b;
  }
  const auto& [xx, xy, yy] = geometry;
  const double determinant = geometry.determinant();
  if (details) {
    *details = {{"xx", xx}, {"xy", xy}, {"yy", yy}, {"xb", xb}, {"yb", yb},
                {"determinant", determinant}, {"min_determinant", geometry.minimum()}};
  }
  if (!geometry.usable()) return false;
  position = origin.anchor + QPointF((yy * xb - xy * yb) / determinant,
                                    (xx * yb - xy * xb) / determinant);
  residual = rangeResidual(ranges, position);
  if (!std::isfinite(position.x()) || !std::isfinite(position.y()) || !std::isfinite(residual))
    return false;
  if (refine) {
    if (details) {
      (*details)["linear_x_m"] = position.x();
      (*details)["linear_y_m"] = position.y();
      (*details)["linear_rmse_m"] = residual;
    }
    const int steps = refineSlantRanges(ranges, position, residual);
    if (details) {
      (*details)["refinement_steps"] = steps;
      (*details)["range_rmse_m"] = residual;
    }
  }
  return true;
}

} // namespace tunnel_planar
