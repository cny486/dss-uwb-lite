#pragma once
// 轻量版多设备波形绘制：仅依赖 QCustomPlot
#include "qcustomplot.h"
#include <map>
#include <vector>
#include <utility>
#include <cstdint>
#include <QVector>

struct WaveFrameLight {
  uint64_t timestamp_us {0};
  std::vector<uint16_t> samples_u16;
  uint32_t pps_flag {0};
  uint64_t time_last_pps {0};
  bool is_flag2 {false};
  int adjust_marker_sample {-1};
  double adjust_marker_ratio {0.0};
  int bit_depth {16};
};

void draw_multi_device_waveform_light(
  QCustomPlot* plot,
  const std::map<std::string, std::vector<WaveFrameLight>>& allDeviceData
);

QVector<double> apply_waveform_lowpass(const QVector<double>& data,
                                        double cutoff,
                                        double sampleRate,
                                        int order = 4);
