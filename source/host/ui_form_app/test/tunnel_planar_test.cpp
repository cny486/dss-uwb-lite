#include "../src/TunnelPlanar.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>

using tunnel_planar::RangeObservation;
using tunnel_planar::rangeResidual;
using tunnel_planar::solvePlanarPosition;

namespace {
void check(bool passed, const char* message)
{
  if (passed) return;
  std::fprintf(stderr, "Failed: %s\n", message);
  std::exit(EXIT_FAILURE);
}

struct RecordedRound {
  double distance[4];
  double linearRmse;
  double refinedRmse;
};

void replay(const char* label, const std::array<QPointF, 4>& anchors,
            const RecordedRound (&rounds)[3])
{
  QPointF mean;
  std::array<QPointF, 3> points;
  for (int i = 0; i < 3; ++i) {
    QVector<RangeObservation> ranges;
    for (int k = 0; k < 4; ++k)
      ranges.append({anchors[k], 0.0, rounds[i].distance[k]});
    QPointF original;
    double before = 0, after = 0;
    QJsonObject details;
    check(solvePlanarPosition(ranges, original, before, nullptr, false), "linear path");
    check(std::abs(before - rounds[i].linearRmse) < 5e-6, "original logged RMSE");
    check(solvePlanarPosition(ranges, points[i], after, &details), "slant refinement");
    check(std::abs(details["linear_x_m"].toDouble() - original.x()) < 1e-9 &&
          std::abs(details["linear_y_m"].toDouble() - original.y()) < 1e-9 &&
          std::abs(details["linear_rmse_m"].toDouble() - before) < 1e-9 &&
          details["refinement_steps"].toInt() > 0, "recorded linear initial point");
    check(std::abs(after - rounds[i].refinedRmse) < 1e-5 &&
          std::abs(rangeResidual(ranges, points[i]) - after) < 1e-9, "all four slant ranges");
    check(before > 0.5 && after < 0.5, "unchanged 0.5 m threshold");
    mean += points[i];
    std::printf("%s round %d RMSE %.6f -> %.6f m, point (%.4f, %.4f)\n",
                label, i + 1, before, after, points[i].x(), points[i].y());
  }
  mean /= points.size();
  for (const auto& point : points)
    check(std::hypot(point.x() - mean.x(), point.y() - mean.y()) <= 0.75, "repeat limit");
}

void testFieldData()
{
  // 2026-12-15 backend log. Equal heights reproduce the logged linear
  // estimates with the calibrated distances rounded to six decimal places.
  const std::array<QPointF, 4> a710{{
    {2.75199897, 13.58556006}, {0.76472351, 13.04590381},
    {2.40836847, 12.41640113}, {0.10679801, 11.14938678}
  }}; // 708, 709, 707, 706
  replay("710 16:46:09", a710, {
    {{2.248435, 3.977470, 3.980284, 5.952111}, 0.658259, 0.183887},
    {{2.202393, 3.883663, 3.878035, 5.927721}, 0.675725, 0.170993},
    {{2.243063, 3.880849, 3.862088, 5.943668}, 0.638213, 0.154368}
  });
  replay("710 16:46:28", a710, {
    {{2.240761, 3.954019, 3.963399, 6.030909}, 0.784986, 0.191431},
    {{2.183208, 3.810493, 3.932443, 5.952111}, 0.886067, 0.206000},
    {{2.293710, 3.872406, 3.848017, 5.893950}, 0.507610, 0.126013}
  });
  const std::array<QPointF, 4> a713{{
    {-1.21230725, 18.58170265}, {1.10762145, 17.19163765},
    {0.15100129, 17.14630416}, {2.39349190, 16.25622492}
  }}; // 717, 716, 718, 715
  replay("713 16:57:39", a713, {
    {{2.430963, 1.583125, 1.437141, 2.438835}, 0.651572, 0.196980},
    {{2.297547, 1.679813, 1.435265, 2.559548}, 0.632381, 0.202904},
    {{2.522809, 1.612285, 1.393052, 2.398598}, 0.745262, 0.235583}
  });
}

void testHeightsAndGeometry()
{
  const QPointF target(2.8, 5.0);
  QVector<RangeObservation> ranges{
    {{0, 0}, -0.8, 0}, {{3, 2}, 0.7, 0}, {{3, 0}, 1.2, 0}, {{0, 2}, -1.4, 0}};
  for (auto& r : ranges) {
    const auto delta = target - r.anchor;
    r.distance = std::hypot(delta.x(), delta.y(), r.heightDifference);
  }
  QPointF point;
  double rmse = 0;
  check(solvePlanarPosition(ranges, point, rmse, nullptr) && rmse < 1e-9 &&
        std::hypot(point.x() - target.x(), point.y() - target.y()) < 1e-9, "height offsets");
  ranges[1].distance += 0.12;
  double before = 0;
  check(solvePlanarPosition(ranges, point, before, nullptr, false) &&
        solvePlanarPosition(ranges, point, rmse, nullptr) && rmse < before, "noisy height offsets");
  check(!solvePlanarPosition(ranges.mid(0, 2), point, rmse, nullptr), "insufficient anchors");
  ranges[0].distance = 0.5;
  check(!solvePlanarPosition(ranges, point, rmse, nullptr), "impossible height");
  ranges[0].distance = std::numeric_limits<double>::quiet_NaN();
  check(!solvePlanarPosition(ranges, point, rmse, nullptr), "non-finite input");
  ranges = {{{0, 0}, 0, 2}, {{1, 0}, 0, 3}, {{2, 0.0001}, 0, 4}};
  check(!solvePlanarPosition(ranges, point, rmse, nullptr), "near-collinear reference stations");
  ranges = {{{0, 0}, 0, 1}, {{1, 0}, 0, 1}, {{1, 1}, 0, 1}, {{0, 1}, 0, 15}};
  check(solvePlanarPosition(ranges, point, rmse, nullptr) && rmse > 0.5, "inconsistent ranges");
}
} // namespace

int main()
{
  testFieldData();
  testHeightsAndGeometry();
  std::puts("Planar tests passed, including 9 recorded rounds and the linear-only path.");
  return EXIT_SUCCESS;
}
