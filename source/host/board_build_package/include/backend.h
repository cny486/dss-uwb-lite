#pragma once
#include "../../../common/uwb_v2.h"
#include <string>
#include <vector>
#include <map>
#include <set>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <deque>
#include <fstream>
#include <filesystem>
#include <memory>
#include <cstring>
#include <cmath>

// Set to 1 to compile the preserved pre-refactor automatic-gain controller.
// Keep this switch in the header so both defaults and decisions roll back together.
#ifndef SB_USE_LEGACY_AUTO_GAIN
#define SB_USE_LEGACY_AUTO_GAIN 0
#endif

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #pragma comment(lib, "ws2_32.lib")
#else
  #include <arpa/inet.h>
  #include <netinet/in.h>
  #include <sys/socket.h>
  #include <unistd.h>
  typedef int SOCKET;
  #define INVALID_SOCKET (-1)
  #define SOCKET_ERROR (-1)
#endif

#include "simple_json.h"   // from ../wave_seismic_cpp_1220/include
#include "TelemetryReporter.h"
#include "base64.h"        // from ../wave_seismic_cpp_1220/include
#include "sensor_info.h"
#include "uwb_host_config_sender.h"
#include "uwb_range_logger.h"
#include "sd_upload_protocol.h"

struct DatFrameLayout {
  bool valid{false};
  bool is_flag2{false};
  bool has_tail{false};
  bool is_eof{false};
  uint8_t tag_byte{0};
  size_t uuid_offset{0};
  size_t size_field_offset{0};
  size_t timestamp_offset{0};
  size_t time_last_pps_offset{0};
  size_t pps_flag_offset{0};
  size_t cpu_drift_ppm_offset{0};
  size_t packet_time_offset{0};
  size_t trigger_times_offset{0};
  size_t float_num_offset{0};
  size_t payload_offset{0};
  size_t payload_end{0};
  uint32_t size_field_value{0};
  uint64_t timestamp_us{0};
  uint64_t time_last_pps{0};
  uint32_t pps_flag{0};
  // DAT2 offset 60 is an ESP32 little-endian IEEE-754 double (cpu_drift_ppm).
  double cpu_drift_ppm{0.0};
  uint32_t packet_time_ms{0};
  uint32_t trigger_times{0};
  uint8_t float_num{0};
};

struct AutoAdjustWaveMetrics {
  bool vibration_detected{false};
  double frame_mean_ratio{0.0};
  double frame_min_ratio{0.0};
  double frame_max_ratio{0.0};
  double frame_peak_ratio{0.0};
  double noise_floor_ratio{0.0};
  double event_peak_ratio{0.0};
  double event_min_ratio{0.0};
  double event_max_ratio{0.0};
  double frame_mean_v{0.0};
  double frame_min_v{0.0};
  double frame_max_v{0.0};
  double frame_peak_v{0.0};
  double noise_floor_v{0.0};
  double event_peak_v{0.0};
  double event_min_v{0.0};
  double event_max_v{0.0};
  size_t event_peak_sample_index{0};
  size_t event_sample_count{0};
  size_t overshoot_count{0};
  size_t considered_samples{0};
};

inline uint32_t dat_le32_at(const std::vector<uint8_t>& v, size_t off){
  return (off + 3 < v.size())
    ? ((uint32_t)v[off] | ((uint32_t)v[off + 1] << 8) | ((uint32_t)v[off + 2] << 16) | ((uint32_t)v[off + 3] << 24))
    : 0u;
}

inline uint64_t dat_le64_at(const std::vector<uint8_t>& v, size_t off){
  uint64_t x = 0;
  for (int i = 0; i < 8; ++i){
    if (off + i < v.size()) x |= ((uint64_t)v[off + i]) << (8 * i);
  }
  return x;
}

