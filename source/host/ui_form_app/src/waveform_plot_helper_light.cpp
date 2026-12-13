#include "waveform_plot_helper_light.h"
#include <QStringList>
#include <QPen>
#include <QVector>
#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QSharedPointer>
#include <QBrush>
#include <QColor>
#include <QFont>
#include <limits>
#include <algorithm>
#include <cmath>
#include <QElapsedTimer>
#include <QAbstractButton>
#include <QLineEdit>
#include <QObject>
#include <QVariant>
#include <QEvent>
#include <QWheelEvent>
#include <QRegularExpression>
#include "low_power_mode.h"

namespace {

// Keep a high safety ceiling, but never truncate ordinary dense-array runs.
// The receive cache uses the same 128-device ceiling.
constexpr size_t kMaxDrawDevices = 128;
// A screen cannot resolve 50k vertices per channel.  Keep enough detail for
// zooming while bounding a 10+ channel refresh to a predictable cost.  The
// min/max envelope downsampler below preserves short vibration peaks.
constexpr int kMaxDrawPointsPerChannel = 16000;

static QString format_wave_channel_label(QString text)
{
  text = text.trimmed();
  if (text.isEmpty()) return QString();

  static const QRegularExpression batchUuidRe(
    QStringLiteral("^(?:0+)?dss-([0-9]{4,6})-[A-Za-z0-9_-]+-[pPeEbB]-([0-9]{6})(?:\\s*\\(\\s*[0-9A-Fa-f]{6}\\s*\\))?$"));
  const QRegularExpressionMatch match = batchUuidRe.match(text);
  if (match.hasMatch()) {
    return match.captured(1) + QStringLiteral("-") + match.captured(2);
  }

  static const QRegularExpression suffixRe(QStringLiteral("^[0-9A-Fa-f]{6}$"));
  if (suffixRe.match(text).hasMatch()) return text.toUpper();
  return text;
}

struct WaveSnrStats {
  double signalPeak = 0.0;
  double noisePeak = 0.0;
  double ratio = 0.0;
  double staticOffset = 0.0;
  bool valid = false;
};

static double median_value(QVector<double> values)
{
  if (values.isEmpty()) return 0.0;
  const int mid = values.size() / 2;
  std::nth_element(values.begin(), values.begin() + mid, values.end());
  double med = values[mid];
  if ((values.size() % 2) == 0 && mid > 0) {
    std::nth_element(values.begin(), values.begin() + mid - 1, values.end());
    med = 0.5 * (med + values[mid - 1]);
  }
  return med;
}

static double static_offset_value(const QVector<double>& ys)
{
  QVector<double> finite;
  finite.reserve(ys.size());
  for (double y : ys) {
    if (std::isfinite(y)) finite.push_back(y);
  }
  return finite.isEmpty() ? 0.0 : std::abs(median_value(finite));
}

// Normalize one decoded packet independently.  Do not reuse a factor from
// another packet: packet amplitudes may legitimately differ.  A zero packet
// is already normalized and must remain zero; every non-zero packet, even a
// very small one, is scaled by its own finite max-absolute sample.
static void normalize_wave_packet(QVector<double>* samples)
{
  if (!samples || samples->isEmpty()) return;

  double max_abs = 0.0;
  bool has_finite = false;
  for (const double value : *samples) {
    if (!std::isfinite(value)) continue;
    has_finite = true;
    max_abs = std::max(max_abs, std::abs(value));
  }
  if (!has_finite || !(max_abs > 0.0) || !std::isfinite(max_abs)) return;

  for (double& value : *samples) {
    if (std::isfinite(value)) value /= max_abs;
  }
}

static WaveSnrStats calculate_wave_snr_stats(const QVector<double>& ys, double sampleRate)
{
  WaveSnrStats stats;
  if (ys.size() < 8) return stats;

  QVector<double> finite;
  finite.reserve(ys.size());
  for (double y : ys) {
    if (std::isfinite(y)) finite.push_back(y);
  }
  if (finite.size() < 8) return stats;

  const double baseline = median_value(finite);
  QVector<double> amp;
  amp.reserve(finite.size());
  double signalPeak = 0.0;
  for (double y : finite) {
    const double a = std::abs(y - baseline);
    amp.push_back(a);
    signalPeak = std::max(signalPeak, a);
  }
  if (!(signalPeak > 0.0)) return stats;

  const double noiseFloor = median_value(amp);
  QVector<double> absDevFromNoise;
  absDevFromNoise.reserve(amp.size());
  for (double a : amp) absDevFromNoise.push_back(std::abs(a - noiseFloor));
  const double mad = median_value(absDevFromNoise);

  const double robustSigma = 1.4826 * mad;
  double signalThreshold = noiseFloor + std::max(6.0 * robustSigma, noiseFloor * 4.0);
  signalThreshold = std::max(signalThreshold, signalPeak * 0.20);

  QVector<char> signalMask(amp.size(), 0);
  bool hasSignalRegion = false;
  int padSamples = 16;
  const int sampleCount = static_cast<int>(amp.size());
  if (sampleRate > 1.0) {
    padSamples = static_cast<int>(std::round(sampleRate * 0.01)); // 10 ms around each burst
    padSamples = std::max(16, std::min(padSamples, sampleCount / 10));
  }
  for (int i = 0; i < sampleCount; ++i) {
    if (amp[i] < signalThreshold) continue;
    hasSignalRegion = true;
    const int l = std::max(0, i - padSamples);
    const int r = std::min(sampleCount - 1, i + padSamples);
    for (int k = l; k <= r; ++k) signalMask[k] = 1;
  }

  double noisePeak = 0.0;
  int noiseCount = 0;
  for (int i = 0; i < sampleCount; ++i) {
    if (hasSignalRegion && signalMask[i]) continue;
    noisePeak = std::max(noisePeak, amp[i]);
    ++noiseCount;
  }
  if (noiseCount == 0) {
    noisePeak = noiseFloor;
  }

  stats.signalPeak = signalPeak;
  stats.noisePeak = noisePeak;
  stats.ratio = (noisePeak > 1e-12) ? (signalPeak / noisePeak) : 0.0;
  stats.staticOffset = std::abs(baseline);
  stats.valid = true;
  return stats;
}

static QString format_peak_value(double value)
{
  const double absValue = std::abs(value);
  if (absValue >= 1000.0) return QString::number(value, 'f', 0);
  if (absValue >= 10.0) return QString::number(value, 'f', 1);
  if (absValue >= 1.0) return QString::number(value, 'f', 3);
  return QString::number(value, 'g', 3);
}

static QString format_snr_label(const WaveSnrStats& stats)
{
  if (!stats.valid) return QString();
  return QStringLiteral("信号最大幅度:%1  静态噪音最大幅度:%2  信噪比:%3倍  静态偏移:%4")
    .arg(format_peak_value(stats.signalPeak))
    .arg(format_peak_value(stats.noisePeak))
    .arg(stats.ratio, 0, 'f', 1)
    .arg(format_peak_value(stats.staticOffset));
}

static QString format_snr_label_english(const WaveSnrStats& stats)
{
  if (!stats.valid) return QString();
  return QStringLiteral("Signal peak=%1  Noise peak=%2  SNR=%3x  Static offset=%4")
    .arg(format_peak_value(stats.signalPeak))
    .arg(format_peak_value(stats.noisePeak))
    .arg(stats.ratio, 0, 'f', 1)
    .arg(format_peak_value(stats.staticOffset));
}

class WavePlotInteractionFilter : public QObject {
public:
  explicit WavePlotInteractionFilter(QCustomPlot* plot)
    : QObject(plot), plot_(plot)
  {
  }

protected:
  bool eventFilter(QObject* watched, QEvent* event) override
  {
    if (!plot_ || watched != plot_) return QObject::eventFilter(watched, event);

    if (event->type() == QEvent::Wheel) {
      const auto* wheelEvent = static_cast<QWheelEvent*>(event);
      const bool paused = plot_->property("paused").toBool();
      if (paused) {
        const bool ctrlPressed = wheelEvent->modifiers().testFlag(Qt::ControlModifier);
        plot_->axisRect()->setRangeZoom(ctrlPressed ? Qt::Horizontal : (Qt::Horizontal | Qt::Vertical));
      } else {
        plot_->axisRect()->setRangeZoom(Qt::Horizontal);
      }
      return QObject::eventFilter(watched, event);
    }

    if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::Enter) {
      const bool paused = plot_->property("paused").toBool();
      plot_->axisRect()->setRangeDrag(Qt::Horizontal | Qt::Vertical);
      plot_->axisRect()->setRangeZoom(paused ? (Qt::Horizontal | Qt::Vertical) : Qt::Horizontal);
    }
    return QObject::eventFilter(watched, event);
  }

private:
  QCustomPlot* plot_;
};

} // namespace

