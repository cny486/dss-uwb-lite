#include "backend.h"
#include "logger.h"
#include "base64.h"
#include "uuid_proto.h"
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <map>
#include <mutex>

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

std::vector<uint8_t> build_ui_wave_payload(const std::vector<uint8_t>& frame,
                                           size_t payload_start,
                                           size_t payload_end,
                                           size_t bytes_per_sample) {
  if (payload_start >= payload_end || bytes_per_sample == 0u) return {};
  const size_t payloadBytes = payload_end - payload_start;
  if (payloadBytes <= kMaxUiWavePayloadBytes) {
    return std::vector<uint8_t>(frame.begin() + payload_start, frame.begin() + payload_end);
  }

  const size_t sampleCount = payloadBytes / bytes_per_sample;
  const size_t maxSamples = std::max<size_t>(1u, kMaxUiWavePayloadBytes / bytes_per_sample);
  const size_t step = std::max<size_t>(1u, (sampleCount + maxSamples - 1u) / maxSamples);
  std::vector<uint8_t> payload;
  payload.reserve(std::min(payloadBytes, kMaxUiWavePayloadBytes));
  for (size_t sample = 0; sample < sampleCount; sample += step) {
    const size_t off = payload_start + sample * bytes_per_sample;
    payload.insert(payload.end(), frame.begin() + off, frame.begin() + off + bytes_per_sample);
  }
  return payload;
}

} // namespace

bool SplitBackendServer::try_handle_dat18_frame(const std::string& ip,
                                                const std::vector<uint8_t>& frame,
                                                bool check_timestamp, uint64_t session_id){
  DatFrameLayout layout = inspect_dat_frame(frame);
  if (!layout.valid) return false;
  // basic fields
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
  uint32_t trigger_times = layout.trigger_times;
  uint8_t float_num = layout.float_num;
  size_t payload_start = layout.payload_offset;
  size_t payload_end = layout.payload_end;
  const bool isEOF = layout.is_eof;

  if (check_timestamp) {
    validate_dat_timestamp(ip, uuid6, timestamp_us, layout.is_flag2 ? "DAT18_FLAG2" : "DAT18_FLAG1");
  }

  // 双重验证机制：若当前记录的 UUID 后缀为空或为 "000000"，则以数据包中的 UUID 为准并上报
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
  publish_cloud_sensor_dat_frame(ip, uuid_hex, uuid6, frame, 18, layout.is_flag2);
  const bool logDiagnostics = should_log_dat_diagnostics(ip + "#18");

  if (layout.is_flag2 && logDiagnostics){
    std::ostringstream tsOss;
    tsOss << "[DAT16/18 FLAG2 TS] " << device_label(ip)
          << " t1=" << raw_timestamp_us
          << " t2=" << layout.time_last_pps
          << " t'=" << layout.cpu_drift_ppm
          << " => timestamp_us=" << timestamp_us;
    sb::Logger::info(tsOss.str());
  }

  // Treat as 16/18-bit path: 2 bytes per sample, big-endian to uint16
  size_t bytes = payload_end - payload_start;
  size_t samples = bytes/2;
  // 检测 EOF 包的有效载荷是否全为 0：若全零，上报到 UI 告警面板（sys_status_texts_7）
  if (isEOF && samples>0){
    bool allZero = true; for (size_t i=payload_start; i<payload_end; ++i){ if (frame[i] != 0){ allZero=false; break; } }
    if (allZero){
#ifdef _WIN32
      std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_s(&tm_buf, &now_t);
#else
      std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_r(&now_t, &tm_buf);
#endif
      char ts[32]{}; std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
      try{
        std::string disp = uuid6.empty()? device_label(ip) : uuid6;
        std::ostringstream ossZero; ossZero << "[DAT16/18 ZERO] " << ts << " " << disp << " | 全零数据 payload=" << (payload_end - payload_start) << "B";
        sb::Logger::info(ossZero.str());
      }catch(...){ }
      try{
        simple_json::Value evZ = simple_json::object();
        evZ["kind"] = "event"; evZ["event"] = "dat_zero"; evZ["data"] = simple_json::object();
        evZ["data"]["ip"] = ip; evZ["data"]["uuid_suffix"] = uuid6; evZ["data"]["time"] = ts; evZ["data"]["message"] = "DAT16/18 数据全为 0"; evZ["data"]["raw_key"] = "DAT18_ZERO";
        push_event(evZ);
      }catch(...){ }
    }
  }
  // Optional: compute simple stats on a capped number of samples
  uint16_t vmin=0xFFFF, vmax=0; size_t statN = std::min<size_t>(samples, 2048);
  for (size_t i=0;i<statN;++i){
    size_t off = payload_start + i*2;
    uint16_t v = ((uint16_t)frame[off] << 8) | (uint16_t)frame[off+1];
    if (v < vmin) vmin = v; if (v > vmax) vmax = v;
  }
  double sr = (packet_time_ms>0)? ( (double)samples / ((double)packet_time_ms/1000.0) ) : 0.0;

  std::ostringstream oss;
  oss<<"[DAT16/18] "<<device_label(ip)
      <<" fmt="<<(layout.is_flag2?"flag2":"flag1")
     <<" uuid6="<<uuid6
     <<" ts_us="<<timestamp_us
     <<" samples="<<samples
     <<" pkt_ms="<<packet_time_ms
     <<" sr~="<<std::fixed<<std::setprecision(1)<<sr
     <<" min="<<vmin<<" max="<<vmax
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

  // Push waveform samples to UI for plotting (payload: 2 bytes/sample, BE)
  {
    // Publish every complete DAT frame. A wall-clock limiter here used to
    // discard consecutive history frames when queued data arrived in a burst.
    if (ui_wave_samples_enabled_.load(std::memory_order_relaxed) &&
        payload_start < payload_end){
      std::vector<uint8_t> payload = build_ui_wave_payload(frame, payload_start, payload_end, 2u);
      if (payload.empty()) return true;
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
      ev3["data"]["bit_depth"] = 18.0;
        ev3["data"]["pps_flag"] = (double)(layout.is_flag2 ? layout.pps_flag : 0u);
      ev3["data"]["time_last_pps"] = (double)(layout.is_flag2 ? layout.time_last_pps : 0u);
      ev3["data"]["payload_b64"] = b64;
      push_event(ev3);
    }
  }

  return true;
}
