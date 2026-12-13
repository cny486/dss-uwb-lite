#pragma once

#include <QStringList>
#include "waveform_plot_helper_light.h"

class QCustomPlot;

bool is_low_power_mode_enabled(QCustomPlot* plot);

std::vector<std::string> select_wave_devices_by_power_mode(
  QCustomPlot* plot,
  const std::map<std::string, std::vector<WaveFrameLight>>& allDeviceData,
  const QStringList& onlineIps
);