// Legacy RC filters kept intact for quick rollback.
#if 0
// 轻量版内置滤波实现（参考 wave_seismic_cpp_1220/src/filter_helper.cpp）
// 简单Butterworth低通（一阶RC近似）
static inline QVector<double> lp_filter_single(const QVector<double>& data, double cutoff, double sampleRate, int order = 4)
{
  if (data.isEmpty() || cutoff <= 0.0 || sampleRate <= 0.0 || cutoff >= sampleRate/2.0) return data;
  const int N = data.size();
  QVector<double> out(N);
  const double dt = 1.0 / sampleRate;
  const double RC = 1.0 / (2.0 * 3.14159265358979323846 * cutoff);
  const double alpha = dt / (RC + dt);
  out[0] = data[0];
  for (int i=1;i<N;++i) out[i] = out[i-1] + alpha * (data[i] - out[i-1]);
  return out;
}

// 简单Butterworth高通（一阶RC近似）
// 高通（参考 wave 工程 butterworthHighpass 的实现）
static inline QVector<double> butterworthHighpass_single(const QVector<double>& data, double cutoff, double sampleRate, int order = 4)
{
  if (data.isEmpty() || cutoff <= 0.0 || sampleRate <= 0.0 || cutoff >= sampleRate / 2.0) return data;
  const int N = data.size();
  QVector<double> filtered(N);
  const double dt = 1.0 / sampleRate;
  const double RC = 1.0 / (2.0 * 3.14159265358979323846 * cutoff);
  const double alpha = RC / (RC + dt);
  filtered[0] = data[0];
  for (int i = 1; i < N; ++i) {
    filtered[i] = alpha * (filtered[i - 1] + data[i] - data[i - 1]);
  }
  return filtered;
}

// 带通：先高通后低通
static inline QVector<double> bp_filter_single(const QVector<double>& data, double lowcut, double highcut, double sampleRate, int order = 4)
{
  if (data.isEmpty() || lowcut <= 0.0 || highcut <= 0.0 || sampleRate <= 0.0 || lowcut >= highcut || highcut >= sampleRate/2.0) return data;
  return lp_filter_single(butterworthHighpass_single(data, lowcut, sampleRate, order), highcut, sampleRate, order);
}
#endif

// Digital Butterworth implementation. The cutoff is pre-warped with tan(),
// and an Nth-order response is formed from stable first/second-order sections.
// This replaces the old first-order RC approximation while preserving the
// original function names and call sites.
enum class ButterworthMode { Lowpass, Highpass };

static QVector<double> apply_first_order_butterworth(const QVector<double>& data,
                                                      double cutoff,
                                                      double sampleRate,
                                                      ButterworthMode mode)
{
  if (data.isEmpty()) return data;
  const double k = std::tan(3.14159265358979323846 * cutoff / sampleRate);
  const double norm = 1.0 / (1.0 + k);
  const double b0 = mode == ButterworthMode::Lowpass ? k * norm : norm;
  const double b1 = mode == ButterworthMode::Lowpass ? b0 : -norm;
  const double a1 = (k - 1.0) * norm;
  QVector<double> output(data.size());
  double x1 = data.front();
  double y1 = mode == ButterworthMode::Lowpass ? data.front() : 0.0;
  for (int i = 0; i < data.size(); ++i) {
    const double x0 = data[i];
    const double y0 = b0 * x0 + b1 * x1 - a1 * y1;
    output[i] = y0;
    x1 = x0;
    y1 = y0;
  }
  return output;
}

static QVector<double> apply_biquad_butterworth(const QVector<double>& data,
                                                 double cutoff,
                                                 double sampleRate,
                                                 double q,
                                                 ButterworthMode mode)
{
  if (data.isEmpty()) return data;
  const double k = std::tan(3.14159265358979323846 * cutoff / sampleRate);
  const double k2 = k * k;
  const double norm = 1.0 / (1.0 + k / q + k2);
  const double b0 = mode == ButterworthMode::Lowpass ? k2 * norm : norm;
  const double b1 = mode == ButterworthMode::Lowpass ? 2.0 * b0 : -2.0 * norm;
  const double b2 = b0;
  const double a1 = 2.0 * (k2 - 1.0) * norm;
  const double a2 = (1.0 - k / q + k2) * norm;

  QVector<double> output(data.size());
  double x1 = data.front();
  double x2 = data.front();
  double y1 = mode == ButterworthMode::Lowpass ? data.front() : 0.0;
  double y2 = y1;
  for (int i = 0; i < data.size(); ++i) {
    const double x0 = data[i];
    const double y0 = b0 * x0 + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
    output[i] = y0;
    x2 = x1;
    x1 = x0;
    y2 = y1;
    y1 = y0;
  }
  return output;
}

static QVector<double> butterworth_filter(const QVector<double>& data,
                                           double cutoff,
                                           double sampleRate,
                                           int order,
                                           ButterworthMode mode)
{
  if (data.isEmpty() || cutoff <= 0.0 || sampleRate <= 0.0 || cutoff >= sampleRate / 2.0) return data;
  order = std::max(1, std::min(order, 10));
  QVector<double> output = data;
  if ((order % 2) != 0) {
    output = apply_first_order_butterworth(output, cutoff, sampleRate, mode);
  }
  const int biquadCount = order / 2;
  for (int section = 0; section < biquadCount; ++section) {
    const double angle = (2.0 * section + 1.0) * 3.14159265358979323846 / (2.0 * order);
    const double q = 1.0 / (2.0 * std::sin(angle));
    output = apply_biquad_butterworth(output, cutoff, sampleRate, q, mode);
  }
  return output;
}

static inline QVector<double> lp_filter_single(const QVector<double>& data, double cutoff, double sampleRate, int order = 4)
{
  Q_UNUSED(order);
  // Restored legacy one-pole RC low-pass implementation.  This is the
  // algorithm that was previously kept in the #if 0 rollback block above.
  if (data.isEmpty() || cutoff <= 0.0 || sampleRate <= 0.0 || cutoff >= sampleRate / 2.0) return data;
  const double dt = 1.0 / sampleRate;
  const double rc = 1.0 / (2.0 * 3.14159265358979323846 * cutoff);
  const double alpha = dt / (rc + dt);
  QVector<double> output(data.size());
  output[0] = data[0];
  for (int i = 1; i < data.size(); ++i) {
    output[i] = output[i - 1] + alpha * (data[i] - output[i - 1]);
  }
  return output;
}

