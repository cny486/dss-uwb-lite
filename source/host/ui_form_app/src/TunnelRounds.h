#pragma once

#include <QSettings>

namespace tunnel_rounds {
constexpr int defaultCount = 3;
constexpr int minimumCount = 1;
constexpr int maximumCount = 10;
constexpr auto settingsKey = "positioning/advancingRounds";

inline int required(int count)
{
  return count > 1 ? count - 1 : 1;
}

inline int configuredCount()
{
  QSettings settings("dss", "uwb_station_fusion");
  const int count = settings.value(settingsKey, defaultCount).toInt();
  return count >= minimumCount && count <= maximumCount ? count : defaultCount;
}
}