inline double dat_le_double_at(const std::vector<uint8_t>& v, size_t off){
  const uint64_t bits = dat_le64_at(v, off);
  double value = 0.0;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

inline bool dat_has_supported_float_num(uint8_t value){
  return value == 0x10 || value == 0x18;
}

inline bool dat_tag_byte_looks_like_flag2(uint8_t value){
  return value >= 0x20 && value <= 0x7E;
}

inline DatFrameLayout build_dat_frame_layout(const std::vector<uint8_t>& frame, bool is_flag2){
  DatFrameLayout layout;
  if (frame.size() < (is_flag2 ? 80u : 59u)) return layout;
  if (!(frame[0] == 'D' && frame[1] == 'A' && frame[2] == 'T')) return layout;

  layout.is_flag2 = is_flag2;
  layout.has_tail = frame.size() >= 3 && (
    (frame[frame.size() - 3] == 'E' && frame[frame.size() - 2] == 'O' && frame[frame.size() - 1] == 'F') ||
    (frame[frame.size() - 3] == 'E' && frame[frame.size() - 2] == 'S' && frame[frame.size() - 1] == 'T')
  );
  layout.is_eof = frame.size() >= 3 &&
    frame[frame.size() - 3] == 'E' && frame[frame.size() - 2] == 'O' && frame[frame.size() - 1] == 'F';
  layout.tag_byte = frame.size() > 3 ? frame[3] : 0;
  layout.uuid_offset = is_flag2 ? 4u : 3u;
  layout.size_field_offset = is_flag2 ? 36u : 35u;
  layout.timestamp_offset = is_flag2 ? 40u : 39u;
  layout.time_last_pps_offset = is_flag2 ? 48u : 0u;
  layout.pps_flag_offset = is_flag2 ? 56u : 0u;
  layout.cpu_drift_ppm_offset = is_flag2 ? 60u : 0u;
  layout.packet_time_offset = is_flag2 ? 68u : 47u;
  layout.trigger_times_offset = is_flag2 ? 72u : 51u;
  layout.float_num_offset = is_flag2 ? 76u : 55u;
  layout.payload_offset = is_flag2 ? 77u : 56u;
  layout.payload_end = layout.has_tail ? (frame.size() - 3) : frame.size();
  if (layout.float_num_offset >= frame.size() || layout.payload_offset >= layout.payload_end) return DatFrameLayout{};

  layout.size_field_value = dat_le32_at(frame, layout.size_field_offset);
  layout.timestamp_us = dat_le64_at(frame, layout.timestamp_offset);
  layout.packet_time_ms = dat_le32_at(frame, layout.packet_time_offset);
  layout.trigger_times = dat_le32_at(frame, layout.trigger_times_offset);
  layout.float_num = frame[layout.float_num_offset];
  if (is_flag2){
    layout.time_last_pps = dat_le64_at(frame, layout.time_last_pps_offset);
    layout.pps_flag = dat_le32_at(frame, layout.pps_flag_offset);
    layout.cpu_drift_ppm = dat_le_double_at(frame, layout.cpu_drift_ppm_offset);
  }
  layout.valid = true;
  return layout;
}

inline DatFrameLayout inspect_dat_frame(const std::vector<uint8_t>& frame){
  DatFrameLayout flag1 = build_dat_frame_layout(frame, false);
  DatFrameLayout flag2 = build_dat_frame_layout(frame, true);
  if (!flag1.valid) return flag2;
  if (!flag2.valid) return flag1;

  int score1 = 2;
  int score2 = 0;

  if (dat_has_supported_float_num(flag1.float_num)) score1 += 2;
  if (flag1.size_field_value >= 59u && flag1.size_field_value <= frame.size()) score1 += 1;
  if (flag1.size_field_value == frame.size()) score1 += 2;
  if (flag1.packet_time_ms > 0) score1 += 1;
  if (flag1.trigger_times > 0) score1 += 1;

  if (flag2.pps_flag <= 3u) score2 += 3;
  else score2 -= 4;
  if (dat_has_supported_float_num(flag2.float_num)) score2 += 2;
  if (flag2.size_field_value >= 80u && flag2.size_field_value <= frame.size()) score2 += 1;
  if (flag2.size_field_value == frame.size()) score2 += 2;
  if (flag2.packet_time_ms > 0) score2 += 1;
  if (flag2.trigger_times > 0) score2 += 1;
  if (dat_tag_byte_looks_like_flag2(flag2.tag_byte)) score2 += 1;

  return (score2 > score1) ? flag2 : flag1;
}

inline uint64_t dat_effective_timestamp_us(const DatFrameLayout& layout){
  if (!layout.valid || !layout.is_flag2) return layout.timestamp_us;
  const uint64_t t1 = layout.timestamp_us;
  const uint64_t t2 = layout.time_last_pps;
  const double drift_ppm = layout.cpu_drift_ppm;
  if (t2 == 0 || t1 <= t2 || drift_ppm == 0.0 || !std::isfinite(drift_ppm) ||
      std::fabs(drift_ppm) > 1000000.0) return t1;

  const long double delta = static_cast<long double>(t1 - t2);
  const long double correction = (delta * static_cast<long double>(drift_ppm)) / 1000000.0L;
  const long double adjusted = static_cast<long double>(t1) - correction;
  if (adjusted <= 0.0L) return 0u;
  return static_cast<uint64_t>(adjusted);
}

struct SlidingByteBuffer {
  std::vector<uint8_t> bytes;
  size_t offset{0};

  size_t size() const { return bytes.size() >= offset ? (bytes.size() - offset) : 0u; }
  bool empty() const { return size() == 0; }
  void clear(){ bytes.clear(); offset = 0; }

  void append(const uint8_t* data, size_t len){
    if (!data || len == 0) return;
    bytes.insert(bytes.end(), data, data + len);
  }

  uint8_t operator[](size_t index) const { return bytes[offset + index]; }

  std::vector<uint8_t>::iterator active_begin(){ return bytes.begin() + (std::ptrdiff_t)offset; }
  std::vector<uint8_t>::iterator active_end(){ return bytes.end(); }
  std::vector<uint8_t>::const_iterator active_begin() const { return bytes.begin() + (std::ptrdiff_t)offset; }
  std::vector<uint8_t>::const_iterator active_end() const { return bytes.end(); }

  void consume(size_t count){
    if (count >= size()) { clear(); return; }
    offset += count;
    compact_if_needed();
  }

  void erase_active(size_t pos, size_t len){
    if (len == 0 || pos >= size()) return;
    size_t abs_pos = offset + pos;
    size_t abs_end = std::min(bytes.size(), abs_pos + len);
    bytes.erase(bytes.begin() + (std::ptrdiff_t)abs_pos, bytes.begin() + (std::ptrdiff_t)abs_end);
    if (abs_pos <= offset) offset = abs_pos;
    compact_if_needed();
  }

  std::vector<uint8_t> slice(size_t pos, size_t len) const {
    if (pos >= size()) return {};
    size_t abs_pos = offset + pos;
    size_t abs_end = std::min(bytes.size(), abs_pos + len);
    return std::vector<uint8_t>(bytes.begin() + (std::ptrdiff_t)abs_pos, bytes.begin() + (std::ptrdiff_t)abs_end);
  }

  void keep_tail(size_t keep){
    if (size() <= keep) return;
    offset = bytes.size() - keep;
    compact_if_needed(true);
  }

  void compact_if_needed(bool force = false){
    if (offset == 0) return;
    if (offset >= bytes.size()) { clear(); return; }
    if (force || offset >= 4096u || offset * 2 >= bytes.size()) {
      bytes.erase(bytes.begin(), bytes.begin() + (std::ptrdiff_t)offset);
      offset = 0;
    }
  }
};

inline uint32_t dat_le32_at(const SlidingByteBuffer& v, size_t off){
  if (v.size() < off + 4) return 0;
  size_t base = v.offset + off;
  return (uint32_t)v.bytes[base] |
         ((uint32_t)v.bytes[base+1] << 8) |
         ((uint32_t)v.bytes[base+2] << 16) |
         ((uint32_t)v.bytes[base+3] << 24);
}

struct BackendConfigSB {
  std::string control_bind_ip = "127.0.0.1"; // UI控制通道
  uint16_t    control_port    = 54320;
  std::string sensors_bind_ip = "192.168.137.201"; // 传感器通道
  uint16_t    sensors_port    = 55321;
  std::string uwb_bind_ip     = "192.168.137.201"; // UWB/GPS通道
  uint16_t    uwb_port        = 54322;
  bool        auto_uuid_on_connect = true;         // 新连后自动请求UUID（默认启用）
  bool        auto_ntp_after_uuid = false;         // 默认不自动NTP，需显式点击或设置开启
  bool        auto_sta_status_poll = false;        // 默认关闭周期性 STA 状态轮询
  int         ntp_initial_delay_ms = 1200;         // 首次NTP的基础延迟，避免设备刚重启未就绪
  int         retry_interval_ms = 3000;            // 自动请求重试间隔
  int         max_uuid_retries = 5;                // UUID自动请求最多次数（含首次）
  int         max_ntp_retries  = 5;                // NTP自动请求最多次数（含首次）
  // TCP keepalive configuration (to detect power-off quicker)
  int         ka_idle_sec      = 2;                // idle seconds before keepalive probes
  int         ka_interval_sec  = 1;                // seconds between keepalive probes
  int         ka_probes        = 3;                // number of probes (Linux only)
  // Recv timeout to periodically check liveness
  int         rcv_timeout_ms   = 1000;             // SO_RCVTIMEO in milliseconds
  // Aggressive inactivity close: proactively drop if no RX for this duration (0=disabled)
  int         aggressive_disconnect_ms = 0;
  // Sensor RX parse workers: decouple recv from protocol parsing under high device counts.
  int         sensor_parser_workers = 0;
  size_t      sensor_parser_queue_limit_bytes = 16u * 1024u * 1024u;
  size_t      sensor_receive_buffer_bytes = 512u * 1024u; // per TCP socket; keep 100-device memory bounded
  size_t      max_sensor_connections = 256;       // hard cap for connection bursts
  std::string uwb_range_log_dir = "logs/uwb_range";
  bool        uwb_range_log_enabled = true;
  bool        telemetry_enabled = false;
  std::string telemetry_endpoint_url = "http://111.229.149.41/api/v1/telemetry/events";
  std::string telemetry_api_key;
  std::string telemetry_source_mode = "local";
  std::string telemetry_site_id;
  std::string telemetry_collector_id;
  std::string telemetry_outbox_path = "logs/telemetry_outbox.jsonl";
};

class SplitBackendServer {
public:
  explicit SplitBackendServer(const BackendConfigSB& cfg);
  ~SplitBackendServer();

  void run();
  void stop();
  std::string console_status_json();

private:
  // listeners
  void control_listener_loop();          // JSON控制端口(127.0.0.1:54320)
  void sensors_listener_loop();          // 54321
  void uwb_listener_loop();              // 54322

  // per-client loops
  void handle_control_client(SOCKET s);
  void handle_sensors_client(SOCKET s, const std::string& ip, uint64_t sessionId);
  void handle_uwb_client(SOCKET s, const std::string& ip);

  // json helpers
  bool send_json(SOCKET s, const simple_json::Value& v);
  bool recv_json(SOCKET s, simple_json::Value& out);
  void push_event(const simple_json::Value& payload);

  // actions
  void act_hello(const std::string& id);
  void act_list_devices(const std::string& id);
  void act_status_snapshot(const std::string& id);
  void act_control_sensor_collection(const std::string& id, const simple_json::Value& params);
  void act_get_sensor_collection_status(const std::string& id, const simple_json::Value& params);
  void act_query_sensor_battery(const std::string& id, const simple_json::Value& params);
  void act_send_sensor_at_command(const std::string& id, const simple_json::Value& params);
  void act_send_slpc_command(const std::string& id,
                             uint64_t packed_param,
                             const std::vector<uint8_t>& payload,
                             const std::vector<std::string>& requested_targets,
                             bool apply_to_all,
                             int delay_ms,
                             const std::string& normalized_command,
                             const std::string& normalized_template,
                             const std::string& normalized_param);
  void act_send_sensor_config(const std::string& id, const simple_json::Value& params);
  void act_set_sensor_trigger_mode(const std::string& id, const simple_json::Value& params);
  void act_set_sensor_uuid(const std::string& id, const simple_json::Value& params);
  void act_send_raw(const std::string& id, const simple_json::Value& params);
  void act_broadcast_raw(const std::string& id, const simple_json::Value& params);
  void act_set_options(const std::string& id, const simple_json::Value& params);
  void act_udp_brod(const std::string& id);
  void act_send_uwb_host_config(const std::string& id, const simple_json::Value& params);
  void act_set_uwb_calibration_mode(const std::string& id, const simple_json::Value& params);
  void act_set_uwb_range_logging(const std::string& id, const simple_json::Value& params);
  void act_get_uwb_range_logging(const std::string& id, const simple_json::Value& params);
  void act_uwb_calibration_update(const std::string& id, const simple_json::Value& params);
  void act_save_data(const std::string& id, const simple_json::Value& params);
  // Adjust mode (auto gain) actions
  void act_adjust_mode_start(const std::string& id, const simple_json::Value& params);
  void act_adjust_mode_stop(const std::string& id, const simple_json::Value& params);
  // OTA actions (UI -> backend)
  void act_ota_start(const std::string& id, const simple_json::Value& params);
  void act_ota_sd_flash(const std::string& id, const simple_json::Value& params);
  void act_ota_start_broadcast(const std::string& id, const simple_json::Value& params);
  void act_ota_sd_flash_broadcast(const std::string& id, const simple_json::Value& params);
  void act_finish_sd_upload_all(const std::string& id, const simple_json::Value& params);
  void act_sd_upload_start(const std::string& id, const simple_json::Value& params);
  void act_sd_upload_cancel(const std::string& id, const simple_json::Value& params);

  // utils
  static bool send_all(SOCKET s, const void* data, size_t len);
  static bool recv_all(SOCKET s, void* data, size_t len);
  static std::string sock_peer_ip(SOCKET s);
  size_t current_sensors_count();
  // device label helpers
  std::string device_label(const std::string& ip);
  std::string resolve_sensor_target_ip(const std::string& token,
                                       std::string* matched_uuid_suffix = nullptr,
                                       bool* remapped = nullptr,
                                       uint64_t* session_id = nullptr);
  simple_json::Value describe_sensor_target(const std::string& token,
                                            const std::string& resolved_ip,
                                            const std::string& matched_uuid_suffix,
                                            bool remapped,
                                            bool* sendable = nullptr);
  void remember_recent_uwb_measure_channel(const std::string& ip, uint8_t measure_channel);
  uint8_t recent_uwb_measure_channel(const std::string& ip);
  struct UwbCalibrationEntry {
    int channel{0};
    double coord_meters{0};
    std::string uuid6;
    size_t sample_count{0};
    size_t received_sample_count{0};
    double average_meters{0.0};
    double query_meters{-1.0}; // Negative for legacy profiles indexed by reference distance.
    double actual_meters{0.0};
    double offset_meters{0.0};
    double min_meters{0.0};
    double max_meters{0.0};
    std::string updated_at;
  };
  static std::string make_uwb_calibration_key(int channel, double coord_meters);
  void load_uwb_calibration_cache();
  void save_uwb_calibration_cache(const simple_json::Value* append_history_item = nullptr,
                                  const std::map<std::string,UwbCalibrationEntry>* staged = nullptr);
  void apply_distance_profile(SOCKET, const std::string&, const simple_json::Value&);
  bool uwb_calibration_mode_active_now();
  void clear_uwb_calibration_mode(const std::string& reason);
  bool apply_uwb_calibration(uint8_t channel,
                             double raw_distance_meters,
                             double* corrected_distance_meters,
                             double* offset_meters,
                             std::string* source) const;
  bool record_sensor_uuid(const std::string& ip, const std::string& uuid_full_hex, uint64_t session_id);
  static void tag_sensor_session(simple_json::Value& data, uint64_t session_id) {
    data["session_id"] = std::to_string(session_id);
    data["connection_session_id"] = static_cast<double>(session_id);
  }
  void maybe_notify_first_dat_format(const std::string& ip, bool is_flag2);
  void validate_dat_timestamp(const std::string& ip,
                              const std::string& uuid_suffix,
                              uint64_t timestamp_us,
                              const char* frame_format);
  size_t forward_raw_to_uwb_clients(const uint8_t* data, size_t len);
  bool try_forward_sta_uwb_raw(const std::string& ip, const uint8_t* data, size_t len);
  simple_json::Value dispatch_sensor_command(const std::vector<uint8_t>& payload,
                                             const std::vector<std::string>& requested_targets,
                                             bool apply_to_all,
                                             int delay_ms,
                                             const std::string& channel = "sensors");

  // transport (implemented in transport.cpp)
  bool tx_send_to_device(const std::string& channel,
                         const std::string& ip,
                         const std::vector<uint8_t>& data,
                         bool exact_ip = false);
  simple_json::Value tx_broadcast_collect(const std::string& channel,
                                          const std::vector<uint8_t>& data,
                                          int delay_ms);
  // Send to a specific list of IPs and collect results
  simple_json::Value tx_send_list_collect(const std::string& channel,
                                          const std::vector<uint8_t>& data,
                                          const std::vector<std::string>& ips,
                                          int delay_ms);
  void rx_handle_sensors_bytes(const std::string& ip, uint64_t session_id, const uint8_t* data, size_t len);
  void rx_handle_uwb_bytes(const std::string& ip, const uint8_t* data, size_t len);
  void publish_device_stats();
  void report_telemetry_event(const std::string& event_name,
                              const simple_json::Value& event,
                              const std::string& sensor_ip = {},
                              const std::string& session_id = {});
  bool should_publish_device_stats(const std::string& ip, bool force = false);
  void start_sensor_parser_workers();
  void stop_sensor_parser_workers();
  void sensor_parser_loop(size_t shard_index);
  bool enqueue_sensor_rx(const std::string& ip, uint64_t session_id, const uint8_t* data, size_t len);
  uint64_t begin_sensor_session(const std::string& ip);
  uint64_t current_sensor_session(const std::string& ip);
  bool try_handle_ota(const std::string& ip, uint64_t session_id, const uint8_t* data, size_t len);
  // Helper for auto-adjust based on metrics from DAT frames
  void maybe_adjust_gain(const std::string& ip,
                         const AutoAdjustWaveMetrics& metrics,
                         uint8_t bit_depth,
                         uint64_t event_timestamp_us);
  void boost_missing_device_gain(const std::string& ip,
                                uint64_t impact_time_us,
                                uint64_t impact_sequence);
  void enqueue_auto_gain_record(const std::string& uuid,
                                uint64_t impact_time_us,
                                uint64_t impact_sequence,
                                uint8_t current_gain,
                                double input_dbfs,
                                bool adjusted,
                                uint8_t after_gain);
  struct AutoGainCommand {
    enum class Type { Query, Set };
    Type type{Type::Query};
    std::string ip;
    std::vector<uint8_t> packet;
    uint8_t current_gain{128};
    uint8_t target_gain{128};
    uint64_t impact_time_us{0};
    uint64_t impact_sequence{0};
    double input_dbfs{-120.0};
    std::string uuid;
    std::string success_status;
    std::string failure_status;
    bool missing_peer{false};
  };
  bool enqueue_auto_gain_command(AutoGainCommand&& command);
  void start_auto_gain_command_worker();
  void stop_auto_gain_command_worker();
  void auto_gain_command_loop();
  simple_json::Value build_devices_result();
  simple_json::Value build_status_snapshot_result();
  simple_json::Value build_sensor_collection_status_result(bool refresh_requested);

private:
  BackendConfigSB cfg_;
  std::unique_ptr<TelemetryReporter> telemetry_reporter_;
  std::mutex telemetry_rate_mtx_;
  std::map<std::string, std::chrono::steady_clock::time_point> telemetry_last_report_at_;
  // These options can be changed by the UI while listener/housekeeper threads
  // are running. Keep their live values atomic instead of mutating cfg_ across
  // threads (which is a C++ data race).
  std::atomic_bool auto_uuid_on_connect_enabled_{true};
  std::atomic_bool auto_ntp_after_uuid_enabled_{false};
  std::atomic_bool auto_sta_status_poll_enabled_{false};
  std::atomic_int ntp_initial_delay_ms_{1200};
  std::atomic_int keepalive_idle_sec_{2};
  std::atomic_int keepalive_interval_sec_{1};
  std::atomic_int keepalive_probes_{3};
  std::atomic_int receive_timeout_ms_{1000};
  std::atomic_int aggressive_disconnect_ms_{0};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> stop_started_{false};
  std::chrono::steady_clock::time_point started_steady_at_{};
  std::chrono::system_clock::time_point started_sys_at_{};

  // listener sockets
  SOCKET control_ls_{INVALID_SOCKET};
  SOCKET sensors_ls_{INVALID_SOCKET};
  SOCKET uwb_ls_{INVALID_SOCKET};

  std::thread control_th_;
  std::thread sensors_th_;
  std::thread uwb_th_;
  std::mutex join_mtx_;
  void join_all_threads();

  // Client handlers are detached so completed connections do not accumulate
  // joinable std::thread objects. Track every live socket/handler explicitly so
  // stop() can unblock them and wait before this server object is destroyed.
  std::mutex client_handlers_mtx_;
  std::condition_variable client_handlers_cv_;
  std::multiset<SOCKET> active_client_sockets_;
  size_t active_client_handlers_{0};
  bool register_client_handler(SOCKET socket);
  void unregister_client_handler(SOCKET socket);
  void shutdown_and_wait_for_client_handlers();

  // connection maps
  std::mutex map_mtx_;
  std::map<std::string, SOCKET> sensors_conns_;  // ip->socket
  std::atomic<size_t> active_sensor_handlers_{0};
  std::map<std::string, SOCKET> uwb_conns_;      // ip->socket
  std::map<std::string, SensorInfo> sensors_meta_; // ip->SensorInfo
  std::map<std::string, uint8_t> recent_uwb_measure_channels_; // ip->last sent ranging channel
  std::string scope_epoch_,scope_id_;
  std::map<std::string,bool> scope_members_;
  struct FastRequest {
    uint64_t session;
    unsigned id, role, peer, self;
    std::string tail;
  };
  std::map<std::string,FastRequest> fast_requests_;
  struct ResidentEndpoint {
    std::string ip, uuid, session, identity;
    uint16_t address=0;
    unsigned role=0;
    unsigned timeouts=0;
  };
  struct ResidentPending {
    ResidentEndpoint source, target;
    std::string token, epoch, tail;
    v2_request request{}, range{};
    bool target_active=false;
    std::chrono::steady_clock::time_point deadline;
  } resident_pending_;
  std::map<std::string,ResidentEndpoint> resident_roles_;
  uint32_t resident_seq_=0, resident_scope_=0;
  bool resident_current_locked(const ResidentEndpoint&);
  void resident_reset_locked();
  bool resident_next_locked();
  void resident_request(const std::string&,const simple_json::Value&);
  void parse_resident(const std::string&,uint64_t,const uint8_t*,size_t);
  void parse_fast(const std::string&,uint64_t,const uint8_t*,size_t);
  std::map<std::string,unsigned> scope_pending_;
  std::map<std::string,UwbCalibrationEntry> scope_default_;
  bool scope_member_locked(const std::string&,unsigned);
  bool scope_packet_locked(const std::string&,const std::vector<uint8_t>&);
  simple_json::Value scope_snapshot_locked();
  void set_project_scope(SOCKET,const std::string&,const simple_json::Value&);
  mutable std::mutex uwb_calibration_mtx_;
  std::map<std::string, UwbCalibrationEntry> uwb_calibration_by_key_;
  std::atomic_bool uwb_calibration_mode_active_{false};
  std::atomic<int64_t> uwb_calibration_mode_deadline_ms_{0};
  UwbRangeLogger uwb_range_logger_;
  std::map<std::string, std::string> uuid_to_sensor_ip_; // full uuid hex -> latest ip
  // TCP stream buffers are isolated by connection session.  This prevents a
  // reconnect from mixing a partial old frame with bytes from the new socket.
  std::map<std::string, std::map<uint64_t, SlidingByteBuffer>> sensors_rxbufs_;
  // UI diagnostic switch. Disabled by default because raw sensor byte events
  // can be large while waveform streaming is active.
  std::atomic_bool ui_raw_sensor_bytes_enabled_{false};
  // A desktop UI consumes downsampled waveforms, whereas the headless cloud
  // bridge consumes complete DAT frames.  Do not encode and transmit both
  // high-rate streams unless a control client explicitly asks for them.
  std::atomic_bool ui_wave_samples_enabled_{true};
  std::atomic_bool sensor_dat_frame_stream_enabled_{false};

  struct SensorRxChunk {
    std::string ip;
    uint64_t session_id{0};
    std::vector<uint8_t> data;
  };
  struct SensorParserShard {
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<SensorRxChunk> queue;
    size_t queued_bytes{0};
  };
  std::mutex sensors_session_mtx_;
  std::map<std::string, uint64_t> sensor_session_ids_;
  std::map<std::string, size_t> sensor_parser_shard_by_ip_;
  size_t next_sensor_parser_shard_{0};
  std::deque<SensorParserShard> sensor_parser_shards_;
  std::vector<std::thread> sensor_parser_workers_;

  // SLPC is the generic AT command with a mandatory device-side confirmation.
  // Keep one short-lived pending transaction per sensor so the stream parser
  // can correlate the fixed 19-byte STA/ERR reply with its request.
  struct SlpcPending {
    bool active{false};
    bool done{false};
    bool success{false};
    bool disconnected{false};
    uint32_t expected_wakeup_s{0};
    uint32_t expected_sleep_s{0};
    uint32_t received_wakeup_s{0};
    uint32_t received_sleep_s{0};
    uint64_t error_code{0};
    uint64_t session_id{0};
    int attempt{0};
    std::string reply_state;
  };
  std::mutex slpc_mtx_;
  std::condition_variable slpc_cv_;
  std::map<std::string, SlpcPending> slpc_pending_;

  // single UI control connection (optional)
  std::mutex ctrl_mtx_;
  SOCKET ctrl_client_{INVALID_SOCKET};
  struct PendingCtrlEvent {
    std::string event_name;
    std::string coalesce_key;
    std::string payload;
    bool droppable{false};
  };
  std::mutex ctrl_event_queue_mtx_;
  std::condition_variable ctrl_event_queue_cv_;
  std::condition_variable ctrl_event_space_cv_;
  std::deque<PendingCtrlEvent> ctrl_event_queue_;
  size_t ctrl_event_queue_bytes_{0};
  size_t ctrl_event_queue_limit_bytes_{16u * 1024u * 1024u};
  std::mutex status_line_debounce_mtx_;
  std::string last_status_line_payload_;
  std::chrono::steady_clock::time_point last_status_line_at_{};
  std::thread ctrl_event_sender_th_;
  void start_ctrl_event_sender();
  void stop_ctrl_event_sender();
  void ctrl_event_sender_loop();
  bool enqueue_ctrl_event(PendingCtrlEvent&& event);

  // parsers (each returns true if matched and handled)
  bool try_handle_ntp(const std::string& ip, const uint8_t* data, size_t len);
  bool try_handle_sync_result(const std::string& ip, const uint8_t* data, size_t len);
  bool try_handle_bat(const std::string& ip, const uint8_t* data, size_t len);
  bool try_handle_sts3_status_frame(const std::string& ip, uint64_t session_id, const std::vector<uint8_t>& frame);
  bool try_handle_sta_status_frame(const std::string& ip, uint64_t session_id, const std::vector<uint8_t>& frame);
  bool try_handle_cpu_drift_status_frame(const std::string& ip, const std::vector<uint8_t>& frame);
  bool try_handle_cfg(const std::string& ip, const uint8_t* data, size_t len);
  // Extra query decoders
  bool try_handle_version(const std::string& ip, uint64_t session_id, const uint8_t* data, size_t len);
  bool try_handle_pps(const std::string& ip, const uint8_t* data, size_t len);
  // UWB ranging result parser: STA\x00 UWB\x00 <10B LE para or legacy 8B para> EST
  bool try_handle_sta_uwb(const std::string& ip, const uint8_t* data, size_t len);
  // UWB/GPS: 19B 状态与时间帧解析（与 UUID 同路径的 sensors 通道也适用）
  bool try_handle_pps_status19(const std::string& ip, const uint8_t* data, size_t len);
  bool try_handle_pps_time19(const std::string& ip, const uint8_t* data, size_t len);
  bool try_handle_gps_timeoffset19(const std::string& ip, const uint8_t* data, size_t len);
  bool try_handle_gain(const std::string& ip, const uint8_t* data, size_t len);
  // Timeoffset parser: STA0 TIME <8B LE> EST (offset in microseconds)
  bool try_handle_timeoffset(const std::string& ip, const uint8_t* data, size_t len);
  // Gain helper with anti-jitter debounce
  bool push_gain_filtered(const std::string& ip, uint64_t raw, bool immediate = false, const char* source = nullptr);
  bool try_handle_uwb_measure_feedback(const std::string& ip, const char* buf, int len);
  bool try_handle_cmd_error(const std::string& ip, const char* buf, int len);
  bool try_handle_slpc_reply(const std::string& ip, const std::vector<uint8_t>& frame);
  void mark_slpc_disconnected(const std::string& ip, uint64_t session_id);
  // DAT frame handlers (implemented in dedicated .cpp files)
  bool try_handle_dat18_frame(const std::string& ip,
                              const std::vector<uint8_t>& frame,
                              bool check_timestamp = true, uint64_t session_id = 0);
  bool try_handle_dat24_frame(const std::string& ip,
                              const std::vector<uint8_t>& frame,
                              bool check_timestamp = true, uint64_t session_id = 0);
  void publish_cloud_sensor_dat_frame(const std::string& ip,
                                      const std::string& uuid_full_hex,
                                      const std::string& uuid6,
                                      const std::vector<uint8_t>& frame,
                                      int bit_depth,
                                      bool is_flag2);
  // SD 上传确认帧与统计
  bool try_handle_file_confirm(const std::string& ip, const char* buf, int len);
  bool try_handle_sd_protocol_frame(const std::string& ip, const sdproto::Frame& frame);
  bool replay_sd_manifest_file(const std::string& ip, const std::string& path);
  bool send_sd_protocol_frame(const std::string& ip,
                              sdproto::FrameType type,
                              uint32_t transfer_id,
                              uint32_t sequence,
                              const std::vector<uint8_t>& payload);
  void prearm_sd_upload_sessions(const std::vector<std::string>& ips);
  void publish_sd_upload_stats(bool force = false);
  void publish_sd_upload_log(const std::string& ip,
                             const std::string& phase,
                             const std::string& text,
                             uint32_t transfer_id = 0,
                             uint32_t sequence = 0,
                             bool error = false);
  std::string sd_upload_session_snapshot(const std::string& ip);
  void audit_sd_upload_temp_files(const std::string& reason);
  void recover_sd_upload_temp_files_for_device(const std::string& ip,
                                               const std::string& expected_temp_path,
                                               uint32_t expected_transfer_id,
                                               const std::string& reason);

  // ---- Auto adjust (GAIN) state ----
  struct AdjustParams {
    uint32_t cooldown_ms{1200};
#if SB_USE_LEGACY_AUTO_GAIN
    uint8_t model3_min{0};
    uint8_t model3_max{255};
#else
    uint8_t model3_min{16};
    uint8_t model3_max{240};
#endif
    uint8_t model3_default{128};
    uint8_t model4_min{0};
    uint8_t model4_max{255};
    uint8_t model4_default{128};
#if SB_USE_LEGACY_AUTO_GAIN
    double target_low_ratio{0.86};
    double target_high_ratio{0.93};
#else
    // New ADC-utilization controller. All thresholds are fractions of the
    // signed 24-bit ADC full scale, independent of the UI voltage display.
    double target_low_ratio{0.80};
    double target_high_ratio{0.90};
#endif
    double clipping_ratio{0.98};
    double clipping_target_ratio{0.85};
    double minimum_adjust_db{1.0};
    double normal_max_adjust_db{12.0};
    double clipping_max_adjust_db{15.0};
    double missing_boost_db{3.0};
    uint32_t missing_confirm_events{1};
    double quiet_peak_v{0.12};
    double strike_trigger_v{0.30};
    double center_deadband_v{0.05};
    bool dry_run{false};
  };
  struct AdjustRuntimeState {
    enum class Phase { MeasureAtMinimumGain, VerifyTargetGain, Complete };
    Phase phase{Phase::MeasureAtMinimumGain};
    uint32_t verification_attempts{0};
    int model3_low_bound{0};
    int model3_high_bound{255};
    int quiet_centered_frames{0};
    int stable_hit_count{0};
    bool strike_armed{false};
    bool model3_locked{false};
    int model3_locked_value{-1};
  };
  struct AdjustImpactGroupState {
    std::set<std::string> seen_devices;
    std::set<std::string> detected_devices;
    bool missing_gain_applied{false};
  };
  std::mutex adjust_mtx_;
  std::map<std::string, bool> adjust_on_;                              // ip -> enabled
  std::map<std::string, AdjustParams> adjust_cfg_;                     // ip -> params
  std::map<std::string, std::chrono::steady_clock::time_point> adjust_cooldown_until_; // ip -> until
  std::map<std::string, uint8_t> adjust_start_model3_;                 // ip -> model3 snapshot when adjust mode started
  std::map<std::string, bool> adjust_start_model3_pending_;            // ip -> waiting initial gain query result
  std::map<std::string, uint8_t> last_set_model3_;                     // ip -> last known/assumed model3 gain position
  std::map<std::string, uint8_t> pending_model3_target_;                // ip -> automatic GAIN target awaiting device reply
  std::map<std::string, uint8_t> auto_last_commanded_model3_;           // ip -> last automatic GAIN successfully sent
  std::map<std::string, uint8_t> last_set_model4_;                     // ip -> last known/assumed model4 offset position
  std::map<std::string, AdjustRuntimeState> adjust_runtime_;           // ip -> tuning runtime state
  std::map<std::string, uint64_t> adjust_impact_sequence_;              // ip -> detected impact number while auto-adjust is enabled
  std::map<uint64_t, uint64_t> adjust_impact_group_sequence_;             // timestamp bucket -> shared impact number
  std::map<uint64_t, uint64_t> adjust_impact_group_time_us_;              // timestamp bucket -> canonical time of the impact group
  std::map<uint64_t, std::set<std::string>> adjust_impact_group_devices_; // timestamp bucket -> devices already recorded
  std::map<uint64_t, AdjustImpactGroupState> adjust_impact_groups_;         // simultaneous impact coordination
  std::map<std::string, uint32_t> adjust_missing_streak_;                   // consecutive peer-confirmed misses per device
  uint64_t adjust_next_group_sequence_{0};

  struct AutoGainRecord {
    std::string uuid;
    uint64_t impact_time_us{0};
    uint64_t impact_sequence{0};
    uint8_t current_gain{0};
    double input_dbfs{0.0};
    bool adjusted{false};
    uint8_t after_gain{0};
    uint64_t queue_sequence{0};
    std::filesystem::path session_csv_path;
  };
  std::mutex auto_gain_records_mtx_;
  std::condition_variable auto_gain_records_cv_;
  std::condition_variable auto_gain_records_flushed_cv_;
  std::deque<AutoGainRecord> auto_gain_records_;
  size_t auto_gain_records_limit_{8192};
  uint64_t auto_gain_records_enqueued_{0};
  uint64_t auto_gain_records_completed_{0};
  std::atomic_bool auto_gain_writer_stop_{false};
  std::thread auto_gain_writer_th_;
  std::mutex auto_gain_session_mtx_;
  std::filesystem::path auto_gain_session_csv_path_;
  void begin_auto_gain_session();
  void finish_auto_gain_session();
  void start_auto_gain_writer();
  void stop_auto_gain_writer();
  void auto_gain_writer_loop();

  // Automatic gain commands must never block a sensor parser shard.  Keep
  // one in-flight or queued command per device and bound the global queue;
  // under pressure a command is skipped, while waveform parsing continues.
  std::mutex auto_gain_commands_mtx_;
  std::condition_variable auto_gain_commands_cv_;
  std::deque<AutoGainCommand> auto_gain_commands_;
  std::set<std::string> auto_gain_command_ips_;
  size_t auto_gain_commands_limit_{256};
  std::atomic_bool auto_gain_command_stop_{false};
  std::thread auto_gain_command_th_;

  // OTA sessions (implemented in ota.cpp)
  struct OtaSession {
    uint64_t connectionId{0};
    uint64_t transferId{0};
    std::shared_ptr<const std::vector<uint8_t>> bin;
    uint32_t totalPackets{0};
    size_t   chunk{5*1024};
    uint8_t  sd_slot{1};
    uint8_t  step1_code_base{0x01}; // 0x01..0x05 for send, 0x06..0x0A for SD flash
    uint32_t command{1};
    bool     finalSent{false};
    bool     hasLastPacket{false};
    uint32_t lastPacketIndex{0};
    uint32_t watchdogRetries{0};
    std::chrono::steady_clock::time_point lastDeviceRequestAt{};
    std::chrono::steady_clock::time_point lastSendAt{};
    std::string name;
    std::string projectEpoch, targetIdentity;
  };
  bool ota_target_locked(const std::string& ip, const OtaSession& session);
  std::mutex ota_mtx_;
  std::map<std::string, OtaSession> ota_sessions_; // key: ip
  bool ota_send_step1(const std::string& ip, const OtaSession& s, bool start = false);
  bool ota_write(const std::string& ip, const OtaSession& s, const std::vector<uint8_t>& data,
                 bool start, bool finish, int64_t packetIndex = -1);
  simple_json::Value ota_broadcast(const std::vector<std::string>& ips, OtaSession& command,
                                  int retries, int delayMs);
  bool ota_send_packet(const std::string& ip, uint32_t pktIndex, const OtaSession& s);
  bool ota_send_finish(const std::string& ip, const OtaSession& s);
  bool ota_parse_device_request(const char* buf, int len, uint64_t& pktIndexOut);
  void ota_watchdog_tick();

  // Raw history buffer per device for one-shot save
  std::mutex raw_data_mtx_;
  struct RawDeviceFrameBuffer {
    std::deque<std::vector<uint8_t>> frames;
    size_t bytes{0};
  };
  std::map<std::string, RawDeviceFrameBuffer> raw_device_data_;

  // SD 卡上传会话（按设备）
  struct SdUploadSession {
    bool     pending{false};
    bool     active{false};
    bool     finished{false};
    std::string path;      // 目标文件路径（data/YYYYMMDD/<uuid6>_YYYYMMDD.dat）
    // Per-device directory/file state.  These flags avoid repeating the same
    // filesystem metadata call for every DAT frame in one upload.
    std::string prepared_directory;
    bool     directory_ready{false};
    std::string uuid6;     // 当前设备的UUID后缀（用于命名）
    uint64_t packets{0};   // 已写入的DAT包数
    uint64_t bytes{0};     // 已写入字节数
    uint64_t write_failures{0}; // 最终写入失败次数（重试后仍失败）
    // SD upload fast-path bookkeeping. Normal TCP reception does not use it.
    uint64_t bytes_since_flush{0};
    uint64_t bytes_since_space_check{0};
    uint64_t available_bytes{0};
    bool disk_space_known{false};
    std::chrono::steady_clock::time_point last_flush_at{};
    std::chrono::steady_clock::time_point last_space_check_at{};
    std::chrono::steady_clock::time_point last_stats_at{};
    uint64_t connection_session_id{0};
    std::shared_ptr<std::mutex> io_mtx{std::make_shared<std::mutex>()};
    bool     upload_marker_written{false};
    std::set<std::string> file_markers_written;
    // Manifest protocol session state; legacy AT+FILE fields remain intact.
    bool     manifest_mode{false};
    uint32_t transfer_id{0};
    uint32_t manifest_packet_size{0};
    uint32_t manifest_packet_count{0};
    uint64_t manifest_total_bytes{0};
    uint32_t manifest_crc32{0};
    uint32_t manifest_next_sequence{1};
    uint32_t manifest_round_id{0};
    uint64_t manifest_received_packets{0};
    uint64_t manifest_received_bytes{0};
    std::chrono::steady_clock::time_point last_progress_at{};
    uint32_t last_packet_index{0};
    bool     has_last_packet{false};
    bool     progress_stall_reported{false};
    uint64_t manifest_crc_errors{0};
    uint64_t manifest_duplicates{0};
    bool     manifest_replayed{false};
    bool     manifest_local_finalized{false};
    std::vector<uint8_t> manifest_received_bitmap;
    std::string manifest_temp_path;
    std::string manifest_final_path;
    std::fstream manifest_stream;
    std::ofstream stream;
  };
  std::mutex sd_mtx_;
  std::map<std::string, SdUploadSession> sd_sessions_; // key: ip
  std::shared_ptr<std::mutex> sd_io_mutex_for(const std::string& ip);
  // SD statistics are a full snapshot of every device.  Keep the snapshot
  // event stream bounded globally so many simultaneous uploads cannot flood
  // the single UI control connection.
  std::mutex sd_stats_publish_mtx_;
  std::chrono::steady_clock::time_point sd_stats_last_published_at_{};

  // auto request tasks (UUID/NTP) with timeout retries
  struct Pending { int attempts{0}; std::chrono::steady_clock::time_point due; };
  std::mutex tasks_mtx_;
  std::map<std::string, Pending> uuid_tasks_;
  std::map<std::string, Pending> ntp_tasks_;
  std::thread housekeeper_th_;
  void housekeeper_loop();
  void schedule_uuid_task(const std::string& ip, bool already_sent);
  void schedule_ntp_task(const std::string& ip, int initial_delay_ms, uint64_t session_id = 0);
  void clear_uuid_task(const std::string& ip, uint64_t session_id = 0);
  void clear_ntp_task(const std::string& ip);
  bool is_sd_upload_active(const std::string& ip);
  void abort_sd_upload_on_reconnect(const std::string& ip, uint64_t new_session_id);

  // 事件缓存：当 UI 未连接时暂存，UI 连接后立即补发
  std::mutex event_cache_mtx_;
  std::deque<simple_json::Value> event_cache_;
  // Keep enough room for the per-packet SD diagnostics of two simultaneous
  // uploads instead of discarding the middle of a transfer while UI reconnects.
  size_t event_cache_max_{4096};
  void flush_event_cache(SOCKET s);
  void send_initial_snapshot(SOCKET s);

  // ---- Gain debounce state ----
  std::map<std::string, uint64_t> gain_last_seen_;
  std::map<std::string, int>      gain_seen_count_;
  std::map<std::string, uint64_t> gain_last_published_;
  std::map<std::string, std::chrono::steady_clock::time_point> gain_last_pub_at_;

  // ---- Device stats throttling ----
  std::mutex device_stats_pub_mtx_;
  std::chrono::steady_clock::time_point device_stats_last_pub_at_{};

  // ---- TCP-based reboot detection ----
  // 最近一次 TCP 断开时间（system_clock），用于在下一次连接时判断重启
  std::map<std::string, std::chrono::system_clock::time_point> last_tcp_disconnect_at_;
  // 重启告警的冷却期（避免短时内重复告警）
  std::map<std::string, std::chrono::steady_clock::time_point> reboot_tcp_cooldown_until_;

  // DAT timestamp anomaly detection. Timestamps are epoch microseconds after
  // CPU-drift correction; only recent packets from other devices participate
  // in the cross-device comparison.
  struct DatTimestampObservation {
    uint64_t timestamp_us{0};
    std::chrono::steady_clock::time_point received_at{};
  };
  std::mutex dat_timestamp_mtx_;
  std::map<std::string, DatTimestampObservation> dat_timestamp_observations_;
  std::map<std::string, std::chrono::steady_clock::time_point> dat_timestamp_alarm_cooldown_;
  // Normal streaming packets are one second apart; only clearly impossible
  // timestamp jumps should raise an alarm.
  static constexpr int64_t dat_timestamp_computer_threshold_us_{60'000'000};
  static constexpr int64_t dat_timestamp_peer_threshold_us_{5'000'000};
  static constexpr int dat_timestamp_peer_freshness_ms_{2'000};
  static constexpr int dat_timestamp_alarm_cooldown_sec_{5};

  // 电池低电量告警按设备做边沿触发：低于阈值只告警一次，恢复后允许再次触发。
  std::mutex battery_alarm_mtx_;
  std::map<std::string, bool> battery_low_alarm_active_;
  void publish_battery_alarm_if_needed(const std::string& ip, uint32_t battery_mv, int battery_percent);
};