QVector<double> apply_waveform_lowpass(const QVector<double>& data,
                                       double cutoff,
                                       double sampleRate,
                                       int order)
{
  return lp_filter_single(data, cutoff, sampleRate, order);
}

static inline QVector<double> butterworthHighpass_single(const QVector<double>& data, double cutoff, double sampleRate, int order = 4)
{
  return butterworth_filter(data, cutoff, sampleRate, order, ButterworthMode::Highpass);
}

// Band-pass = Butterworth high-pass at lowcut followed by Butterworth low-pass
// at highcut. Both stages use the selected order and the same measured rate.
static inline QVector<double> bp_filter_single(const QVector<double>& data, double lowcut, double highcut, double sampleRate, int order = 4)
{
  if (data.isEmpty() || lowcut <= 0.0 || highcut <= lowcut || sampleRate <= 0.0 || highcut >= sampleRate / 2.0) return data;
  return lp_filter_single(
      butterworthHighpass_single(data, lowcut, sampleRate, order),
      highcut, sampleRate, order);
}

// 维纳滤波（简化版，窗口内局部均值/方差估计）
static inline QVector<double> wiener_filter_single(const QVector<double>& data, double strength = 1.0, int windowSize = 5)
{
  if (data.isEmpty()) return data;
  if (windowSize < 1) windowSize = 1;
  const int N = data.size();
  QVector<double> out(N);
  const int half = windowSize/2;
  QVector<double> means(N), vars(N);
  const double wsize = static_cast<double>(windowSize);
  for (int i=0;i<N;++i){
    double s=0.0, s2=0.0;
    for (int w=0; w<windowSize; ++w){
      int idx = i - half + w; if (idx < 0) idx = 0; if (idx >= N) idx = N-1;
      const double v = data[idx]; s += v; s2 += v*v;
    }
    const double m = s / wsize; means[i] = m; vars[i] = std::max(0.0, (s2 / wsize) - m*m);
  }
  double noise = 0.0; for (int i=0;i<N;++i) noise += vars[i]; noise = (noise / std::max(1, N)) * strength;
  const double eps = 1e-12; if (noise < eps) noise = eps;
  for (int i=0;i<N;++i){
    const double m = means[i]; const double v = vars[i];
    if (v < noise) out[i] = m; else {
      const double denom = (v > eps) ? v : eps;
      out[i] = m + (data[i] - m) * (1.0 - noise/denom);
    }
  }
  return out;
}

