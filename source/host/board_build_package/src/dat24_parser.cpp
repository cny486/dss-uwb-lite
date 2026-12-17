#include "backend.h"
#include "logger.h"
#include "base64.h"
#include "uuid_proto.h"
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <map>
#include <mutex>
#include <numeric>

namespace {

constexpr size_t kMaxUiWavePayloadBytes = 256 * 1024;
constexpr auto kDatDiagnosticLogInterval = std::chrono::seconds(10);

bool should_log_dat_diagnostics(const std::string& key) {
  static std::mutex mtx;
  static std::map<std::string, std::chrono::steady_clock::time_point> lastByKey;
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lk(mtx);
  auto& last = lastByKey[key];
  if (last.time_since_epoch().count() != 0 && now - last < kDatDiagnosticLogInterval) return false;
  last = now;
  return true;
}

std::vector<uint8_t> build_ui_wave_payload_24(const std::vector<uint8_t>& frame,
                                              size_t payload_start,
                                              size_t payload_end,
                                              size_t* sample_step) {
  if (sample_step) *sample_step = 1u;
  if (payload_start >= payload_end) return {};
  const size_t payloadBytes = payload_end - payload_start;
  if (payloadBytes <= kMaxUiWavePayloadBytes) {
    return std::vector<uint8_t>(frame.begin() + payload_start, frame.begin() + payload_end);
  }

  constexpr size_t bytesPerSample = 3u;
  const size_t sampleCount = payloadBytes / bytesPerSample;
  const size_t maxSamples = std::max<size_t>(1u, kMaxUiWavePayloadBytes / bytesPerSample);
  const size_t step = std::max<size_t>(1u, (sampleCount + maxSamples - 1u) / maxSamples);
  if (sample_step) *sample_step = step;
  std::vector<uint8_t> payload;
  payload.reserve(std::min(payloadBytes, kMaxUiWavePayloadBytes));
  for (size_t sample = 0; sample < sampleCount; sample += step) {
    const size_t off = payload_start + sample * bytesPerSample;
    payload.insert(payload.end(), frame.begin() + off, frame.begin() + off + bytesPerSample);
  }
  return payload;
}

AutoAdjustWaveMetrics extract_auto_adjust_metrics_24(const std::vector<uint8_t>& frame,
                                                    size_t payload_start,
                                                    size_t payload_end,
                                                    size_t use_samples) {
  AutoAdjustWaveMetrics metrics;
  const double fullScaleSingleSide = static_cast<double>(1 << 23);
  const size_t statN = std::min<size_t>(use_samples, 2048);
  metrics.considered_samples = statN;
  if (statN == 0 || payload_start >= payload_end) return metrics;

  std::vector<double> ratios;
  ratios.reserve(statN);
  double sum = 0.0;
  metrics.frame_min_ratio = 1e9;
  metrics.frame_max_ratio = -1e9;
  for (size_t i = 0; i < statN; ++i) {
    const size_t off = payload_start + i * 3;
    if (off + 2 >= payload_end) break;
    int32_t raw24 = ((int32_t)frame[off] << 16) | ((int32_t)frame[off + 1] << 8) | (int32_t)frame[off + 2];
    if (raw24 & 0x800000) raw24 |= 0xFF000000;
    const double ratio = static_cast<double>(raw24) / fullScaleSingleSide;
    ratios.push_back(ratio);
    sum += ratio;
    metrics.frame_min_ratio = std::min(metrics.frame_min_ratio, ratio);
    metrics.frame_max_ratio = std::max(metrics.frame_max_ratio, ratio);
    metrics.frame_peak_ratio = std::max(metrics.frame_peak_ratio, std::fabs(ratio));
  }
  if (ratios.empty()) return metrics;

  metrics.considered_samples = ratios.size();
  metrics.frame_mean_ratio = sum / static_cast<double>(ratios.size());

  std::vector<double> centered;
  centered.reserve(ratios.size());
  double absCenteredSum = 0.0;
  size_t bestIndex = 0;
  double bestAbs = 0.0;
  for (size_t i = 0; i < ratios.size(); ++i) {
    const double centeredValue = ratios[i] - metrics.frame_mean_ratio;
    centered.push_back(centeredValue);
    const double absValue = std::fabs(centeredValue);
    absCenteredSum += absValue;
    if (absValue > bestAbs) {
      bestAbs = absValue;
      bestIndex = i;
    }
  }

  metrics.noise_floor_ratio = absCenteredSum / static_cast<double>(centered.size());
  // 自动调节不应要求波形达到很高的“噪声倍数”才进入判定；后续仍有
  // 持续样本数、连续长度和能量门槛，适度降低这里不会把单点噪声当成事件。
  const double triggerThreshold = std::max(0.015, metrics.noise_floor_ratio * 3.0);
  if (bestAbs < triggerThreshold) return metrics;

  const double sustainThreshold = std::max(0.006, metrics.noise_floor_ratio * 1.5);
  size_t left = bestIndex;
  size_t right = bestIndex;
  size_t quietRun = 0;
  while (left > 0) {
    const double absValue = std::fabs(centered[left - 1]);
    if (absValue >= sustainThreshold) {
      left -= 1;
      quietRun = 0;
      continue;
    }
    if (++quietRun >= 8) break;
    left -= 1;
  }
  quietRun = 0;
  while (right + 1 < centered.size()) {
    const double absValue = std::fabs(centered[right + 1]);
    if (absValue >= sustainThreshold) {
      right += 1;
      quietRun = 0;
      continue;
    }
    if (++quietRun >= 8) break;
    right += 1;
  }

  metrics.event_min_ratio = 1e9;
  metrics.event_max_ratio = -1e9;
  std::vector<std::pair<double, size_t>> absEventSamples;
  absEventSamples.reserve((right >= left) ? (right - left + 1) : 0);
  size_t strongSampleCount = 0;
  size_t currentStrongRun = 0;
  size_t longestStrongRun = 0;
  double eventAbsSum = 0.0;
  for (size_t i = left; i <= right && i < ratios.size(); ++i) {
    metrics.event_min_ratio = std::min(metrics.event_min_ratio, ratios[i]);
    metrics.event_max_ratio = std::max(metrics.event_max_ratio, ratios[i]);
    const double absCentered = std::fabs(centered[i]);
    absEventSamples.emplace_back(absCentered, i);
    eventAbsSum += absCentered;
    if (absCentered >= sustainThreshold) {
      ++strongSampleCount;
      ++currentStrongRun;
      longestStrongRun = std::max(longestStrongRun, currentStrongRun);
    } else {
      currentStrongRun = 0;
    }
    if (std::fabs(ratios[i]) >= 0.98) ++metrics.overshoot_count;
  }
  metrics.event_sample_count = (right >= left) ? (right - left + 1) : 0;
  const double eventMeanAbs = metrics.event_sample_count > 0
    ? (eventAbsSum / static_cast<double>(metrics.event_sample_count))
    : 0.0;
  if (!absEventSamples.empty()) {
    std::sort(absEventSamples.begin(), absEventSamples.end(), [](const auto& lhs, const auto& rhs) {
      if (lhs.first == rhs.first) return lhs.second < rhs.second;
      return lhs.first < rhs.first;
    });
    const size_t tailCount = std::max<size_t>(1u, static_cast<size_t>(std::ceil(absEventSamples.size() * 0.05)));
    const size_t tailStart = absEventSamples.size() > tailCount ? (absEventSamples.size() - tailCount) : 0u;
    const size_t medianPos = tailStart + (tailCount - 1) / 2;
    metrics.event_peak_ratio = absEventSamples[medianPos].first;
    metrics.event_peak_sample_index = absEventSamples[medianPos].second;
  }
  metrics.vibration_detected = metrics.event_sample_count >= 4
    && strongSampleCount >= 3
    && longestStrongRun >= 2
    && eventMeanAbs >= std::max(0.006, metrics.noise_floor_ratio * 1.5)
    && metrics.event_peak_ratio >= triggerThreshold;

  // 兼容旧日志字段，但在自动调节中不再依赖固定 VREF 电压值。
  metrics.frame_mean_v = metrics.frame_mean_ratio;
  metrics.frame_min_v = metrics.frame_min_ratio;
  metrics.frame_max_v = metrics.frame_max_ratio;
  metrics.frame_peak_v = metrics.frame_peak_ratio;
  metrics.noise_floor_v = metrics.noise_floor_ratio;
  metrics.event_peak_v = metrics.event_peak_ratio;
  metrics.event_min_v = metrics.event_min_ratio;
  metrics.event_max_v = metrics.event_max_ratio;
  return metrics;
}

} // namespace

