#pragma once

#include <algorithm>
#include <cmath>
#include <sstream>
#include <string>

namespace battery_runtime {

// Initial empirical fit generated from 1220 build-mingw/bin/xls/CSV/useful.
// Values are hours until each run's final recorded sample; 8.4 V is provisional.
inline double estimate_remaining_hours(double volts) {
  static constexpr double kCurve[][2] = {
    {6.1, 0.000},
    {6.3, 0.167},
    {6.4, 0.167},
    {6.5, 0.333},
    {6.6, 0.333},
    {6.7, 0.417},
    {6.8, 0.667},
    {6.9, 0.667},
    {7.0, 0.834},
    {7.1, 1.167},
    {7.2, 1.667},
    {7.3, 2.656},
    {7.4, 4.168},
    {7.5, 6.146},
    {7.6, 8.146},
    {7.7, 10.146},
    {7.8, 11.897},
    {7.9, 13.313},
    {8.0, 13.814},
    {8.4, 17.000}
  };
  constexpr size_t kCount = sizeof(kCurve) / sizeof(kCurve[0]);
  if (!std::isfinite(volts) || volts <= kCurve[0][0]) return 0.0;
  if (volts >= kCurve[kCount - 1][0]) return kCurve[kCount - 1][1];
  for (size_t i = 1; i < kCount; ++i) {
    if (volts <= kCurve[i][0]) {
      const double span = kCurve[i][0] - kCurve[i - 1][0];
      const double ratio = span > 0.0 ? (volts - kCurve[i - 1][0]) / span : 0.0;
      return kCurve[i - 1][1] + ratio * (kCurve[i][1] - kCurve[i - 1][1]);
    }
  }
  return kCurve[kCount - 1][1];
}

inline std::string format_remaining_hours(double hours) {
  if (!std::isfinite(hours) || hours <= 0.05) return u8"\u5373\u5c06\u8017\u5c3d";
  const int totalMinutes = std::max(1, static_cast<int>(std::lround(hours * 60.0)));
  if (totalMinutes < 60) return std::to_string(totalMinutes) + u8"\u5206\u949f";
  std::ostringstream oss;
  oss << (totalMinutes / 60) << u8"\u5c0f\u65f6";
  if (totalMinutes % 60 != 0) oss << (totalMinutes % 60) << u8"\u5206\u949f";
  return oss.str();
}

}  // battery_runtime namespace