void draw_multi_device_waveform_light(
  QCustomPlot* plot,
  const std::map<std::string, std::vector<WaveFrameLight>>& allDeviceData
){
  if (!plot) return;
  if (allDeviceData.empty()){
    plot->clearItems();
    plot->clearGraphs();
    plot->replot();
    return;
  }
  // 读取UI勾选：是否按24位数据格式绘图（控件名 bit24Check）
  bool is24bitMode = false;
  if (plot->window()){
    if (auto chk = plot->window()->findChild<QCheckBox*>(QStringLiteral("bit24Check"))){
      is24bitMode = chk->isChecked();
    }
    // 其他控制：归一化/采样平均/滤波/维纳/数字平均/带通/速度模式
    // 仅读取状态与参数，连接暂停/刷新按钮行为
  }

  // 读取其他控制参数
  if (!is24bitMode) {
    for (const auto& device : allDeviceData) {
      for (const auto& frame : device.second) {
        if (frame.bit_depth == 24) {
          is24bitMode = true;
          break;
        }
      }
      if (is24bitMode) break;
    }
  }

  bool normalizeEnabled = false;
  // 采样平均：与参考工程一致，若控件不存在则默认开启
  bool avgEnabled = true; int avgWindow = 0;
  bool lpEnabled = false; double lpCutoff = 0.0;
  bool hpEnabled = false; double hpCutoff = 0.0;
  bool lpValueProvided = false;
  bool hpValueProvided = false;
  bool bpEnabled = false; double bpLow = 0.0, bpHigh = 0.0;
  int filterOrder = 4;
  bool wienerEnabled = false; double wStrength = 0.0; int wWindow = 0;
  bool numAvgEnabled = false;
  bool speedModeEnabled = false;
  bool showAmplitude = true;
  bool showSignalParameters = true;
  bool englishWaveform = false;
  bool autoScaleEachChannel = false;
  double autoScaleFactor = 1.0;
  const bool showAdjustMarker = plot->property("show_adjust_marker").toBool();
  if (plot->window()){
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("normalizeCheck"))) normalizeEnabled = c->isChecked();
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("avgCheck"))) { avgEnabled = c->isChecked(); }
    if (auto e = plot->window()->findChild<QLineEdit*>(QStringLiteral("avgWindowEdit"))) { bool ok=false; int v=e->text().toInt(&ok); if (ok && v>0) avgWindow=v; }
    // 低通：filterCheck + 低通参数 lowcutEdit
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("filterCheck"))) { lpEnabled = c->isChecked(); }
    if (auto e = plot->window()->findChild<QLineEdit*>(QStringLiteral("lowcutEdit"))) { bool ok=false; double v=e->text().toDouble(&ok); if (ok && v>0) { lpCutoff=v; lpValueProvided=true; } }
    // 高通：highpassCheck + 高通参数 highcutEdit（明确接入高通算法）
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("highpassCheck"))) { hpEnabled = c->isChecked(); }
    if (auto e = plot->window()->findChild<QLineEdit*>(QStringLiteral("highcutEdit"))) { bool ok=false; double v=e->text().toDouble(&ok); if (ok && v>0) { hpCutoff=v; hpValueProvided=true; } }
    if (auto e = plot->window()->findChild<QLineEdit*>(QStringLiteral("orderEdit"))) {
      bool ok = false;
      const int value = e->text().toInt(&ok);
      if (ok) filterOrder = std::max(1, std::min(value, 10));
    }
    lpEnabled = lpEnabled || lpValueProvided;
    hpEnabled = hpEnabled || hpValueProvided;
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("bandpassCheck"))) { bpEnabled = c->isChecked(); }
    // 带通使用 lowcutEdit/highcutEdit 两个参数
    if (bpEnabled){
      bpLow = lpCutoff; bpHigh = hpCutoff; if (!(bpLow>0.0 && bpHigh>bpLow)) bpEnabled=false;
    }
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("wienerCheck"))) { wienerEnabled = c->isChecked(); }
    if (auto e = plot->window()->findChild<QLineEdit*>(QStringLiteral("wienerStrengthEdit"))) { bool ok=false; double v=e->text().toDouble(&ok); if (ok && v>0.0) wStrength=v; }
    if (auto e = plot->window()->findChild<QLineEdit*>(QStringLiteral("wienerWindowEdit"))) { bool ok=false; int v=e->text().toInt(&ok); if (ok && v>0) wWindow=v; }
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("numAvgCheck"))) { numAvgEnabled = c->isChecked(); }
    // 参考工程对象名兼容：速度模式 speed_mode；数字平均 num_avg
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("speedModeCheck"))) { speedModeEnabled = c->isChecked(); }
    else if (auto c2 = plot->window()->findChild<QCheckBox*>(QStringLiteral("speed_mode"))) { speedModeEnabled = c2->isChecked(); }
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("showAmplitudeCheck"))) { showAmplitude = c->isChecked(); }
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("showSignalParametersCheck"))) { showSignalParameters = c->isChecked(); }
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("englishWaveformCheck"))) { englishWaveform = c->isChecked(); }
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("numAvgCheck"))) { numAvgEnabled = c->isChecked(); }
    else if (auto c2 = plot->window()->findChild<QCheckBox*>(QStringLiteral("num_avg"))) { numAvgEnabled = c2->isChecked(); }
    if (auto c = plot->window()->findChild<QCheckBox*>(QStringLiteral("waveAutoScaleCheck"))) {
      autoScaleEachChannel = c->isChecked();
    }
    if (auto spin = plot->window()->findChild<QDoubleSpinBox*>(QStringLiteral("waveAutoScaleFactorSpin"))) {
      autoScaleFactor = std::clamp(spin->value(), 0.1, 5.0);
    }
  }

  // 暂停/刷新按钮：仅在首次连接时设置一次
  if (!plot->property("wave_controls_wired").toBool() && plot->window()){
    if (auto btn = plot->window()->findChild<QAbstractButton*>(QStringLiteral("pauseBtn"))){
      QObject::connect(btn, &QAbstractButton::clicked, plot, [plot](){
        const bool paused = plot->property("paused").toBool();
        plot->setProperty("paused", !paused);
        // 记录/恢复当前窗口范围
        const auto xr = plot->xAxis->range();
        plot->setProperty("hold_left", xr.lower);
        plot->setProperty("hold_right", xr.upper);
        // 立即应用暂停视图
        plot->xAxis->setRange(xr.lower, xr.upper);
        plot->replot();
      });
    }
    // 兼容对象名 "pause"
    if (auto btn2 = plot->window()->findChild<QAbstractButton*>(QStringLiteral("pause"))){
      QObject::connect(btn2, &QAbstractButton::clicked, plot, [plot](){
        const bool paused = plot->property("paused").toBool();
        plot->setProperty("paused", !paused);
        const auto xr = plot->xAxis->range();
        plot->setProperty("hold_left", xr.lower);
        plot->setProperty("hold_right", xr.upper);
        plot->xAxis->setRange(xr.lower, xr.upper);
        plot->replot();
      });
    }
    if (auto btn = plot->window()->findChild<QAbstractButton*>(QStringLiteral("refreshBtn"))){
      QObject::connect(btn, &QAbstractButton::clicked, plot, [plot](){
        // 触发立即重锚到最新窗口
        plot->setProperty("force_refresh", true);
        // 取消暂停并重绘
        plot->setProperty("paused", false);
        plot->replot();
      });
    }
    // 兼容对象名 "refresh"
    if (auto btn3 = plot->window()->findChild<QAbstractButton*>(QStringLiteral("refresh"))){
      QObject::connect(btn3, &QAbstractButton::clicked, plot, [plot](){
        plot->setProperty("force_refresh", true);
        plot->setProperty("paused", false);
        plot->replot();
      });
    }
    plot->setInteraction(QCP::iRangeDrag, true);
    plot->setInteraction(QCP::iRangeZoom, true);
    plot->axisRect()->setRangeDrag(Qt::Horizontal | Qt::Vertical);
    plot->axisRect()->setRangeZoom(Qt::Horizontal);
    QObject::connect(plot->xAxis,
                     static_cast<void (QCPAxis::*)(const QCPRange&)>(&QCPAxis::rangeChanged),
                     plot,
                     [plot](const QCPRange& range){
      if (!plot->property("paused").toBool()) return;
      plot->setProperty("hold_left", range.lower);
      plot->setProperty("hold_right", range.upper);
    });
    plot->installEventFilter(new WavePlotInteractionFilter(plot));
    plot->setProperty("wave_controls_wired", true);
  }
  // 读取每帧“有效样本数/包时长”映射（由 AppWindow 注入）
  // eff24_by_ts: ip -> (timestamp_us_str -> samples_effective)
  // pktms_by_ts: ip -> (timestamp_us_str -> packet_time_ms)
  const QVariantMap effAll = plot->property("eff24_by_ts").toMap();
  const QVariantMap pktAll = plot->property("pktms_by_ts").toMap();
  // 读取 IP->UUID 后缀映射，用于每通道标签显示
  const QVariantMap uuidByIp = plot->property("uuid_by_ip").toMap();
  const QVariantMap uuidDisplayByIp = plot->property("uuid_display_by_ip").toMap();
  const QVariantMap waveformMetaByIp = plot->property("waveform_meta_by_ip").toMap();
  // 统计全局最早/最晚时间戳
  uint64_t min_ts = std::numeric_limits<uint64_t>::max();
  uint64_t max_ts = 0;
  std::vector<uint64_t> latestTsByDevice;
  latestTsByDevice.reserve(allDeviceData.size());
  for (const auto& dev : allDeviceData){
    uint64_t deviceLatest = 0;
    for (const auto& fr : dev.second){
      min_ts = std::min(min_ts, fr.timestamp_us);
      max_ts = std::max(max_ts, fr.timestamp_us);
      deviceLatest = std::max(deviceLatest, fr.timestamp_us);
    }
    if (deviceLatest > 0) latestTsByDevice.push_back(deviceLatest);
  }
  if (min_ts==std::numeric_limits<uint64_t>::max()){
    // 没有可用时间戳，清空并返回
    plot->clearItems();
    plot->clearGraphs();
    plot->replot();
    return;
  }
  // One device with a corrupt/future timestamp must not drag every other
  // channel out of the five-second view. Follow the freshest device that is
  // within five seconds of the fleet median; single-device mode is unchanged.
  if (latestTsByDevice.size() >= 3u) {
    std::sort(latestTsByDevice.begin(), latestTsByDevice.end());
    const uint64_t medianTs = latestTsByDevice[latestTsByDevice.size() / 2u];
    constexpr uint64_t kFleetTimestampToleranceUs = 5ull * 1000000ull;
    uint64_t robustMaxTs = medianTs;
    for (const uint64_t timestamp : latestTsByDevice) {
      const uint64_t delta = timestamp >= medianTs ? timestamp - medianTs : medianTs - timestamp;
      if (delta <= kFleetTimestampToleranceUs) robustMaxTs = std::max(robustMaxTs, timestamp);
    }
    max_ts = robustMaxTs;
  }
  // 绝对秒
  double minAbs = (double)min_ts / 1e6;
  // 配置：预滚动秒数与窗口秒数
  double preRollSec = plot->property("preroll_sec").toDouble();
  if (!(preRollSec > 0.0)) preRollSec = 2.0; // 默认前推2秒
  const double windowSec = 5.0; // Keep the real-time visible window at five seconds.
  // 初始化时间锚点（仅在首次绘制或未设置时），锚点 = 最小时间 - 预滚动
  QVariant vAnchorStart = plot->property("time_anchor_start_sec");
  QVariant vAnchorElapsed0 = plot->property("time_anchor_elapsed0_ms");
  static QElapsedTimer sMonoTimer;
  if (!sMonoTimer.isValid()) sMonoTimer.start();
  const qint64 nowMsMono = sMonoTimer.elapsed();
  if (!vAnchorStart.isValid() || !vAnchorElapsed0.isValid()){
    const double anchorStart = minAbs - preRollSec;
    plot->setProperty("time_anchor_start_sec", anchorStart);
    plot->setProperty("time_anchor_elapsed0_ms", nowMsMono);
    vAnchorStart = anchorStart;
    vAnchorElapsed0 = nowMsMono;
  }
  const double anchorStartSec = vAnchorStart.toDouble();
  const qint64 anchorElapsed0 = vAnchorElapsed0.toLongLong();
  double deltaSec       = (nowMsMono > anchorElapsed0) ? (double)(nowMsMono - anchorElapsed0)/1000.0 : 0.0;
  if (plot->property("paused").toBool()){
    // 暂停：冻结滚动；保持当前窗口不变
    deltaSec = deltaSec; // no-op，保持现值（锚点不变）
  }
  double startX         = anchorStartSec + deltaSec;
  const double latestAbs      = (double)max_ts / 1e6;
  if (plot->property("force_refresh").toBool()){
    // 立即跳到最新窗口
    const double newAnchor = std::max(latestAbs - windowSec, minAbs);
    plot->setProperty("time_anchor_start_sec", newAnchor);
    plot->setProperty("time_anchor_elapsed0_ms", nowMsMono);
    plot->setProperty("force_refresh", false);
    startX = newAnchor;
  }
  // 若窗口已明显落后于最新数据（例如超过0.5s），则重置锚点到“最新-窗口”以跟随
  if (latestAbs > startX + windowSec + 0.5){
    const double newAnchor = latestAbs - windowSec;
    plot->setProperty("time_anchor_start_sec", newAnchor);
    // 重新基准化单调计时器，避免突增后的滚动速度偏差（使用同一计时器）
    plot->setProperty("time_anchor_elapsed0_ms", nowMsMono);
    startX = newAnchor;
  }
  double visibleLeft = startX;
  double visibleRight = startX + windowSec;
  if (plot->property("paused").toBool()) {
    const double holdLeft = plot->property("hold_left").toDouble();
    const double holdRight = plot->property("hold_right").toDouble();
    if (holdRight > holdLeft) {
      visibleLeft = holdLeft;
      visibleRight = holdRight;
    }
  }
  // Keep ten seconds before the visible range for IIR settling, but do not
  // repeatedly filter the full one-minute receive cache on every repaint.
  constexpr double kFilterWarmupSec = 10.0;
  constexpr double kFutureFrameMarginSec = 2.0;
  const double processingLeft = visibleLeft - kFilterWarmupSec;
  const double processingRight = visibleRight + kFutureFrameMarginSec;
  auto onlineProp = plot->property("online_ips");
  QStringList online = onlineProp.isValid()? onlineProp.toStringList() : QStringList();
  // 构建每设备 x/y（低功耗模式勾选时仅保留一台设备）
  std::vector<std::string> orderedKeys = select_wave_devices_by_power_mode(plot, allDeviceData, online);
  if (orderedKeys.size() > kMaxDrawDevices) {
    orderedKeys.resize(kMaxDrawDevices);
  }
  const int channelCount = (int)orderedKeys.size();
  if (channelCount <= 0){
    plot->clearItems();
    plot->clearGraphs();
    plot->replot();
    return;
  }
  struct ChannelSegment { int startIndex=0; int length=0; QColor color; };
  struct Channel { QVector<double> xs; QVector<double> ys; QString label; QString gainText; QString rText; QString cText; double baseY=0.0; double sr=2000.0; double rateSamples=0.0; double rateDurationSec=0.0; WaveSnrStats snr; std::vector<ChannelSegment> segments; QVector<int> markerIndices; QVector<double> markerRatios; };
  constexpr uint64_t kPpsGapThresholdUs = 60ull * 1000000ull;
  auto color_for_pps_flag = [](uint32_t ppsFlag){
    switch (ppsFlag) {
      case 1u: return QColor(0, 102, 204);
      case 2u: return QColor(245, 130, 32);
      case 3u: return QColor(46, 160, 67);
      case 0u:
      default: return QColor(128, 128, 128);
    }
  };
  auto display_color_for_frame = [&](const WaveFrameLight& frame, uint64_t prevLastPps, uint32_t prevPpsFlag, bool hasPrevLastPps){
    if (!frame.is_flag2) return QColor(Qt::blue);
    const QColor currentBase = color_for_pps_flag(frame.pps_flag);
    if (!hasPrevLastPps || frame.time_last_pps == 0 || prevLastPps == 0) return currentBase;
    const uint64_t gapUs = (frame.time_last_pps >= prevLastPps) ? (frame.time_last_pps - prevLastPps) : (prevLastPps - frame.time_last_pps);
    if (gapUs <= kPpsGapThresholdUs) return currentBase;
    return color_for_pps_flag(prevPpsFlag).lighter(160);
  };
  std::vector<Channel> chs(channelCount);
  double yOffsetStep = is24bitMode ? 4.0 : 2000.0; // 24位以电压[-2,2]，每通道间距4.0
  if (speedModeEnabled) yOffsetStep = 0.0; // 速度模式：不分层叠加，统一基线
  std::map<std::string, double> device_sr; // 简单采样率估计
  std::map<std::string, uint64_t> device_prev_ts;
  std::map<std::string, size_t> device_prev_count;
  for (int idx=0; idx<channelCount; ++idx){
    const std::string& devIp = orderedKeys[idx];
    const auto& frames = allDeviceData.at(devIp);
    // 多通道标签显示“日期批次-UUID后缀”，例如 0717-000227。
    QString chLabel = format_wave_channel_label(
      uuidDisplayByIp.value(QString::fromStdString(devIp)).toString());
    if (chLabel.isEmpty()) {
      chLabel = format_wave_channel_label(
        uuidByIp.value(QString::fromStdString(devIp)).toString());
    }
    if (chLabel.isEmpty()) chLabel = QString::fromStdString(devIp);
    auto &ch = chs[idx]; ch.label = chLabel;
    const QVariantMap channelMeta = waveformMetaByIp.value(QString::fromStdString(devIp)).toMap();
    ch.gainText = channelMeta.value(QStringLiteral("gain"), QStringLiteral("未获取")).toString();
    ch.rText = channelMeta.value(QStringLiteral("r"), QStringLiteral("未获取")).toString();
    ch.cText = channelMeta.value(QStringLiteral("c"), QStringLiteral("未获取")).toString();
    double yBase = speedModeEnabled ? 0.0 : (is24bitMode ? (idx * yOffsetStep) : ((channelCount - 1 - idx) * yOffsetStep));
    ch.baseY = yBase;
    uint64_t prevLastPps = 0u;
    uint32_t prevPpsFlag = 0u;
    bool hasPrevLastPps = false;
    for (const auto& fr : frames){
      // Keep the recent one-minute live window.  The receive cache also keeps
      // approximately one minute of frames, while this timestamp guard keeps
      // delayed/out-of-order packets from extending the visible range.
      if (max_ts > fr.timestamp_us && max_ts - fr.timestamp_us > 60ull * 1000000ull) continue;
      uint64_t ts = fr.timestamp_us; const auto& v = fr.samples_u16; size_t n = v.size();
      const double t0 = static_cast<double>(ts) / 1e6;
      const QString frameIpKey = QString::fromStdString(devIp);
      const QString frameTsKey = QString::number(ts);
      const double framePacketMs = pktAll.value(frameIpKey).toMap().value(frameTsKey).toDouble();
      const double frameDurationSec = framePacketMs > 0.0 ? framePacketMs / 1000.0 : 1.0;
      if (t0 + frameDurationSec < processingLeft || t0 > processingRight) continue;
      const QColor frameColor = display_color_for_frame(fr, prevLastPps, prevPpsFlag, hasPrevLastPps);
      // 采用绝对时间（Epoch 秒）作为 X 轴，让时间前滚
      // ADC nominal interval is 500 us (2000 Hz). DAT2 effective-point and
      // packet-duration metadata below override this nominal fallback.
      double sr = device_sr.count(devIp)? device_sr[devIp] : 2000.0;
      if (device_prev_ts.count(devIp)){
        uint64_t ts_prev = device_prev_ts[devIp]; size_t n_prev = device_prev_count[devIp];
        double dt = (double)(ts - ts_prev)/1e6;
        if (dt>0 && n_prev>0){
          double words = static_cast<double>(n_prev);
          double samples = is24bitMode ? (words/2.0) : words;
          double est = samples/dt;
          if (est>=500.0 && est<=100000.0) sr = est;
        }
      }
      device_sr[devIp] = sr;
      if (is24bitMode){
        // v存放为(high16, low16)对，组合为24位补码后换算为电压
        const float v_ref = 2.048f; const int gain = 1;
        // 本帧24位样本总数与有效样本数
        const size_t n24_total = (n>=2)? (n/2) : 0;
        size_t n24_effective = n24_total;
        // 查找有效样本数
        {
          const QString ipKey = QString::fromStdString(devIp);
          const QString tsKey = QString::number(ts);
          const QVariantMap effIp = effAll.value(ipKey).toMap();
          const qlonglong effVal = effIp.value(tsKey).toLongLong();
          if (effVal > 0) n24_effective = std::min<size_t>(n24_total, static_cast<size_t>(effVal));
        }
        // 若有包时长信息，用 有效样本数/包时长 计算该帧采样率
        {
          const QString ipKey = QString::fromStdString(devIp);
          const QString tsKey = QString::number(ts);
          const QVariantMap pktIp = pktAll.value(ipKey).toMap();
          const double pkt_ms = pktIp.value(tsKey).toDouble();
          if (pkt_ms > 0.0 && n24_effective > 0) {
            const double packetDurationSec = pkt_ms / 1000.0;
            sr = static_cast<double>(n24_effective) / packetDurationSec;
            ch.rateSamples += static_cast<double>(n24_effective);
            ch.rateDurationSec += packetDurationSec;
            device_sr[devIp] = sr; // 更新设备采样率估计
          }
        }
        // 先解码到临时向量，便于做“每包归一化”
        QVector<double> tmpY; tmpY.reserve((int)n24_effective);
        QVector<double> tmpX; tmpX.reserve((int)n24_effective);
        size_t sample_idx = 0;
        const size_t words_to_use = n24_effective * 2;
        const int startIndex = ch.xs.size();
        for (size_t i=0; i+1<n && i<words_to_use; i+=2){
          uint32_t combined = ((uint32_t)v[i] << 16) | (uint32_t)v[i+1];
          int32_t raw24 = static_cast<int32_t>(combined & 0xFFFFFF);
          if (raw24 & 0x800000) raw24 |= 0xFF000000; // 符号扩展到32位
          double voltage = (static_cast<double>(raw24) / static_cast<double>(1u<<23)) * (v_ref / gain);
          double x = t0 + static_cast<double>(sample_idx) / sr;
          tmpX.push_back(x); tmpY.push_back(voltage);
          ++sample_idx;
        }
        if (normalizeEnabled) normalize_wave_packet(&tmpY);
        ch.xs += tmpX; ch.ys += tmpY;
        if (!tmpX.isEmpty()) ch.segments.push_back(ChannelSegment{startIndex, static_cast<int>(tmpX.size()), frameColor});
        if (showAdjustMarker && fr.adjust_marker_sample >= 0 && fr.adjust_marker_sample < tmpX.size()) {
          ch.markerIndices.push_back(startIndex + fr.adjust_marker_sample);
          ch.markerRatios.push_back(fr.adjust_marker_ratio);
        }
        device_prev_ts[devIp] = ts; device_prev_count[devIp] = n; // 记录本帧 words 数
      }else{
        // 16/18位：同样支持每包归一化（按绝对最大值）
        QVector<double> tmpY; tmpY.reserve((int)n);
        QVector<double> tmpX; tmpX.reserve((int)n);
        // 若后端提供包时长信息，使用 n/packet_ms 作为该帧采样率，避免因跨帧时间戳不连续导致单帧被错误拉伸
        {
          const QString ipKey = QString::fromStdString(devIp);
          const QString tsKey = QString::number(ts);
          const QVariantMap pktIp = pktAll.value(ipKey).toMap();
          const double pkt_ms = pktIp.value(tsKey).toDouble();
          if (pkt_ms > 0.0 && n > 0) {
            const double packetDurationSec = pkt_ms / 1000.0;
            double sr_frame = static_cast<double>(n) / packetDurationSec;
            // 合理范围约束，避免异常值影响绘图（与24位一致的界限）
            if (sr_frame >= 500.0 && sr_frame <= 100000.0) {
              sr = sr_frame;
              device_sr[devIp] = sr;
              ch.rateSamples += static_cast<double>(n);
              ch.rateDurationSec += packetDurationSec;
            }
          }
        }
        const int startIndex = ch.xs.size();
        for (size_t i=0;i<n;++i){
          const double val = static_cast<double>(v[i]);
          tmpX.push_back(t0 + i/sr); tmpY.push_back(val);
        }
        if (normalizeEnabled) normalize_wave_packet(&tmpY);
        ch.xs += tmpX; ch.ys += tmpY;
        if (!tmpX.isEmpty()) ch.segments.push_back(ChannelSegment{startIndex, static_cast<int>(tmpX.size()), frameColor});
        device_prev_ts[devIp] = ts; device_prev_count[devIp] = n;
      }
      if (fr.is_flag2 && fr.time_last_pps > 0) {
        prevLastPps = fr.time_last_pps;
        prevPpsFlag = fr.pps_flag;
        hasPrevLastPps = true;
      }
      ch.sr = sr;
    }
    // For concatenated DAT2 data, derive one filtering rate from all visible
    // packets: sum(effective points) / sum(packet durations). With a 1-second
    // packet this is the mean effective-point count (about 1930 Hz here).
    if (ch.rateDurationSec > 0.0 && ch.rateSamples > 0.0) {
      ch.sr = ch.rateSamples / ch.rateDurationSec;
    }
  }
  // Display downsampling must run after filtering. Filtering the old 16k-point
  // min/max envelope with the original ~1930 Hz rate distorted its cutoff.
  const auto downsampleForDisplay = [&chs]() {
  for (auto& ch : chs) {
    if (ch.xs.size() <= kMaxDrawPointsPerChannel || ch.xs.size() != ch.ys.size()) continue;
    const int bucketWidth = std::max(1, static_cast<int>((ch.xs.size() + (kMaxDrawPointsPerChannel / 2) - 1) /
                                                        (kMaxDrawPointsPerChannel / 2)));
    QVector<double> xsDown;
    QVector<double> ysDown;
    QVector<int> sourceIndices;
    xsDown.reserve(kMaxDrawPointsPerChannel);
    ysDown.reserve(kMaxDrawPointsPerChannel);
    sourceIndices.reserve(kMaxDrawPointsPerChannel);
    for (int begin = 0; begin < ch.xs.size(); begin += bucketWidth) {
      const int end = std::min(static_cast<int>(ch.xs.size()), begin + bucketWidth);
      int minIndex = begin;
      int maxIndex = begin;
      for (int i = begin + 1; i < end; ++i) {
        if (ch.ys[i] < ch.ys[minIndex]) minIndex = i;
        if (ch.ys[i] > ch.ys[maxIndex]) maxIndex = i;
      }
      const auto appendSource = [&](int index) {
        if (!sourceIndices.isEmpty() && sourceIndices.back() == index) return;
        sourceIndices.push_back(index);
        xsDown.push_back(ch.xs[index]);
        ysDown.push_back(ch.ys[index]);
      };
      if (minIndex <= maxIndex) {
        appendSource(minIndex);
        appendSource(maxIndex);
      } else {
        appendSource(maxIndex);
        appendSource(minIndex);
      }
    }
    QVector<int> markerIndicesDown;
    QVector<double> markerRatiosDown;
    for (int i = 0; i < ch.markerIndices.size(); ++i) {
      const int idx = ch.markerIndices[i];
      if (idx < 0 || idx >= ch.xs.size()) continue;
      const auto pos = std::lower_bound(sourceIndices.cbegin(), sourceIndices.cend(), idx);
      int mapped = static_cast<int>(std::distance(sourceIndices.cbegin(), pos));
      if (mapped >= sourceIndices.size()) mapped = sourceIndices.size() - 1;
      if (mapped > 0 && std::abs(sourceIndices[mapped - 1] - idx) <= std::abs(sourceIndices[mapped] - idx)) --mapped;
      markerIndicesDown.push_back(mapped);
      markerRatiosDown.push_back(i < ch.markerRatios.size() ? ch.markerRatios[i] : 0.0);
    }
    const QColor segmentColor = ch.segments.empty() ? QColor(Qt::blue) : ch.segments.front().color;
    ch.xs = std::move(xsDown);
    ch.ys = std::move(ysDown);
    ch.markerIndices = std::move(markerIndicesDown);
    ch.markerRatios = std::move(markerRatiosDown);
    ch.segments.clear();
    if (!ch.xs.isEmpty()) ch.segments.push_back(ChannelSegment{0, static_cast<int>(ch.xs.size()), segmentColor});
  }
  };

  for (auto& ch : chs){
    // 采样平均（移动平均；若未指定窗口则默认5点窗口，与参考工程行为一致）
    if (avgEnabled){
      int w = (avgWindow > 0 ? avgWindow : 5);
      if (w > 1){
        const int N = ch.ys.size();
        QVector<double> out(N);
        int half = w/2;
        for (int i=0;i<N;++i){
          int l = std::max(0, i-half), r = std::min(N-1, i+half);
          double sum = 0.0; int cnt = r-l+1;
          for (int k=l;k<=r;++k) sum += ch.ys[k];
          out[i] = sum / (cnt > 0 ? cnt : 1);
        }
        ch.ys = out;
      }
    }
    // 滤波（带通优先，其次低通/高通按勾选叠加）
    // 若参数未填但开关勾选，使用参考工程默认值
    double srUse = std::max(10.0, ch.sr);
    if (bpEnabled){
      double bpL = (bpLow > 0.0 ? bpLow : 0.5);
      double bpH = (bpHigh > bpL ? bpHigh : 8.0);
      ch.ys = bp_filter_single(ch.ys, bpL, bpH, srUse, filterOrder);
    } else {
      if (lpEnabled){ double lpC = (lpCutoff > 0.0 ? lpCutoff : 10.0); ch.ys = lp_filter_single(ch.ys, lpC, srUse, filterOrder); }
      if (hpEnabled){ double hpC = (hpCutoff > 0.0 ? hpCutoff : 0.1); ch.ys = butterworthHighpass_single(ch.ys, hpC, srUse, filterOrder); }
    }
    // 维纳
    if (wienerEnabled){ ch.ys = wiener_filter_single(ch.ys, (wStrength>0.0? wStrength:1.0), (wWindow>0? wWindow:5)); }
    const double staticOffset = static_offset_value(ch.ys);
    // 数字平均（去均值）
    if (numAvgEnabled){
      double mean = 0.0; for (int i=0;i<ch.ys.size();++i) mean += ch.ys[i];
      int denom = (ch.ys.size() > 0) ? static_cast<int>(ch.ys.size()) : 1;
      mean /= denom;
      for (int i=0;i<ch.ys.size();++i) ch.ys[i] -= mean;
    }
    ch.snr = calculate_wave_snr_stats(ch.ys, ch.sr);
    ch.snr.staticOffset = staticOffset;
  }

  // Display-only per-channel vertical auto scaling.  Keep the signal
  // processing above in its original units, then fit each channel into its
  // own display slot so small waveforms remain visible together.
  if (autoScaleEachChannel && !speedModeEnabled && yOffsetStep > 0.0) {
    const double factor = std::clamp(autoScaleFactor, 0.1, 5.0);
    for (auto& ch : chs) {
      bool found = false;
      double minValue = 0.0;
      double maxValue = 0.0;
      for (double value : ch.ys) {
        if (!std::isfinite(value)) continue;
        if (!found) {
          minValue = value;
          maxValue = value;
          found = true;
        } else {
          minValue = std::min(minValue, value);
          maxValue = std::max(maxValue, value);
        }
      }
      if (!found) continue;

      // 绘图阶段还会统一加一次 baseY，这里只保留通道槽内的相对中心。
      const double displayCenter = is24bitMode ? 0.0 : yOffsetStep * 0.5;
      const double rawCenter = 0.5 * (minValue + maxValue);
      const double rawHalfRange = 0.5 * (maxValue - minValue);
      const double targetHalfRange = yOffsetStep * 0.44 * factor;
      if (!(rawHalfRange > 1.0e-12) || !std::isfinite(rawHalfRange)) {
        for (double& value : ch.ys) {
          if (std::isfinite(value)) value = displayCenter;
        }
        continue;
      }
      const double displayScale = targetHalfRange / rawHalfRange;
      for (double& value : ch.ys) {
        if (std::isfinite(value)) {
          value = displayCenter + (value - rawCenter) * displayScale;
        }
      }
    }
  }

  // Reduce point count only after all DSP has used the full effective sample
  // sequence and its measured DAT2 sampling rate.
  downsampleForDisplay();

  // 应用到图形（叠加基线/分层）
  plot->clearGraphs();
  plot->clearItems(); // 清理旧的通道标签
  int graphIndex = 0;
  for (int idx=0; idx<channelCount; ++idx){
    QVector<double> ysAll = chs[idx].ys;
    if (yOffsetStep != 0.0){ for (int i=0;i<ysAll.size();++i) ysAll[i] += chs[idx].baseY; }
    for (const auto& segment : chs[idx].segments) {
      if (segment.length <= 0) continue;
      plot->addGraph();
      auto g = plot->graph(graphIndex); if (!g) continue;
      QPen pen(segment.color);
      pen.setWidthF(1.0);
      g->setPen(pen);
      g->setData(chs[idx].xs.mid(segment.startIndex, segment.length), ysAll.mid(segment.startIndex, segment.length));
      ++graphIndex;
    }
    if (showAdjustMarker && !chs[idx].markerIndices.isEmpty()) {
      QVector<double> markerXs;
      QVector<double> markerYs;
      markerXs.reserve(chs[idx].markerIndices.size());
      markerYs.reserve(chs[idx].markerIndices.size());
      for (int markerPos = 0; markerPos < chs[idx].markerIndices.size(); ++markerPos) {
        const int sampleIndex = chs[idx].markerIndices[markerPos];
        if (sampleIndex < 0 || sampleIndex >= chs[idx].xs.size() || sampleIndex >= ysAll.size()) continue;
        markerXs.push_back(chs[idx].xs[sampleIndex]);
        markerYs.push_back(ysAll[sampleIndex]);
      }
      if (!markerXs.isEmpty()) {
        plot->addGraph();
        auto g = plot->graph(graphIndex); if (g) {
          g->setLineStyle(QCPGraph::lsNone);
          g->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCircle, QPen(QColor(220, 40, 40)), QBrush(QColor(255, 230, 80, 220)), 8.0));
          g->setData(markerXs, markerYs);
          ++graphIndex;
        }
      }
    }
  }
  // 使用绝对时间轴并启用日期时间刻度
  QSharedPointer<QCPAxisTickerDateTime> dateTicker(new QCPAxisTickerDateTime);
  // 仅显示时分秒，符合“HH:mm:ss”滚动时间轴需求
  dateTicker->setDateTimeFormat("HH:mm:ss");
  dateTicker->setDateTimeSpec(Qt::LocalTime);
  plot->xAxis->setTicker(dateTicker);
  if (plot->property("paused").toBool()){
    const double l = plot->property("hold_left").toDouble();
    const double r = plot->property("hold_right").toDouble();
    if (r > l) plot->xAxis->setRange(l, r);
    else plot->xAxis->setRange(startX, startX + windowSec);
  } else {
    plot->xAxis->setRange(startX, startX + windowSec);
  }
  if (channelCount>0){
    if (speedModeEnabled){
      // 速度模式：按当前数据自适应范围（不分层）
      double gmin = std::numeric_limits<double>::max();
      double gmax = std::numeric_limits<double>::lowest();
      for (const auto& ch : chs){
        for (int i=0;i<ch.ys.size();++i){ gmin = std::min(gmin, ch.ys[i]); gmax = std::max(gmax, ch.ys[i]); }
      }
      if (!(gmax > gmin)) { gmin = -1.0; gmax = 1.0; }
      plot->yAxis->setRange(gmin, gmax);
    } else if (autoScaleEachChannel) {
      if (is24bitMode) {
        plot->yAxis->setRange(-0.5 * yOffsetStep, (channelCount - 0.5) * yOffsetStep);
      } else {
        plot->yAxis->setRange(0.0, channelCount * yOffsetStep);
      }
    } else {
      if (is24bitMode){
        // 最下面通道固定显示 -2..2，其余通道按步进往上叠加
        const double bottomMin = -2.0;
        const double topMax = (channelCount - 1) * yOffsetStep + 2.0;
        plot->yAxis->setRange(bottomMin, topMax);
      } else {
        plot->yAxis->setRange(0, channelCount*yOffsetStep);
      }
    }
  }
  plot->legend->setVisible(false);
  // 为每个通道添加文本标签（UUID后缀或IP），显示在当前窗口左上侧对应通道带内
  for (int idx=0; idx<channelCount; ++idx){
    double y = (yOffsetStep==0.0) ? (0.8) : (is24bitMode ? (chs[idx].baseY + 0.25) : (chs[idx].baseY + yOffsetStep*0.12));
    // 右移，避免被左边界裁剪；支持通过属性 label_offset_ratio 调整（默认0.08，范围0.02~0.3）
    double labelOffsetRatio = plot->property("label_offset_ratio").toDouble();
    if (!(labelOffsetRatio > 0.0)) labelOffsetRatio = 0.01;
    if (labelOffsetRatio < 0.005) labelOffsetRatio = 0.005;
    if (labelOffsetRatio > 0.30) labelOffsetRatio = 0.30;
    double labelX = startX + windowSec*labelOffsetRatio;
    if (plot->property("paused").toBool()){
      double l = plot->property("hold_left").toDouble();
      double r = plot->property("hold_right").toDouble();
      if (r > l) labelX = l + (r - l) * labelOffsetRatio;
    }
    // 标签文本：底部为 channel1 向上递增
    int displayIndex = is24bitMode ? (idx + 1) : (channelCount - idx);
    const QString uuidText = QString("channel%1: %2")
      .arg(displayIndex)
      .arg(chs[idx].label);
    // 更明显：加粗、略放大、黑字白底半透明
    const double labelGap = (yOffsetStep == 0.0) ? 0.10 : std::max(0.08, yOffsetStep * 0.10);
    auto addLabel = [&](const QString& text, double labelY, double pointSizeDelta) {
      auto *txt = new QCPItemText(plot);
      txt->setClipAxisRect(plot->axisRect());
      txt->position->setType(QCPItemPosition::ptPlotCoords);
      txt->position->setCoords(labelX, labelY);
      txt->setPositionAlignment(Qt::AlignLeft | Qt::AlignVCenter);
      txt->setText(text);
      QFont f; f.setBold(true); f.setPointSizeF(plot->font().pointSizeF() + pointSizeDelta);
      txt->setFont(f);
      txt->setColor(Qt::black);
      txt->setBrush(QBrush(QColor(255,255,255,220)));
      txt->setPen(QPen(QColor(80,80,80,180)));
    };
    const QString hpText = hpEnabled ? QString::number(hpCutoff, 'f', 3) + QStringLiteral(" Hz") : QStringLiteral("关闭");
    const QString lpText = lpEnabled ? QString::number(lpCutoff, 'f', 3) + QStringLiteral(" Hz") : QStringLiteral("关闭");
    const QString amplitudeText = chs[idx].snr.valid ? format_peak_value(chs[idx].snr.signalPeak) : QStringLiteral("未获取");
    const QString metadata = QStringLiteral("%1\nR=%2  C=%3\nGain=%4\nHP=%5  LP=%6\nAmp=%7  SR=%8 Hz")
      .arg(chs[idx].label, chs[idx].rText, chs[idx].cText, chs[idx].gainText, hpText, lpText, amplitudeText)
      .arg(chs[idx].sr, 0, 'f', 1);
    addLabel(uuidText, y + labelGap, 1.0);
    if (showAmplitude) {
      addLabel(englishWaveform ? format_snr_label_english(chs[idx].snr) : format_snr_label(chs[idx].snr),
               y - labelGap - 0.18, 0.0);
    }
    const double displayHpCutoff = hpCutoff > 0.0 ? hpCutoff : 10000.0;
    const double displayLpCutoff = lpCutoff > 0.0 ? lpCutoff : 0.0;
    const QString signalParameters = (englishWaveform
      ? QStringLiteral("Gain=%1  LP=%2 Hz  HP=%3 Hz  Amp=%4  SR=%5 Hz")
      : QStringLiteral("增益=%1  低通=%2 Hz  高通=%3 Hz  幅值=%4  采样率=%5 Hz"))
      .arg([&]() {
        bool numericGain = false;
        chs[idx].gainText.toInt(&numericGain);
        return englishWaveform && !numericGain ? QStringLiteral("N/A") : chs[idx].gainText;
      }())
      .arg(displayLpCutoff, 0, 'f', 3)
      .arg(displayHpCutoff, 0, 'f', 3)
      .arg(chs[idx].snr.valid
        ? format_peak_value(chs[idx].snr.signalPeak)
        : (englishWaveform ? QStringLiteral("N/A") : QStringLiteral("未获取")))
      .arg(chs[idx].sr, 0, 'f', 1);
    const double parameterY = y - labelGap - (showAmplitude ? 0.62 : 0.24);
    if (showSignalParameters) addLabel(signalParameters, parameterY, -0.2);
  }
  plot->replot(QCustomPlot::rpQueuedReplot);
}