bool SplitBackendServer::try_handle_dat24_frame(const std::string& ip,
                                                const std::vector<uint8_t>& frame,
                                                bool check_timestamp, uint64_t session_id){
  DatFrameLayout layout = inspect_dat_frame(frame);
  if (!layout.valid) return false;
  // fields
  std::string uuid_hex;
  uuid_hex.reserve(64);
  {
    std::ostringstream oss; oss<<std::uppercase<<std::hex<<std::setfill('0');
    for (size_t i=layout.uuid_offset; i<layout.uuid_offset + 32 && i<frame.size(); ++i) oss<<std::setw(2)<<(int)frame[i];
    uuid_hex = oss.str();
  }
  const std::string uuid_display = uuidproto::decode_display_text(uuid_hex);
  std::string uuid6 = uuidproto::extract_suffix6_from_display_text(uuid_display);
  if (uuid6.empty()) uuid6 = uuid_hex.size()>=6? uuid_hex.substr(uuid_hex.size()-6): uuid_hex;
  uint32_t dts_or_total_size = layout.size_field_value;
  uint64_t raw_timestamp_us = layout.timestamp_us;
  uint64_t timestamp_us = dat_effective_timestamp_us(layout);
  uint32_t packet_time_ms = layout.packet_time_ms;
  uint32_t effective_samples24 = layout.trigger_times; // flag1/flag2 共用该位置表示有效样本/触发计数
  uint8_t float_num = layout.float_num;
  size_t payload_start = layout.payload_offset;
  size_t payload_end = layout.payload_end;
  const bool isEOF = layout.is_eof;

  if (check_timestamp) {
    validate_dat_timestamp(ip, uuid6, timestamp_us, layout.is_flag2 ? "DAT24_FLAG2" : "DAT24_FLAG1");
  }

  // 双重验证机制：如果当前记录的 UUID 后缀为空或为 "000000"，
  // 则以数据包中的 UUID 作为权威并更新，同时上报 sensor_uuid 事件
  {
    std::string oldSuffix;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      auto it = sensors_meta_.find(ip);
      if (it != sensors_meta_.end()) oldSuffix = it->second.uuidSuffix(6);
    }
    if (session_id != 0 && (oldSuffix.empty() || oldSuffix == "000000") && !uuid6.empty() && uuid6 != "000000"){
      if (!record_sensor_uuid(ip, uuid_hex, session_id)) return true;
      simple_json::Value evUuid = simple_json::object();
      evUuid["kind"] = "event"; evUuid["event"] = "sensor_uuid"; evUuid["data"] = simple_json::object();
      evUuid["data"]["ip"] = ip; evUuid["data"]["uuid_full"] = uuid_hex; evUuid["data"]["uuid_suffix"] = uuid6;
      if (!uuid_display.empty()) evUuid["data"]["uuid_display"] = uuid_display;
      tag_sensor_session(evUuid["data"], session_id);
      push_event(evUuid);
    }
  }

  maybe_notify_first_dat_format(ip, layout.is_flag2);
  publish_cloud_sensor_dat_frame(ip, uuid_hex, uuid6, frame, 24, layout.is_flag2);
  const bool logDiagnostics = should_log_dat_diagnostics(ip + "#24");

  if (layout.is_flag2 && logDiagnostics){
    std::ostringstream tsOss;
    tsOss << "[DAT24 FLAG2 TS] " << device_label(ip)
          << " t1=" << raw_timestamp_us
          << " t2=" << layout.time_last_pps
          << " t'=" << layout.cpu_drift_ppm
          << " => timestamp_us=" << timestamp_us;
    sb::Logger::info(tsOss.str());
  }

  // 24-bit packed: 3 bytes per sample, sign-extend to int32_t
  size_t bytes = payload_end - payload_start;
  size_t total_samples = bytes/3;
  size_t use_samples = (effective_samples24>0)? std::min<size_t>(effective_samples24, total_samples) : total_samples;

  // 检测 EOF 包的有效载荷是否全为 0：若全零，上报到 UI 告警面板（sys_status_texts_7）
  if (isEOF && use_samples>0){
    bool allZero = true; for (size_t i=payload_start; i<payload_end; ++i){ if (frame[i] != 0){ allZero=false; break; } }
    if (allZero){
      // 生成时间戳字符串（本地时间）
#ifdef _WIN32
      std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_s(&tm_buf, &now_t);
#else
      std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_r(&now_t, &tm_buf);
#endif
      char ts[32]{}; std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
      // 后端日志记录
      try{
        std::string disp = uuid6.empty()? device_label(ip) : uuid6;
        std::ostringstream ossZero; ossZero << "[DAT24 ZERO] " << ts << " " << disp << " | 全零数据 payload=" << (payload_end - payload_start) << "B";
        sb::Logger::info(ossZero.str());
      }catch(...){ }
      // 推送到 UI 告警面板（使用专用 dat_zero 事件，不与 ERR0 混淆）
      try{
        simple_json::Value evZ = simple_json::object();
        evZ["kind"] = "event"; evZ["event"] = "dat_zero"; evZ["data"] = simple_json::object();
        evZ["data"]["ip"] = ip; evZ["data"]["uuid_suffix"] = uuid6; evZ["data"]["time"] = ts; evZ["data"]["message"] = "DAT24 数据全为 0"; evZ["data"]["raw_key"] = "DAT24_ZERO";
        push_event(evZ);
      }catch(...){ }
    }
  }

  const AutoAdjustWaveMetrics metrics = extract_auto_adjust_metrics_24(frame, payload_start, payload_end, use_samples);
  double sr = (packet_time_ms>0 && use_samples>0)? ( (double)use_samples / ((double)packet_time_ms/1000.0) ) : 0.0;

  std::ostringstream oss;
  oss<<"[DAT24] "<<device_label(ip)
      <<" fmt="<<(layout.is_flag2?"flag2":"flag1")
     <<" uuid6="<<uuid6
     <<" ts_us="<<timestamp_us
     <<" samples="<<use_samples<<"/"<<total_samples
     <<" pkt_ms="<<packet_time_ms
     <<" sr~="<<std::fixed<<std::setprecision(1)<<sr
     <<" fs_min="<<std::setprecision(3)<<metrics.frame_min_ratio
     <<" fs_max="<<metrics.frame_max_ratio
    <<" fs_peak_p95med="<<metrics.event_peak_ratio
     <<" vib="<<(metrics.vibration_detected?1:0)
     <<" fnum=0x"<<std::hex<<std::uppercase<<(int)float_num
     ;
    if (layout.is_flag2){
     oss<<std::dec
       <<" dts="<<dts_or_total_size
       <<" last_pps="<<layout.time_last_pps
       <<" pps_flag="<<layout.pps_flag
       <<" cpu_delay="<<layout.cpu_drift_ppm;
    }
  if (logDiagnostics) sb::Logger::info(oss.str());

  // Push waveform samples payload (24-bit packed: 3 bytes/sample)
  {
    // Keep complete queued frames even when they are parsed back-to-back.
    if (ui_wave_samples_enabled_.load(std::memory_order_relaxed) &&
        payload_start < payload_end){
      size_t ui_sample_step = 1u;
      std::vector<uint8_t> payload = build_ui_wave_payload_24(frame, payload_start, payload_end, &ui_sample_step);
      if (!payload.empty()) {
        std::string b64 = base64::encode(payload);
        simple_json::Value ev3 = simple_json::object();
        ev3["kind"] = "event"; ev3["event"] = "wave_samples"; ev3["data"] = simple_json::object();
        ev3["data"]["ip"] = ip;
        ev3["data"]["uuid_suffix"] = uuid6;
        if (!uuid_display.empty()) ev3["data"]["uuid_display"] = uuid_display;
        ev3["data"]["frame_format"] = layout.is_flag2 ? "flag2" : "flag1";
        ev3["data"]["timestamp_us"] = (double)timestamp_us;
        ev3["data"]["timestamp_t1_us"] = (double)raw_timestamp_us;
        ev3["data"]["packet_time_ms"] = (double)packet_time_ms;
        ev3["data"]["bit_depth"] = 24.0;
          ev3["data"]["pps_flag"] = (double)(layout.is_flag2 ? layout.pps_flag : 0u);
        ev3["data"]["time_last_pps"] = (double)(layout.is_flag2 ? layout.time_last_pps : 0u);
        ev3["data"]["payload_b64"] = b64;
        // effective sample count is useful for UI rate estimation
        const size_t ui_samples_effective = std::max<size_t>(1u, (use_samples + ui_sample_step - 1u) / ui_sample_step);
        ev3["data"]["samples_effective"] = (double)ui_samples_effective;
        ev3["data"]["adjust_marker_sample"] = metrics.vibration_detected ? static_cast<double>(metrics.event_peak_sample_index / ui_sample_step) : -1.0;
        ev3["data"]["adjust_marker_ratio"] = metrics.vibration_detected ? metrics.event_peak_ratio : 0.0;
        push_event(ev3);
      }
    }
  }

  // Auto-adjust is intentionally scheduled only after this frame has been
  // handed to the UI event queue. The command worker performs device I/O
  // separately, so a slow GAIN write cannot hold up waveform delivery.
  try{
    maybe_adjust_gain(ip, metrics, 24, timestamp_us);
  }catch(...){ }

  return true;
}
