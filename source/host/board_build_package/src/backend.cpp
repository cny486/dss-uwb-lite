#include "backend.h"
#include "../../common/RangeModel.h"
#include "base64.h"
#include "logger.h"
#include "uuid_proto.h"
#include <iostream>
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <random>
#include <sstream>
#include <set>
#include <vector>

#ifdef _WIN32
#  include <windows.h>
#  include <Mstcpip.h>
#  include <iphlpapi.h>
#else
#  include <cerrno>
#  include <limits.h>
#  include <unistd.h>
#  include <netinet/tcp.h>
#endif

using namespace std::chrono_literals;
using clock_sys = std::chrono::system_clock;

namespace {
// Commands, automatic protocol replies and OTA workers may target the same
// sensor concurrently. Serialize complete packet writes per socket so partial
// send() calls cannot interleave two device commands on the TCP byte stream.
std::array<std::mutex, 256> g_socket_send_mutexes;

// Serialize a given IP's registration, startup, and exit, without holding
// map_mtx_ across event delivery or acquiring tasks_mtx_ underneath it.
std::mutex& sensor_lifecycle_mutex(const std::string& ip) {
  static std::array<std::mutex, 256> locks;
  return locks[std::hash<std::string>{}(ip) % locks.size()];
}

// STS3 request identifiers are echoed by the device in the 168-byte reply.
// Keep them non-zero and monotonic across the backend process.  The protocol
// scope is one TCP connection; using a process-wide generator still prevents
// collisions when a status poll fans out to several connections.
std::atomic<uint32_t> g_status_request_id{1u};

uint32_t next_status_request_id() {
  uint32_t id = g_status_request_id.fetch_add(1u, std::memory_order_relaxed);
  if (id == 0u) {
    id = g_status_request_id.fetch_add(1u, std::memory_order_relaxed);
    if (id == 0u) id = 1u;
  }
  return id;
}

std::mutex& socket_send_mutex(SOCKET socket) {
  return g_socket_send_mutexes[static_cast<size_t>(socket) % g_socket_send_mutexes.size()];
}
}

static std::vector<uint8_t> build_sd_upload_start_command(){
  // The device-side host adapter intentionally uses the legacy 19-byte
  // AT+FILE command.  The command parameter is the packed little-endian
  // value 0x1FFFFFFFFFFFFFFF; packet size is fixed by the device at 15 KB.
  std::vector<uint8_t> packet(19u, 0u);
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = 0x00;
  packet[4] = 'F'; packet[5] = 'I'; packet[6] = 'L'; packet[7] = 'E';
  for (size_t i = 8u; i < 15u; ++i) packet[i] = 0xFFu;
  packet[15] = 0x1Fu;
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  return packet;
}

static std::string iso_time(clock_sys::time_point tp){
  if (tp.time_since_epoch().count()==0) return std::string("");
  std::time_t t = clock_sys::to_time_t(tp);
#ifdef _WIN32
  std::tm tm_buf{}; localtime_s(&tm_buf, &t);
#else
  std::tm tm_buf{}; localtime_r(&t, &tm_buf);
#endif
  char buf[32]{};
  std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_buf);
  return std::string(buf);
}

static std::string today_yyyymmdd(){
  const auto now_t = clock_sys::to_time_t(clock_sys::now());
#ifdef _WIN32
  std::tm tm_buf{}; localtime_s(&tm_buf, &now_t);
#else
  std::tm tm_buf{}; localtime_r(&now_t, &tm_buf);
#endif
  char buf[16]{};
  std::strftime(buf, sizeof(buf), "%Y%m%d", &tm_buf);
  return std::string(buf);
}

static int64_t epoch_ms_now(){
  return std::chrono::duration_cast<std::chrono::milliseconds>(clock_sys::now().time_since_epoch()).count();
}

static std::string safe_file_token(std::string value){
  for (char& ch : value) {
    const unsigned char uch = static_cast<unsigned char>(ch);
    if (!std::isalnum(uch) && ch != '-' && ch != '_') ch = '_';
  }
  return value.empty() ? std::string("unknown") : value;
}

static std::filesystem::path backend_executable_dir(){
#ifdef _WIN32
  char pathBuf[MAX_PATH]{};
  DWORD len = GetModuleFileNameA(nullptr, pathBuf, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) return std::filesystem::current_path();
  return std::filesystem::path(std::string(pathBuf, len)).parent_path();
#else
  char pathBuf[PATH_MAX]{};
  ssize_t len = ::readlink("/proc/self/exe", pathBuf, sizeof(pathBuf) - 1);
  if (len <= 0) return std::filesystem::current_path();
  pathBuf[len] = '\0';
  return std::filesystem::path(pathBuf).parent_path();
#endif
}

static std::filesystem::path save_data_base_dir(){
  std::filesystem::path exeDir = backend_executable_dir();
  std::filesystem::path buildDir = exeDir;
  if (buildDir.filename() == "bin") buildDir = buildDir.parent_path();
  if (buildDir.filename() == "build-mingw" || buildDir.filename() == "build") {
    return buildDir.parent_path() / "data";
  }
  return exeDir / "data";
}

void SplitBackendServer::start_auto_gain_writer(){
  if (!auto_gain_writer_th_.joinable()) {
    auto_gain_writer_stop_.store(false);
    auto_gain_writer_th_ = std::thread(&SplitBackendServer::auto_gain_writer_loop, this);
  }
}

void SplitBackendServer::stop_auto_gain_writer(){
  auto_gain_writer_stop_.store(true);
  auto_gain_records_cv_.notify_all();
  if (auto_gain_writer_th_.joinable()) auto_gain_writer_th_.join();
}

static std::string auto_gain_csv_escape(std::string value){
  size_t pos = 0;
  while ((pos = value.find('"', pos)) != std::string::npos) {
    value.insert(pos, 1, '"');
    pos += 2;
  }
  if (value.find(',') != std::string::npos || value.find('"') != std::string::npos ||
      value.find('\n') != std::string::npos || value.find('\r') != std::string::npos) {
    return std::string("\"") + value + "\"";
  }
  return value;
}

void SplitBackendServer::begin_auto_gain_session(){
  std::lock_guard<std::mutex> lock(auto_gain_session_mtx_);
  if (!auto_gain_session_csv_path_.empty()) return;
  const std::filesystem::path dir = save_data_base_dir() / "adaptive_gain" / "sessions";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return;
  const int64_t nowMs = epoch_ms_now();
  const std::time_t nowTime = static_cast<std::time_t>(nowMs / 1000);
  std::tm tmBuf{};
#ifdef _WIN32
  localtime_s(&tmBuf, &nowTime);
#else
  localtime_r(&nowTime, &tmBuf);
#endif
  char stamp[32]{};
  std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmBuf);
  const std::string name = std::string("auto_gain_") + stamp + "_" + std::to_string(nowMs % 1000) + ".csv";
  auto_gain_session_csv_path_ = dir / name;
  std::ofstream out(auto_gain_session_csv_path_, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    auto_gain_session_csv_path_.clear();
    return;
  }
  out.write("\xEF\xBB\xBF", 3);
  out << "uuid,impact_time_us,impact_sequence,current_gain,input_signal_dbfs,adjusted,after_gain\n";
}

void SplitBackendServer::finish_auto_gain_session(){
  std::filesystem::path csvPath;
  uint64_t flushTarget = 0;
  {
    std::lock_guard<std::mutex> lock(auto_gain_session_mtx_);
    csvPath = auto_gain_session_csv_path_;
    auto_gain_session_csv_path_.clear();
    // enqueue_auto_gain_record() takes these locks in the same order. Clearing
    // the path and taking a sequence snapshot forms a barrier: every record
    // belonging to this session is at or before flushTarget.
    std::lock_guard<std::mutex> queueLock(auto_gain_records_mtx_);
    flushTarget = auto_gain_records_enqueued_;
  }
  if (csvPath.empty()) return;
  bool flushed = false;
  {
    std::unique_lock<std::mutex> lock(auto_gain_records_mtx_);
    flushed = auto_gain_records_flushed_cv_.wait_for(lock, std::chrono::seconds(5), [this, flushTarget]() {
      return auto_gain_records_completed_ >= flushTarget;
    });
  }
  try {
    simple_json::Value ev = simple_json::object();
    ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
    ev["data"]["text"] = std::string("[ADJ] 本次调节记录已结束：") + csvPath.string()
      + (flushed ? std::string() : std::string("（磁盘写入仍在后台收尾）"));
    push_event(ev);
  } catch (...) { }
}

void SplitBackendServer::enqueue_auto_gain_record(const std::string& uuid,
                                                  uint64_t impact_time_us,
                                                  uint64_t impact_sequence,
                                                  uint8_t current_gain,
                                                  double input_dbfs,
                                                  bool adjusted,
                                                  uint8_t after_gain){
  {
    std::lock_guard<std::mutex> sessionLock(auto_gain_session_mtx_);
    std::lock_guard<std::mutex> lock(auto_gain_records_mtx_);
    AutoGainRecord record;
    record.uuid = uuid;
    record.impact_time_us = impact_time_us;
    record.impact_sequence = impact_sequence;
    record.current_gain = current_gain;
    record.input_dbfs = input_dbfs;
    record.adjusted = adjusted;
    record.after_gain = after_gain;
    record.queue_sequence = ++auto_gain_records_enqueued_;
    record.session_csv_path = auto_gain_session_csv_path_;
    if (auto_gain_records_.size() >= auto_gain_records_limit_) {
      // 记录线程异常变慢时丢弃最旧记录，绝不阻塞波形解析线程。
      auto_gain_records_.pop_front();
    }
    auto_gain_records_.emplace_back(std::move(record));
  }
  auto_gain_records_cv_.notify_one();
}

void SplitBackendServer::auto_gain_writer_loop(){
  const std::filesystem::path dir = save_data_base_dir() / "adaptive_gain";
  const std::filesystem::path path = dir / "adaptive_gain_records.csv";
  const auto appendRecords = [](const std::filesystem::path& target,
                                const std::vector<const AutoGainRecord*>& records,
                                bool createHeader) {
    if (target.empty() || records.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) return;
    bool needHeader = false;
    if (createHeader) {
      needHeader = !std::filesystem::exists(target) || std::filesystem::file_size(target, ec) == 0;
      if (ec) needHeader = false;
    }
    std::ofstream out(target, std::ios::binary | std::ios::app);
    if (!out.is_open()) return;
    if (needHeader) {
      out.write("\xEF\xBB\xBF", 3);
      out << "uuid,impact_time_us,impact_sequence,current_gain,input_signal_dbfs,adjusted,after_gain\n";
    }
    out << std::fixed << std::setprecision(3);
    for (const AutoGainRecord* record : records) {
      if (!record) continue;
      out << auto_gain_csv_escape(record->uuid) << ','
          << record->impact_time_us << ','
          << record->impact_sequence << ','
          << static_cast<int>(record->current_gain) << ','
          << record->input_dbfs << ','
          << (record->adjusted ? 1 : 0) << ','
          << static_cast<int>(record->after_gain) << '\n';
    }
    out.flush();
  };
  while (true) {
    std::vector<AutoGainRecord> batch;
    {
      std::unique_lock<std::mutex> lock(auto_gain_records_mtx_);
      auto_gain_records_cv_.wait(lock, [this](){
        return auto_gain_writer_stop_.load() || !auto_gain_records_.empty();
      });
      while (!auto_gain_records_.empty() && batch.size() < 256u) {
        batch.emplace_back(std::move(auto_gain_records_.front()));
        auto_gain_records_.pop_front();
      }
      if (batch.empty() && auto_gain_writer_stop_.load()) break;
    }
    try {
      std::vector<const AutoGainRecord*> allRecords;
      std::map<std::filesystem::path, std::vector<const AutoGainRecord*>> sessionRecords;
      allRecords.reserve(batch.size());
      for (const auto& record : batch) {
        allRecords.push_back(&record);
        if (!record.session_csv_path.empty()) sessionRecords[record.session_csv_path].push_back(&record);
      }
      appendRecords(path, allRecords, true);
      for (const auto& session : sessionRecords) appendRecords(session.first, session.second, false);
    } catch (...) {
      // CSV 记录失败不能影响波形接收和自动增益。
    }
    {
      std::lock_guard<std::mutex> lock(auto_gain_records_mtx_);
      if (!batch.empty()) {
        auto_gain_records_completed_ = std::max(auto_gain_records_completed_, batch.back().queue_sequence);
      }
    }
    auto_gain_records_flushed_cv_.notify_all();
  }
  auto_gain_records_flushed_cv_.notify_all();
}

bool SplitBackendServer::enqueue_auto_gain_command(AutoGainCommand&& command){
  if (command.ip.empty() || command.packet.empty() || stopping_.load() ||
      auto_gain_command_stop_.load()) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(auto_gain_commands_mtx_);
    // Never let a slow or disconnected device accumulate automatic commands.
    // The parser must remain a producer that can fail fast here.
    if (auto_gain_commands_.size() >= auto_gain_commands_limit_) return false;
    if (!auto_gain_command_ips_.insert(command.ip).second) return false;
    auto_gain_commands_.emplace_back(std::move(command));
  }
  auto_gain_commands_cv_.notify_one();
  return true;
}

void SplitBackendServer::start_auto_gain_command_worker(){
  if (auto_gain_command_th_.joinable()) return;
  auto_gain_command_stop_.store(false);
  auto_gain_command_th_ = std::thread(&SplitBackendServer::auto_gain_command_loop, this);
}

void SplitBackendServer::stop_auto_gain_command_worker(){
  auto_gain_command_stop_.store(true);
  auto_gain_commands_cv_.notify_all();
  if (auto_gain_command_th_.joinable()) auto_gain_command_th_.join();
  std::lock_guard<std::mutex> lock(auto_gain_commands_mtx_);
  auto_gain_commands_.clear();
  auto_gain_command_ips_.clear();
}

void SplitBackendServer::auto_gain_command_loop(){
  while (true) {
    AutoGainCommand command;
    {
      std::unique_lock<std::mutex> lock(auto_gain_commands_mtx_);
      auto_gain_commands_cv_.wait(lock, [this]() {
        return auto_gain_command_stop_.load() || !auto_gain_commands_.empty();
      });
      if (auto_gain_command_stop_.load()) {
        auto_gain_commands_.clear();
        auto_gain_command_ips_.clear();
        return;
      }
      command = std::move(auto_gain_commands_.front());
      auto_gain_commands_.pop_front();
    }

    bool enabled = false;
    AdjustParams ap;
    {
      std::lock_guard<std::mutex> lock(adjust_mtx_);
      const auto it = adjust_on_.find(command.ip);
      enabled = it != adjust_on_.end() && it->second;
      const auto cfg = adjust_cfg_.find(command.ip);
      if (cfg != adjust_cfg_.end()) ap = cfg->second;
    }

    // A command can remain queued while the user turns adjustment off.  Do
    // not send stale work after that transition.
    const bool sent = enabled && tx_send_to_device("sensors", command.ip, command.packet);
    if (command.type == AutoGainCommand::Type::Set) {
      {
        std::lock_guard<std::mutex> lock(adjust_mtx_);
        if (sent) {
          auto_last_commanded_model3_[command.ip] = command.target_gain;
          pending_model3_target_.erase(command.ip);
          if (command.missing_peer) adjust_missing_streak_[command.ip] = 0;
          adjust_cooldown_until_[command.ip] =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(ap.cooldown_ms);
        } else {
          pending_model3_target_.erase(command.ip);
        }
      }
      enqueue_auto_gain_record(command.uuid, command.impact_time_us,
                               command.impact_sequence, command.current_gain,
                               command.input_dbfs, sent,
                               sent ? command.target_gain : command.current_gain);
      const std::string& status = sent ? command.success_status : command.failure_status;
      if (!status.empty()) {
        try {
          simple_json::Value ev = simple_json::object();
          ev["kind"] = "event";
          ev["event"] = "status_line";
          ev["data"] = simple_json::object();
          ev["data"]["text"] = status;
          push_event(ev);
        } catch (...) {
        }
      }
    }

    {
      std::lock_guard<std::mutex> lock(auto_gain_commands_mtx_);
      auto_gain_command_ips_.erase(command.ip);
    }
  }
}

void SplitBackendServer::boost_missing_device_gain(const std::string& ip,
                                                   uint64_t impact_time_us,
                                                   uint64_t impact_sequence){
#if SB_USE_LEGACY_AUTO_GAIN
  // LEGACY_AUTO_GAIN_BEGIN: retained verbatim for immediate rollback.
  AdjustParams ap;
  uint8_t currentGain = 128;
  uint8_t targetGain = 128;
  std::string uuid;
  {
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    auto enabled = adjust_on_.find(ip);
    if (enabled == adjust_on_.end() || !enabled->second) return;
    auto cfg = adjust_cfg_.find(ip);
    if (cfg != adjust_cfg_.end()) ap = cfg->second;
    // 优先使用本轮自动调节最近一次已经成功下发的值。设备的 GAIN
    // 回包可能晚于下一次波形到达，不能因此把 current_gain 重置成 128。
    auto commanded = auto_last_commanded_model3_.find(ip);
    if (commanded != auto_last_commanded_model3_.end()) {
      currentGain = commanded->second;
    } else {
      auto current = last_set_model3_.find(ip);
      currentGain = current != last_set_model3_.end() ? current->second : ap.model3_default;
    }
    static std::mt19937 rng(std::random_device{}());
    static std::mutex rngMtx;
    std::lock_guard<std::mutex> rngLock(rngMtx);
    const int compensationStep = std::uniform_int_distribution<int>(10, 15)(rng);
    const int lower = std::max<int>(ap.model3_min, static_cast<int>(currentGain) - compensationStep);
    targetGain = static_cast<uint8_t>(lower);
    // 设备不会回传 GAIN 确认包，不能用“等待回包”阻塞下一次黄点调节。
  }
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto it = sensors_meta_.find(ip);
    uuid = it != sensors_meta_.end() ? it->second.uuidSuffix(6) : std::string();
  }
  if (uuid.empty()) uuid = ip;

  if (targetGain == currentGain) {
    enqueue_auto_gain_record(uuid, impact_time_us, impact_sequence, currentGain, -120.0, false, currentGain);
    return;
  }

  std::vector<uint8_t> packet(19, 0);
  packet[0]='A'; packet[1]='T'; packet[2]='+'; packet[3]=0;
  packet[4]='G'; packet[5]='A'; packet[6]='I'; packet[7]='N';
  const uint64_t para = (static_cast<uint64_t>(targetGain) << 32) | 3u;
  for (int index = 0; index < 8; ++index) {
    packet[8 + index] = static_cast<uint8_t>((para >> (8 * index)) & 0xFFu);
  }
  packet[16]='E'; packet[17]='A'; packet[18]='T';

  AutoGainCommand command;
  command.type = AutoGainCommand::Type::Set;
  command.ip = ip;
  command.packet = std::move(packet);
  command.current_gain = currentGain;
  command.target_gain = targetGain;
  command.impact_time_us = impact_time_us;
  command.impact_sequence = impact_sequence;
  command.uuid = uuid;
  command.missing_peer = true;
  command.success_status = std::string("[ADJ] ") + device_label(ip)
    + " 未检测到同组震动，补偿降低GAIN参数10-15步以放大波形";
  command.failure_status = std::string("[ADJ] ") + device_label(ip)
    + " 未检测到同组震动，补偿增益下发失败";
  if (!enqueue_auto_gain_command(std::move(command))) {
    enqueue_auto_gain_record(uuid, impact_time_us, impact_sequence,
                             currentGain, -120.0, false, currentGain);
  }
  // LEGACY_AUTO_GAIN_END
#else
  AdjustParams ap;
  uint8_t currentGain = 128;
  uint8_t targetGain = 128;
  uint32_t missingStreak = 0;
  bool adjustmentEligible = true;
  std::string uuid;
  {
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    const auto enabled = adjust_on_.find(ip);
    if (enabled == adjust_on_.end() || !enabled->second) return;
    const auto cfg = adjust_cfg_.find(ip);
    if (cfg != adjust_cfg_.end()) ap = cfg->second;

    const auto commanded = auto_last_commanded_model3_.find(ip);
    if (commanded != auto_last_commanded_model3_.end()) {
      currentGain = commanded->second;
    } else {
      const auto current = last_set_model3_.find(ip);
      currentGain = current != last_set_model3_.end() ? current->second : ap.model3_default;
    }

    missingStreak = ++adjust_missing_streak_[ip];
    if (missingStreak < std::max<uint32_t>(1u, ap.missing_confirm_events)) adjustmentEligible = false;
    // Device firmware does not guarantee a reply for every GAIN write. The
    // software-side last commanded value is authoritative after send success;
    // a stale pending marker must not permanently disable weak-node recovery.
    const auto due = adjust_cooldown_until_.find(ip);
    if (due != adjust_cooldown_until_.end() && std::chrono::steady_clock::now() < due->second) {
      adjustmentEligible = false;
    }

    const double boostFactor = std::pow(10.0, ap.missing_boost_db / 20.0);
    const int candidate = static_cast<int>(std::lround(static_cast<double>(currentGain) / boostFactor));
    targetGain = static_cast<uint8_t>(std::clamp(candidate,
                                                 static_cast<int>(ap.model3_min),
                                                 static_cast<int>(ap.model3_max)));
  }
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    const auto it = sensors_meta_.find(ip);
    uuid = it != sensors_meta_.end() ? it->second.uuidSuffix(6) : std::string();
  }
  if (uuid.empty()) uuid = ip;

  if (!adjustmentEligible || targetGain == currentGain) {
    enqueue_auto_gain_record(uuid, impact_time_us, impact_sequence, currentGain, -120.0, false, currentGain);
    return;
  }

  std::vector<uint8_t> packet(19, 0);
  packet[0]='A'; packet[1]='T'; packet[2]='+'; packet[3]=0;
  packet[4]='G'; packet[5]='A'; packet[6]='I'; packet[7]='N';
  const uint64_t para = (static_cast<uint64_t>(targetGain) << 32) | 3u;
  for (int index = 0; index < 8; ++index) {
    packet[8 + index] = static_cast<uint8_t>((para >> (8 * index)) & 0xFFu);
  }
  packet[16]='E'; packet[17]='A'; packet[18]='T';

  AutoGainCommand command;
  command.type = AutoGainCommand::Type::Set;
  command.ip = ip;
  command.packet = std::move(packet);
  command.current_gain = currentGain;
  command.target_gain = targetGain;
  command.impact_time_us = impact_time_us;
  command.impact_sequence = impact_sequence;
  command.input_dbfs = -120.0;
  command.uuid = uuid;
  command.missing_peer = true;
  {
    std::ostringstream text;
    text << "[ADJ] " << device_label(ip)
         << " peer-confirmed miss x" << missingStreak
         << ", sensitivity +" << std::fixed << std::setprecision(1) << ap.missing_boost_db << " dB"
         << ", model3 " << static_cast<int>(currentGain) << " -> " << static_cast<int>(targetGain);
    command.success_status = text.str();
    command.failure_status = text.str() + " (send failed)";
  }
  if (!enqueue_auto_gain_command(std::move(command))) {
    enqueue_auto_gain_record(uuid, impact_time_us, impact_sequence,
                             currentGain, -120.0, false, currentGain);
  }
#endif
}

static std::filesystem::path uwb_calibration_cache_path(){
  return save_data_base_dir() / "uwb_calibration.json";
}

namespace {

struct BackendUwbRangeSample {
  double distance_meters{0.0};
  int64_t timestamp_ms{0};
};

struct BackendUwbBiasResult {
  bool ok{false};
  double measured_dist{0.0};
  double bias{0.0};
  int sample_count{0};
  std::string error;
};

using BackendUwbBiasTable = std::map<uint32_t, std::map<double, double>>;

bool backend_uwb_sample_fresh(int64_t now_ms, int64_t sample_timestamp_ms, int64_t window_ms){
  if (window_ms < 0) return true;
  return (now_ms - sample_timestamp_ms) <= window_ms;
}

BackendUwbBiasResult backend_compute_uwb_bias(const std::vector<BackendUwbRangeSample>& samples,
                                              double known_dist,
                                              int64_t now_ms,
                                              double outlier_sigma = 3.0,
                                              int min_samples = 1,
                                              int64_t freshness_window_ms = -1){
  BackendUwbBiasResult result;

  std::vector<double> windowed;
  windowed.reserve(samples.size());
  for (const auto& sample : samples) {
    if (!backend_uwb_sample_fresh(now_ms, sample.timestamp_ms, freshness_window_ms)) continue;
    if (sample.distance_meters > 0.0) windowed.push_back(sample.distance_meters);
  }

  if (static_cast<int>(windowed.size()) < min_samples) {
    result.error = "not enough valid samples: " + std::to_string(windowed.size());
    return result;
  }

  double mean = 0.0;
  for (double distance : windowed) mean += distance;
  mean /= static_cast<double>(windowed.size());

  double variance = 0.0;
  for (double distance : windowed) {
    const double diff = distance - mean;
    variance += diff * diff;
  }
  variance /= static_cast<double>(windowed.size());
  const double stddev = std::sqrt(variance);

  std::vector<double> filtered;
  filtered.reserve(windowed.size());
  if (stddev < 1e-12) {
    filtered = windowed;
  } else {
    const double threshold = outlier_sigma * stddev;
    for (double distance : windowed) {
      if (std::abs(distance - mean) <= threshold) filtered.push_back(distance);
    }
  }

  if (filtered.empty()) {
    result.error = "all samples were removed as outliers";
    return result;
  }

  std::sort(filtered.begin(), filtered.end());
  const size_t n = filtered.size();
  const double measured = (n % 2 == 0)
    ? (filtered[n / 2 - 1] + filtered[n / 2]) * 0.5
    : filtered[n / 2];

  if (!(measured > 0.0)) {
    result.error = "measured distance is not positive";
    return result;
  }

  result.ok = true;
  result.measured_dist = measured;
  result.bias = known_dist - measured;
  result.sample_count = static_cast<int>(n);
  return result;
}

double backend_resolve_uwb_bias(const BackendUwbBiasTable& table,
                                double measured_distance_meters,
                                uint32_t channel){
  static const std::map<double, double> kEmpty;
  const std::map<double, double>* bias_map = &kEmpty;

  const auto channel_it = table.find(channel);
  if (channel_it != table.end() && !channel_it->second.empty()) {
    bias_map = &channel_it->second;
  } else {
    const auto fallback = table.find(0);
    if (fallback != table.end() && !fallback->second.empty()) bias_map = &fallback->second;
  }
  if (bias_map->empty()) return 0.0;

  auto upper_or_equal = bias_map->lower_bound(measured_distance_meters);
  if (upper_or_equal == bias_map->begin()) return upper_or_equal->second;
  if (upper_or_equal == bias_map->end()) return std::prev(upper_or_equal)->second;

  const auto lower = std::prev(upper_or_equal);
  const double span = upper_or_equal->first - lower->first;
  if (span <= 0.0) return lower->second;
  const double t = (measured_distance_meters - lower->first) / span;
  return lower->second + t * (upper_or_equal->second - lower->second);
}

} // namespace

static std::string normalize_uuid_hex(std::string value){
  std::string out;
  out.reserve(value.size());
  for (unsigned char ch : value) {
    if (std::isxdigit(ch)) out.push_back(static_cast<char>(std::toupper(ch)));
  }
  return out;
}

static std::string lowercase_ascii(std::string value){
  for (char& ch : value) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return value;
}

static bool parse_ipv4_addr(const std::string& ip, uint32_t* host_order_out) {
  if (!host_order_out || ip.empty()) return false;
  in_addr addr{};
  if (inet_pton(AF_INET, ip.c_str(), &addr) != 1) return false;
  *host_order_out = ntohl(addr.s_addr);
  return true;
}

static std::string ipv4_to_string(uint32_t host_order_addr) {
  in_addr addr{};
  addr.s_addr = htonl(host_order_addr);
  char buf[INET_ADDRSTRLEN]{};
  if (!inet_ntop(AF_INET, &addr, buf, sizeof(buf))) return std::string();
  return std::string(buf);
}

static bool is_useful_udp_broadcast_target(const std::string& ip) {
  uint32_t value = 0;
  if (!parse_ipv4_addr(ip, &value)) return false;
  return value != 0u && value != 0x7F000001u;
}

static std::string subnet_broadcast_from_ip_prefix(const std::string& ip, unsigned int prefix_len) {
  uint32_t host = 0;
  if (!parse_ipv4_addr(ip, &host)) return std::string();
  if (host == 0u || (host >> 24) == 127u) return std::string();
  if (prefix_len > 32u) return std::string();
  const uint32_t mask = prefix_len == 0u ? 0u : (0xFFFFFFFFu << (32u - prefix_len));
  return ipv4_to_string((host & mask) | (~mask));
}

#ifdef _WIN32
static std::vector<std::pair<std::string, std::string>> collect_adapter_broadcast_routes() {
  std::vector<std::pair<std::string, std::string>> routes;
  ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
  ULONG size = 15 * 1024;
  std::vector<unsigned char> buffer(size);
  auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
  ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
  if (rc == ERROR_BUFFER_OVERFLOW) {
    buffer.resize(size);
    adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    rc = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
  }
  if (rc != NO_ERROR) return routes;
  for (auto* adapter = adapters; adapter; adapter = adapter->Next) {
    if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* ua = adapter->FirstUnicastAddress; ua; ua = ua->Next) {
      if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
      const auto* sa = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
      char ipBuf[INET_ADDRSTRLEN]{};
      if (!inet_ntop(AF_INET, const_cast<in_addr*>(&sa->sin_addr), ipBuf, sizeof(ipBuf))) continue;
      const std::string broadcast = subnet_broadcast_from_ip_prefix(ipBuf, ua->OnLinkPrefixLength);
      if (!broadcast.empty()) routes.emplace_back(ipBuf, broadcast);
    }
  }
  return routes;
}

static std::vector<std::string> collect_adapter_broadcast_targets() {
  std::vector<std::string> targets;
  for (const auto& route : collect_adapter_broadcast_routes()) targets.push_back(route.second);
  return targets;
}
#endif

static std::string sensor_collection_action_label(const std::string& action){
  if (action == "start_sampling") return "start_sampling";
  if (action == "stop_sampling") return "stop_sampling";
  if (action == "start_realtime_upload") return "start_realtime_upload";
  if (action == "stop_realtime_upload") return "stop_realtime_upload";
  if (action == "request_status") return "request_status";
  return action;
}

static bool build_sensor_collection_packet(const std::string& action, std::vector<uint8_t>* packet, std::string* commandOut){
  if (!packet) return false;
  uint64_t param = 0;
  std::string command;
  if (action == "start_sampling") { command = "AT+DATA 1"; param = 1; }
  else if (action == "stop_sampling") { command = "AT+DATA 0"; param = 0; }
  else if (action == "start_realtime_upload") { command = "AT+DATA 3"; param = 3; }
  else if (action == "stop_realtime_upload") { command = "AT+DATA 2"; param = 2; }
  else if (action == "request_status") {
    // format=3 selects the new STS3 response; request_id is echoed by the
    // device so the stream parser can reject stale/late status replies.
    command = "AT+STA 3";
    const uint32_t requestId = next_status_request_id();
    param = (static_cast<uint64_t>(3u) << 32) | requestId;
  }
  else return false;

  std::vector<uint8_t> bytes(19, 0);
  bytes[0] = 'A'; bytes[1] = 'T'; bytes[2] = '+'; bytes[3] = 0x00;
  if (command.find("AT+DATA") == 0) {
    bytes[4] = 'D'; bytes[5] = 'A'; bytes[6] = 'T'; bytes[7] = 'A';
  } else if (command.find("AT+STA") == 0) {
    // The command slot is STA\0.  The former STA0 spelling was an accidental
    // legacy host encoding and is not accepted by the new device parser.
    bytes[4] = 'S'; bytes[5] = 'T'; bytes[6] = 'A'; bytes[7] = 0x00;
  } else {
    return false;
  }
  for (int index = 0; index < 8; ++index) {
    bytes[8 + index] = static_cast<uint8_t>((param >> (8 * index)) & 0xFFu);
  }
  bytes[16] = 'E'; bytes[17] = 'A'; bytes[18] = 'T';
  *packet = std::move(bytes);
  if (commandOut) *commandOut = command;
  return true;
}

static std::string trim_ascii_space(std::string value) {
  auto is_space = [](unsigned char ch) { return std::isspace(ch) != 0; };
  while (!value.empty() && is_space(static_cast<unsigned char>(value.front()))) value.erase(value.begin());
  while (!value.empty() && is_space(static_cast<unsigned char>(value.back()))) value.pop_back();
  return value;
}

static std::string uuid_display_text_from_full_hex(const std::string& fullHex) {
  return uuidproto::decode_display_text(normalize_uuid_hex(fullHex));
}

static std::string uuid_display_serial4(std::string displayText) {
  displayText = trim_ascii_space(std::move(displayText));
  if (displayText.size() < 4) return std::string();
  const size_t start = displayText.size() - 4;
  for (size_t i = start; i < displayText.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(displayText[i]))) return std::string();
  }
  if (start > 0 && displayText[start - 1] != '-') return std::string();
  return displayText.substr(start);
}

static std::string uuid_display_suffix6(std::string displayText) {
  displayText = trim_ascii_space(std::move(displayText));
  if (displayText.size() < 6) return std::string();
  const size_t start = displayText.size() - 6;
  for (size_t i = start; i < displayText.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(displayText[i]))) return std::string();
  }
  if (start > 0 && displayText[start - 1] != '-') return std::string();
  return displayText.substr(start);
}

static bool is_exact_legacy_uuid_token(const std::string& value, std::string* normalizedOut = nullptr) {
  const std::string trimmed = trim_ascii_space(value);
  if (trimmed.size() != 6) return false;
  for (char ch : trimmed) {
    if (!std::isxdigit(static_cast<unsigned char>(ch))) return false;
  }
  if (normalizedOut) *normalizedOut = normalize_uuid_hex(trimmed);
  return true;
}

static bool looks_like_ipv4_token(const std::string& value) {
  const std::string trimmed = trim_ascii_space(value);
  if (trimmed.empty()) return false;
  int dotCount = 0;
  for (char ch : trimmed) {
    if (ch == '.') {
      ++dotCount;
      continue;
    }
    if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
  }
  return dotCount == 3;
}

static std::string target_kind_from_token(const std::string& value) {
  const std::string trimmed = trim_ascii_space(value);
  if (trimmed.empty()) return "unknown";
  if (looks_like_ipv4_token(trimmed)) return "ip";
  std::string legacyNormalized;
  if (is_exact_legacy_uuid_token(trimmed, &legacyNormalized)) return "uuid6";
  if (uuid_display_serial4(trimmed).size() == 4 && trimmed.size() == 4) return "uuid_serial4";
  if (trimmed.find('-') != std::string::npos) return "uuid_display";
  const std::string normalized = normalize_uuid_hex(trimmed);
  if (normalized.size() > 6) return "uuid_full";
  return "unknown";
}

static std::string normalize_at_template_name(std::string templateName) {
  templateName = trim_ascii_space(std::move(templateName));
  if (templateName.empty()) return std::string();
  for (char& ch : templateName) {
    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  }
  if (templateName.rfind("AT+", 0) == 0) {
    templateName.erase(0, 3);
  }
  if (templateName.empty() || templateName.size() > 4) return std::string();
  for (char ch : templateName) {
    if (!std::isalpha(static_cast<unsigned char>(ch))) return std::string();
  }
  return std::string("AT+") + templateName;
}

static bool parse_u64_token(std::string token, uint64_t* valueOut, std::string* normalizedTokenOut = nullptr) {
  if (!valueOut) return false;
  token = trim_ascii_space(std::move(token));
  if (token.empty()) return false;

  try {
    size_t consumed = 0;
    int base = 10;
    bool isHex = false;
    if (token.size() > 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X')) {
      base = 16;
      isHex = true;
    }
    const uint64_t value = std::stoull(token, &consumed, base);
    if (consumed != token.size()) return false;
    *valueOut = value;
    if (normalizedTokenOut) {
      if (isHex) {
        std::ostringstream oss;
        oss << "0x" << std::uppercase << std::hex << value;
        *normalizedTokenOut = oss.str();
      } else {
        *normalizedTokenOut = std::to_string(value);
      }
    }
    return true;
  } catch (...) {
    return false;
  }
}

static bool try_read_json_int(const simple_json::Value& value, int* out) {
  if (!out) return false;
  try {
    if (value.is_number()) {
      *out = static_cast<int>(value.as_number());
      return true;
    }
    if (value.is_string()) {
      *out = std::stoi(trim_ascii_space(value.as_string()));
      return true;
    }
  } catch (...) {}
  return false;
}

static bool try_read_json_u64(const simple_json::Value& value, uint64_t* out, std::string* normalizedTokenOut = nullptr) {
  if (!out) return false;
  try {
    if (value.is_number()) {
      const double number = value.as_number();
      if (number < 0) return false;
      const uint64_t parsed = static_cast<uint64_t>(number);
      if (static_cast<double>(parsed) != number) return false;
      *out = parsed;
      if (normalizedTokenOut) *normalizedTokenOut = std::to_string(parsed);
      return true;
    }
    if (value.is_string()) {
      return parse_u64_token(value.as_string(), out, normalizedTokenOut);
    }
  } catch (...) {}
  return false;
}

static bool build_at_command_packet_parts(std::string templateName,
                                          uint64_t paramValue,
                                          std::vector<uint8_t>* packet,
                                          std::string* normalizedCommandOut,
                                          std::string* normalizedTemplateOut = nullptr,
                                          std::string* normalizedParamOut = nullptr) {
  if (!packet) return false;
  const std::string normalizedTemplate = normalize_at_template_name(std::move(templateName));
  if (normalizedTemplate.empty()) return false;

  std::vector<uint8_t> bytes(19, 0);
  bytes[0] = 'A'; bytes[1] = 'T'; bytes[2] = '+'; bytes[3] = 0x00;
  const std::string commandName = normalizedTemplate.substr(3);
  for (size_t index = 0; index < commandName.size(); ++index) {
    bytes[4 + static_cast<int>(index)] = static_cast<uint8_t>(commandName[index]);
  }
  // AT+FILE 0x1FFF is a legacy SD-upload sentinel, not a normal numeric
  // parameter. Preserve its wire representation when the UI sends the
  // structured high-level command; otherwise the backend would transmit
  // FF 1F 00 ... and never pre-arm/publish an SD upload session.
  if (normalizedTemplate == "AT+FILE" && paramValue == 0x1FFFu) {
    for (int index = 0; index < 7; ++index) bytes[8 + index] = 0xFFu;
    bytes[15] = 0x1Fu;
  } else {
    for (int index = 0; index < 8; ++index) {
      bytes[8 + index] = static_cast<uint8_t>((paramValue >> (8 * index)) & 0xFFu);
    }
  }
  bytes[16] = 'E'; bytes[17] = 'A'; bytes[18] = 'T';

  *packet = std::move(bytes);
  if (normalizedTemplateOut) *normalizedTemplateOut = normalizedTemplate;
  if (normalizedParamOut) *normalizedParamOut = std::to_string(paramValue);
  if (normalizedCommandOut) {
    *normalizedCommandOut = normalizedTemplate + " " + std::to_string(paramValue);
  }
  return true;
}

static bool build_sensor_config_packet(const simple_json::Value& params,
                                       std::vector<uint8_t>* frameOut,
                                       simple_json::Value* normalizedOut = nullptr) {
  if (!frameOut) return false;

  auto require_string = [&](const char* key, std::string* out) -> bool {
    if (!params.contains(key)) return false;
    try {
      *out = params[key].as_string();
      return true;
    } catch (...) {
      return false;
    }
  };

  std::string timeText;
  std::string ssid;
  std::string password;
  std::string hostIp;
  if (!require_string("time", &timeText) ||
      !require_string("ssid", &ssid) ||
      !require_string("password", &password) ||
      !require_string("hostip", &hostIp)) {
    return false;
  }

  uint64_t hostPort = 0;
  uint64_t triMode = 0;
  uint64_t triNum = 0;
  uint64_t recordNum = 0;
  uint64_t sampleRateCode = 0;
  if (!params.contains("hostport") || !try_read_json_u64(params["hostport"], &hostPort)) return false;
  if (!params.contains("trimode") || !try_read_json_u64(params["trimode"], &triMode)) return false;
  if (!params.contains("trinum") || !try_read_json_u64(params["trinum"], &triNum)) return false;
  if (!params.contains("recordnum") || !try_read_json_u64(params["recordnum"], &recordNum)) return false;
  if (!params.contains("samplerateCode") || !try_read_json_u64(params["samplerateCode"], &sampleRateCode)) return false;

  if (hostPort > 0xFFFFFFFFull || triMode > 0xFFFFFFFFull || recordNum > 0xFFFFFFFFull || sampleRateCode > 0xFFFFFFFFull) {
    return false;
  }

  auto write_fixed = [](std::vector<uint8_t>& buf, size_t off, size_t len, const std::string& ascii) {
    for (size_t index = 0; index < len; ++index) {
      buf[off + index] = index < ascii.size() ? static_cast<uint8_t>(ascii[index]) : 0;
    }
  };
  auto write_be32 = [](std::vector<uint8_t>& buf, size_t off, uint32_t value) {
    buf[off + 0] = static_cast<uint8_t>((value >> 24) & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    buf[off + 2] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    buf[off + 3] = static_cast<uint8_t>(value & 0xFFu);
  };
  auto write_be64 = [](std::vector<uint8_t>& buf, size_t off, uint64_t value) {
    for (int index = 7; index >= 0; --index) {
      buf[off + (7 - index)] = static_cast<uint8_t>((value >> (index * 8)) & 0xFFu);
    }
  };

  std::vector<uint8_t> payload(105, 0);
  size_t offset = 0;
  write_fixed(payload, offset, 9, timeText); offset += 9;
  write_fixed(payload, offset, 17, ssid); offset += 17;
  write_fixed(payload, offset, 9, password); offset += 9;
  write_fixed(payload, offset, 46, hostIp); offset += 46;
  write_be32(payload, offset, static_cast<uint32_t>(hostPort)); offset += 4;
  write_be32(payload, offset, static_cast<uint32_t>(triMode)); offset += 4;
  write_be64(payload, offset, triNum); offset += 8;
  write_be32(payload, offset, static_cast<uint32_t>(recordNum)); offset += 4;
  write_be32(payload, offset, static_cast<uint32_t>(sampleRateCode)); offset += 4;

  std::vector<uint8_t> frame;
  frame.reserve(112);
  frame.push_back('C'); frame.push_back('F'); frame.push_back('G'); frame.push_back(0x00);
  frame.insert(frame.end(), payload.begin(), payload.end());
  frame.push_back('E'); frame.push_back('O'); frame.push_back('C');
  *frameOut = std::move(frame);

  if (normalizedOut) {
    *normalizedOut = simple_json::object();
    (*normalizedOut)["time"] = timeText;
    (*normalizedOut)["ssid"] = ssid;
    (*normalizedOut)["password"] = password;
    (*normalizedOut)["hostip"] = hostIp;
    (*normalizedOut)["hostport"] = static_cast<double>(hostPort);
    (*normalizedOut)["trimode"] = static_cast<double>(triMode);
    (*normalizedOut)["trinum"] = static_cast<double>(triNum);
    (*normalizedOut)["recordnum"] = static_cast<double>(recordNum);
    (*normalizedOut)["samplerateCode"] = static_cast<double>(sampleRateCode);
  }
  return true;
}

static bool build_set_uuid_packet(const std::string& uuidToken,
                                  std::vector<uint8_t>* packetOut,
                                  std::string* normalizedUuidOut = nullptr,
                                  std::string* compatibilitySuffixOut = nullptr,
                                  std::string* inputModeOut = nullptr) {
  if (!packetOut) return false;
  const std::string trimmed = trim_ascii_space(uuidToken);
  if (trimmed.empty()) return false;

  std::vector<uint8_t> uuidField(32, 0);
  std::string normalizedUuid;
  std::string compatibilitySuffix;
  std::string inputMode;

  if (is_exact_legacy_uuid_token(trimmed, &normalizedUuid)) {
    uint32_t uuidValue = 0;
    try {
      uuidValue = static_cast<uint32_t>(std::stoul(normalizedUuid, nullptr, 16));
    } catch (...) {
      return false;
    }
    uuidField[29] = static_cast<uint8_t>((uuidValue >> 16) & 0xFFu);
    uuidField[30] = static_cast<uint8_t>((uuidValue >> 8) & 0xFFu);
    uuidField[31] = static_cast<uint8_t>(uuidValue & 0xFFu);
    compatibilitySuffix = normalizedUuid;
    inputMode = "legacy_hex6";
  } else {
    if (trimmed.size() > uuidField.size()) return false;
    std::vector<uint8_t> encodedText;
    encodedText.reserve(trimmed.size());
    for (char ch : trimmed) {
      const unsigned char u = static_cast<unsigned char>(ch);
      if (u < 0x20 || u > 0x7E) return false;
      if (std::isdigit(u)) encodedText.push_back(static_cast<uint8_t>(u - '0'));
      else encodedText.push_back(static_cast<uint8_t>(u));
    }
    normalizedUuid = trimmed;
    std::copy(encodedText.begin(), encodedText.end(), uuidField.end() - static_cast<std::ptrdiff_t>(encodedText.size()));
    compatibilitySuffix = uuid_display_suffix6(trimmed);
    if (compatibilitySuffix.size() == 6) {
      try {
        // The device protocol stores the six-digit suffix as three packed
        // bytes.  For example, 000300 is 00 03 00 (not six one-byte digits).
        const uint32_t uuidValue = static_cast<uint32_t>(std::stoul(compatibilitySuffix, nullptr, 16));
        uuidField[29] = static_cast<uint8_t>((uuidValue >> 16) & 0xFFu);
        uuidField[30] = static_cast<uint8_t>((uuidValue >> 8) & 0xFFu);
        uuidField[31] = static_cast<uint8_t>(uuidValue & 0xFFu);
      } catch (...) {
        return false;
      }
    }
    inputMode = "display_text32";
  }

  std::vector<uint8_t> packet;
  packet.reserve(39);
  packet.push_back(0x55);
  packet.push_back(0x55);
  packet.push_back(0x49);
  packet.push_back(0x44);
  packet.insert(packet.end(), uuidField.begin(), uuidField.end());
  packet.push_back(0x45);
  packet.push_back(0x4F);
  packet.push_back(0x55);
  *packetOut = std::move(packet);
  if (normalizedUuidOut) *normalizedUuidOut = normalizedUuid;
  if (compatibilitySuffixOut) *compatibilitySuffixOut = compatibilitySuffix;
  if (inputModeOut) *inputModeOut = inputMode;
  return true;
}

static bool parse_sensor_trigger_mode(std::string modeToken,
                                      uint32_t* modeOut,
                                      uint32_t* normalizedValueInOut,
                                      std::string* normalizedModeOut = nullptr) {
  if (!modeOut || !normalizedValueInOut) return false;
  modeToken = lowercase_ascii(trim_ascii_space(std::move(modeToken)));
  if (modeToken.empty()) return false;

  if (modeToken == "digital" || modeToken == "digit" || modeToken == "0") {
    if (*normalizedValueInOut > 1000u) return false;
    *modeOut = 0u;
    if (normalizedModeOut) *normalizedModeOut = "digital";
    return true;
  }
  if (modeToken == "analog" || modeToken == "analogue" || modeToken == "1") {
    if (*normalizedValueInOut > 255u) return false;
    *modeOut = 1u;
    if (normalizedModeOut) *normalizedModeOut = "analog";
    return true;
  }
  if (modeToken == "off" || modeToken == "none" || modeToken == "disable" || modeToken == "disabled") {
    *modeOut = 0u;
    *normalizedValueInOut = 0u;
    if (normalizedModeOut) *normalizedModeOut = "off";
    return true;
  }
  return false;
}

static bool build_set_trigger_mode_packet(const std::string& modeToken,
                                          uint32_t value,
                                          std::vector<uint8_t>* packetOut,
                                          std::string* normalizedModeOut = nullptr,
                                          uint32_t* normalizedValueOut = nullptr) {
  if (!packetOut) return false;
  uint32_t mode = 0;
  uint32_t normalizedValue = value;
  std::string normalizedMode;
  if (!parse_sensor_trigger_mode(modeToken, &mode, &normalizedValue, &normalizedMode)) return false;

  std::vector<uint8_t> packet(19, 0);
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = 0x00;
  packet[4] = 'T'; packet[5] = 'R'; packet[6] = 'I'; packet[7] = 'G';
  for (int index = 0; index < 4; ++index) {
    packet[8 + index] = static_cast<uint8_t>((normalizedValue >> (8 * index)) & 0xFFu);
    packet[12 + index] = static_cast<uint8_t>((mode >> (8 * index)) & 0xFFu);
  }
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  *packetOut = std::move(packet);
  if (normalizedModeOut) *normalizedModeOut = normalizedMode;
  if (normalizedValueOut) *normalizedValueOut = normalizedValue;
  return true;
}

static bool build_at_command_packet(std::string rawCommand,
                                    std::vector<uint8_t>* packet,
                                    std::string* normalizedCommandOut) {
  if (!packet) return false;

  rawCommand = trim_ascii_space(std::move(rawCommand));
  if (rawCommand.empty()) return false;

  std::istringstream iss(rawCommand);
  std::string cmdToken;
  iss >> cmdToken;
  if (cmdToken.size() < 4 || cmdToken.rfind("AT+", 0) != 0) return false;

  uint64_t param = 0;
  std::string paramToken;
  if (iss >> paramToken) {
    if (!parse_u64_token(paramToken, &param, nullptr)) return false;
    std::string leftover;
    if (iss >> leftover) return false;
  }
  return build_at_command_packet_parts(cmdToken, param, packet, normalizedCommandOut);
}

static uint32_t hton32(uint32_t v){
#ifdef _WIN32
  return htonl(v);
#else
  return htonl(v);
#endif
}
static uint32_t ntoh32(uint32_t v){
#ifdef _WIN32
  return ntohl(v);
#else
  return ntohl(v);
#endif
}

static bool socket_has_pending_read(SOCKET s, int timeoutMs) {
  if (s == INVALID_SOCKET) return false;

  fd_set readSet;
  FD_ZERO(&readSet);
  FD_SET(s, &readSet);

  timeval tv{};
  tv.tv_sec = timeoutMs / 1000;
  tv.tv_usec = (timeoutMs % 1000) * 1000;

#ifdef _WIN32
  const int rc = ::select(0, &readSet, nullptr, nullptr, &tv);
#else
  const int rc = ::select(s + 1, &readSet, nullptr, nullptr, &tv);
#endif
  return rc > 0 && FD_ISSET(s, &readSet);
}

// TCP-layer liveness only.  This does not send the application's HRT/ALE
// heartbeat frames and is invisible to the sensor protocol parser.
static bool enable_tcp_keepalive(SOCKET s, int idleSec, int intervalSec, int probes){
  int yes = 1;
  bool ok = ::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE,
                         reinterpret_cast<const char*>(&yes), sizeof(yes)) == 0;
#ifdef _WIN32
  // Windows controls the probe count at system level; configure idle time and
  // interval for this socket without adding an application heartbeat frame.
  tcp_keepalive inVals{};
  inVals.onoff = 1;
  inVals.keepalivetime = static_cast<ULONG>(std::max(1, idleSec)) * 1000u;
  inVals.keepaliveinterval = static_cast<ULONG>(std::max(1, intervalSec)) * 1000u;
  DWORD bytes = 0;
  ok = ::WSAIoctl(s, SIO_KEEPALIVE_VALS, &inVals, sizeof(inVals), nullptr, 0,
                  &bytes, nullptr, nullptr) == 0 && ok;
  (void)probes;
#else
  idleSec = std::max(1, idleSec);
  intervalSec = std::max(1, intervalSec);
  probes = std::max(1, probes);
  ok = ::setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, &idleSec, sizeof(idleSec)) == 0 && ok;
  ok = ::setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &intervalSec, sizeof(intervalSec)) == 0 && ok;
  ok = ::setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof(probes)) == 0 && ok;
#endif
  return ok;
}

SplitBackendServer::SplitBackendServer(const BackendConfigSB& cfg): cfg_(cfg) {
  auto_uuid_on_connect_enabled_.store(cfg.auto_uuid_on_connect);
  auto_ntp_after_uuid_enabled_.store(cfg.auto_ntp_after_uuid);
  auto_sta_status_poll_enabled_.store(cfg.auto_sta_status_poll);
  ntp_initial_delay_ms_.store(cfg.ntp_initial_delay_ms);
  keepalive_idle_sec_.store(cfg.ka_idle_sec);
  keepalive_interval_sec_.store(cfg.ka_interval_sec);
  keepalive_probes_.store(cfg.ka_probes);
  receive_timeout_ms_.store(cfg.rcv_timeout_ms);
  aggressive_disconnect_ms_.store(cfg.aggressive_disconnect_ms);
  started_steady_at_ = std::chrono::steady_clock::now();
  started_sys_at_ = clock_sys::now();
  if (!uwb_range_logger_.init(cfg_.uwb_range_log_dir)) {
    sb::Logger::error("[UWB_RANGE] failed to create compatible range log");
  }
  uwb_range_logger_.set_enabled(cfg_.uwb_range_log_enabled);
#ifdef _WIN32
  WSADATA wsa{}; WSAStartup(MAKEWORD(2,2), &wsa);
#endif
  TelemetryReporterConfig telemetryConfig;
  telemetryConfig.enabled = cfg_.telemetry_enabled;
  telemetryConfig.endpoint_url = cfg_.telemetry_endpoint_url;
  telemetryConfig.api_key = cfg_.telemetry_api_key;
  telemetryConfig.source_mode = cfg_.telemetry_source_mode;
  telemetryConfig.site_id = cfg_.telemetry_site_id;
  telemetryConfig.collector_id = cfg_.telemetry_collector_id;
  telemetryConfig.outbox_path = cfg_.telemetry_outbox_path;
  telemetry_reporter_ = std::make_unique<TelemetryReporter>(
      std::move(telemetryConfig), [](const std::string& level, const std::string& message) {
        if (level == "error") sb::Logger::error("[telemetry] " + message);
        else if (level == "warn") sb::Logger::warn("[telemetry] " + message);
        else sb::Logger::info("[telemetry] " + message);
      });
  telemetry_reporter_->start();
  if (cfg_.telemetry_enabled) {
    sb::Logger::info("[telemetry] enabled; endpoint=" + cfg_.telemetry_endpoint_url +
                     " outbox=" + cfg_.telemetry_outbox_path);
  }
  sb::Logger::set_error_handler([this](const std::string& level, const std::string& message) {
    simple_json::Value event = simple_json::object();
    event["kind"] = "event";
    event["event"] = "backend_exception";
    event["data"] = simple_json::object();
    event["data"]["component"] = "backend";
    event["data"]["severity"] = level;
    event["data"]["message"] = message;
    event["data"]["time"] = iso_time(clock_sys::now());
    push_event(event);
  });
}

SplitBackendServer::~SplitBackendServer(){
  sb::Logger::set_error_handler({});
  stop();
  if (telemetry_reporter_) telemetry_reporter_->stop();
}

std::string SplitBackendServer::console_status_json(){
  return simple_json::dump(build_status_snapshot_result());
}

void SplitBackendServer::start_ctrl_event_sender(){
  if (ctrl_event_sender_th_.joinable()) return;
  ctrl_event_sender_th_ = std::thread(&SplitBackendServer::ctrl_event_sender_loop, this);
}

void SplitBackendServer::stop_ctrl_event_sender(){
  ctrl_event_queue_cv_.notify_all();
  ctrl_event_space_cv_.notify_all();
  if (ctrl_event_sender_th_.joinable()) ctrl_event_sender_th_.join();
}

bool SplitBackendServer::enqueue_ctrl_event(PendingCtrlEvent&& event){
  if (event.payload.empty()) return true;
  std::unique_lock<std::mutex> lk(ctrl_event_queue_mtx_);
  const size_t eventBytes = event.payload.size();
  if (eventBytes > ctrl_event_queue_limit_bytes_) return false;

  // Progress events are snapshots, not an ordered data stream.  If the UI
  // sender is behind, retain only the newest pending snapshot for the same
  // stream instead of allowing stale SD progress to accumulate.
  if (event.droppable && !event.coalesce_key.empty()) {
    for (auto& queued : ctrl_event_queue_) {
      if (!queued.droppable || queued.event_name != event.event_name
          || queued.coalesce_key != event.coalesce_key) continue;
      ctrl_event_queue_bytes_ -= queued.payload.size();
      queued.payload = std::move(event.payload);
      ctrl_event_queue_bytes_ += queued.payload.size();
      return true;
    }
  }

  // Waveform frames are an ordered time series and must not be coalesced:
  // replacing a pending frame with the newest one creates a visible hole in
  // both the live plot and the UI runtime-history cache. The queue remains
  // bounded below, so a genuinely stalled consumer is still protected from
  // unbounded memory growth.
  if (event.event_name == "sensor_dat_frame" &&
      ctrl_event_queue_bytes_ + eventBytes > ctrl_event_queue_limit_bytes_ / 2u) {
    return false;
  }

  auto drop_one = [this]() -> bool {
    for (auto it = ctrl_event_queue_.begin(); it != ctrl_event_queue_.end(); ++it) {
      // A waveform frame is time-series data. Dropping one creates a visible
      // hole, so only discard auxiliary/diagnostic events under pressure.
      if (!it->droppable || it->event_name == "wave_samples") continue;
      ctrl_event_queue_bytes_ -= it->payload.size();
      ctrl_event_queue_.erase(it);
      return true;
    }
    return false;
  };

  while (ctrl_event_queue_bytes_ + eventBytes > ctrl_event_queue_limit_bytes_) {
    if (!drop_one()) {
      if (event.event_name == "wave_samples") {
        // Preserve ordered waveform data. Waiting here propagates bounded
        // backpressure to the parser shard and ultimately to the sensor TCP
        // receive window instead of silently losing a time interval.
        ctrl_event_space_cv_.wait(lk, [this, eventBytes]() {
          return stopping_.load() ||
            ctrl_event_queue_bytes_ + eventBytes <= ctrl_event_queue_limit_bytes_;
        });
        if (stopping_.load()) return false;
        continue;
      }
      if (event.droppable) return false;
      if (ctrl_event_queue_.empty()) return false;
      ctrl_event_queue_bytes_ -= ctrl_event_queue_.front().payload.size();
      ctrl_event_queue_.pop_front();
    }
  }

  ctrl_event_queue_bytes_ += eventBytes;
  ctrl_event_queue_.emplace_back(std::move(event));
  ctrl_event_queue_cv_.notify_one();
  return true;
}

void SplitBackendServer::ctrl_event_sender_loop(){
  while (true) {
    PendingCtrlEvent event;
    {
      std::unique_lock<std::mutex> lk(ctrl_event_queue_mtx_);
      ctrl_event_queue_cv_.wait(lk, [this]() {
        return stopping_.load() || !ctrl_event_queue_.empty();
      });
      if (ctrl_event_queue_.empty()) {
        if (stopping_.load()) break;
        continue;
      }
      event = std::move(ctrl_event_queue_.front());
      ctrl_event_queue_bytes_ -= event.payload.size();
      ctrl_event_queue_.pop_front();
      ctrl_event_space_cv_.notify_all();
    }

    bool ok = false;
    {
      std::lock_guard<std::mutex> lk(ctrl_mtx_);
      if (ctrl_client_ == INVALID_SOCKET) continue;
      const uint32_t len = (uint32_t)event.payload.size();
      const uint32_t be = hton32(len);
      ok = send_all(ctrl_client_, &be, sizeof(be)) && send_all(ctrl_client_, event.payload.data(), event.payload.size());
    }
    if (!ok) {
      sb::Logger::warn(std::string("[control] async event send failed: ") + event.event_name);
    }
  }
}

void SplitBackendServer::start_sensor_parser_workers(){
  if (!sensor_parser_workers_.empty()) return;
  size_t workerCount = 0u;
  if (cfg_.sensor_parser_workers > 0) {
    workerCount = static_cast<size_t>(cfg_.sensor_parser_workers);
  } else {
    const unsigned int hw = std::thread::hardware_concurrency();
    if (hw <= 2u) workerCount = 2u;
    else workerCount = std::min<size_t>(12u, static_cast<size_t>(hw - 1u));
  }
  if (workerCount == 0u) workerCount = 1u;
  sensor_parser_shards_.clear();
  sensor_parser_workers_.clear();
  {
    std::lock_guard<std::mutex> lk(sensors_session_mtx_);
    sensor_parser_shard_by_ip_.clear();
    next_sensor_parser_shard_ = 0u;
  }
  for (size_t i = 0; i < workerCount; ++i) sensor_parser_shards_.emplace_back();
  for (size_t i = 0; i < workerCount; ++i) {
    sensor_parser_workers_.emplace_back(&SplitBackendServer::sensor_parser_loop, this, i);
  }
}

void SplitBackendServer::stop_sensor_parser_workers(){
  for (auto& shard : sensor_parser_shards_) shard.cv.notify_all();
  for (auto& worker : sensor_parser_workers_) {
    if (worker.joinable()) worker.join();
  }
  sensor_parser_workers_.clear();
  sensor_parser_shards_.clear();
}

uint64_t SplitBackendServer::begin_sensor_session(const std::string& ip){
  std::lock_guard<std::mutex> lk(sensors_session_mtx_);
  uint64_t& sessionId = sensor_session_ids_[ip];
  ++sessionId;
  if (!sensor_parser_shards_.empty()) {
    // Keep one device on one parser shard across reconnects.  This preserves
    // FIFO order between already queued bytes from the old TCP connection and
    // bytes arriving on its replacement connection.
    auto assigned = sensor_parser_shard_by_ip_.find(ip);
    if (assigned == sensor_parser_shard_by_ip_.end()) {
      sensor_parser_shard_by_ip_[ip] = next_sensor_parser_shard_ % sensor_parser_shards_.size();
      next_sensor_parser_shard_ = (next_sensor_parser_shard_ + 1u) % sensor_parser_shards_.size();
    }
  }
  return sessionId;
}

uint64_t SplitBackendServer::current_sensor_session(const std::string& ip){
  std::lock_guard<std::mutex> lk(sensors_session_mtx_);
  auto it = sensor_session_ids_.find(ip);
  return it == sensor_session_ids_.end() ? 0u : it->second;
}

bool SplitBackendServer::enqueue_sensor_rx(const std::string& ip, uint64_t session_id, const uint8_t* data, size_t len){
  if (len == 0) return true;
  // Once a replacement connection owns this IP, stop admitting new bytes
  // from the old socket. Bytes already queued below are still consumed FIFO.
  if (current_sensor_session(ip) != session_id) return false;
  if (sensor_parser_shards_.empty()) {
    rx_handle_sensors_bytes(ip, session_id, data, len);
    return true;
  }
  const size_t queueLimit = std::max<size_t>(65536u, cfg_.sensor_parser_queue_limit_bytes);
  size_t shardIndex = 0u;
  {
    std::lock_guard<std::mutex> sessionLock(sensors_session_mtx_);
    const auto assigned = sensor_parser_shard_by_ip_.find(ip);
    shardIndex = assigned == sensor_parser_shard_by_ip_.end()
      ? (std::hash<std::string>{}(ip) % sensor_parser_shards_.size())
      : (assigned->second % sensor_parser_shards_.size());
  }
  auto& shard = sensor_parser_shards_[shardIndex];
  std::unique_lock<std::mutex> lk(shard.mtx);
  shard.cv.wait(lk, [this, &shard, len, queueLimit](){
    return stopping_.load() || (shard.queued_bytes + len <= queueLimit);
  });
  if (stopping_.load()) return false;
  SensorRxChunk chunk;
  chunk.ip = ip;
  chunk.session_id = session_id;
  chunk.data.assign(data, data + len);
  shard.queued_bytes += chunk.data.size();
  shard.queue.emplace_back(std::move(chunk));
  lk.unlock();
  shard.cv.notify_one();
  return true;
}

void SplitBackendServer::sensor_parser_loop(size_t shard_index){
  auto& shard = sensor_parser_shards_[shard_index];
  while(true){
    SensorRxChunk chunk;
    {
      std::unique_lock<std::mutex> lk(shard.mtx);
      shard.cv.wait(lk, [this, &shard](){ return stopping_.load() || !shard.queue.empty(); });
      if (shard.queue.empty()) {
        if (stopping_.load()) break;
        continue;
      }
      chunk = std::move(shard.queue.front());
      shard.queue.pop_front();
      shard.queued_bytes -= chunk.data.size();
    }
    shard.cv.notify_all();
    if (chunk.data.empty()) continue;
    try {
      rx_handle_sensors_bytes(chunk.ip, chunk.session_id, chunk.data.data(), chunk.data.size());
    } catch(const std::exception& e){
      sb::Logger::exception(std::string("[sensors] parser worker for ") + chunk.ip, e);
    } catch(...){
      sb::Logger::error(std::string("[sensors] parser worker unknown for ") + chunk.ip);
    }
    bool connectionPresent = false;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      connectionPresent = sensors_conns_.find(chunk.ip) != sensors_conns_.end();
    }
    if (!connectionPresent || current_sensor_session(chunk.ip) != chunk.session_id) {
      bool queuedForSession = false;
      {
        std::lock_guard<std::mutex> lk(shard.mtx);
        for (const auto& pending : shard.queue) {
          if (pending.ip == chunk.ip && pending.session_id == chunk.session_id) {
            queuedForSession = true;
            break;
          }
        }
      }
      if (!queuedForSession) {
        std::lock_guard<std::mutex> lk(map_mtx_);
        auto it = sensors_rxbufs_.find(chunk.ip);
        if (it != sensors_rxbufs_.end()) {
          it->second.erase(chunk.session_id);
          if (it->second.empty()) sensors_rxbufs_.erase(it);
        }
      }
    }
  }
}

bool SplitBackendServer::register_client_handler(SOCKET socket){
  if (socket == INVALID_SOCKET) return false;
  std::lock_guard<std::mutex> lock(client_handlers_mtx_);
  if (stopping_.load()) return false;
  active_client_sockets_.insert(socket);
  ++active_client_handlers_;
  return true;
}

void SplitBackendServer::unregister_client_handler(SOCKET socket){
  std::lock_guard<std::mutex> lock(client_handlers_mtx_);
  const auto socketIt = active_client_sockets_.find(socket);
  if (socketIt != active_client_sockets_.end()) active_client_sockets_.erase(socketIt);
  if (active_client_handlers_ > 0) --active_client_handlers_;
  client_handlers_cv_.notify_all();
}

void SplitBackendServer::shutdown_and_wait_for_client_handlers(){
  std::vector<SOCKET> sockets;
  {
    std::lock_guard<std::mutex> lock(client_handlers_mtx_);
    sockets.assign(active_client_sockets_.begin(), active_client_sockets_.end());
  }
  for (const SOCKET socket : sockets) {
#ifdef _WIN32
    ::shutdown(socket, SD_BOTH);
#else
    ::shutdown(socket, SHUT_RDWR);
#endif
  }
  std::unique_lock<std::mutex> lock(client_handlers_mtx_);
  client_handlers_cv_.wait(lock, [this](){ return active_client_handlers_ == 0; });
}

void SplitBackendServer::join_all_threads(){
  // run() and stop() execute on different threads in console/signal-driven
  // shutdowns. std::thread::join is not safe when called concurrently.
  std::lock_guard<std::mutex> joinLock(join_mtx_);
  if (control_th_.joinable()) control_th_.join();
  if (sensors_th_.joinable()) sensors_th_.join();
  if (uwb_th_.joinable()) uwb_th_.join();
  if (housekeeper_th_.joinable()) housekeeper_th_.join();
  shutdown_and_wait_for_client_handlers();
  stop_sensor_parser_workers();
  stop_auto_gain_command_worker();
  stop_ctrl_event_sender();
  stop_auto_gain_writer();
}

void SplitBackendServer::stop(){
  bool expected = false;
  if (!stop_started_.compare_exchange_strong(expected, true)) return;
  stopping_.store(true);
  for (auto& shard : sensor_parser_shards_) shard.cv.notify_all();
  slpc_cv_.notify_all();
  ctrl_event_queue_cv_.notify_all();
  ctrl_event_space_cv_.notify_all();
  auto_gain_command_stop_.store(true);
  auto_gain_commands_cv_.notify_all();
  auto_gain_records_cv_.notify_all();

  SOCKET ctrlClient = INVALID_SOCKET;
  std::vector<SOCKET> sensorClients;
  std::vector<SOCKET> uwbClients;
  {
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    ctrlClient = ctrl_client_;
  }
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    sensorClients.reserve(sensors_conns_.size());
    for (const auto& kv : sensors_conns_) {
      if (kv.second != INVALID_SOCKET) sensorClients.push_back(kv.second);
    }
    uwbClients.reserve(uwb_conns_.size());
    for (const auto& kv : uwb_conns_) {
      if (kv.second != INVALID_SOCKET) uwbClients.push_back(kv.second);
    }
  }

  auto shutdown_socket = [](SOCKET s) {
    if (s == INVALID_SOCKET) return;
#ifdef _WIN32
    ::shutdown(s, SD_BOTH);
#else
    ::shutdown(s, SHUT_RDWR);
#endif
  };

  shutdown_socket(ctrlClient);
  for (SOCKET s : sensorClients) shutdown_socket(s);
  for (SOCKET s : uwbClients) shutdown_socket(s);

#ifdef _WIN32
  if (control_ls_!=INVALID_SOCKET) {closesocket(control_ls_); control_ls_=INVALID_SOCKET;}
  if (sensors_ls_!=INVALID_SOCKET) {closesocket(sensors_ls_); sensors_ls_=INVALID_SOCKET;}
  if (uwb_ls_!=INVALID_SOCKET) {closesocket(uwb_ls_); uwb_ls_=INVALID_SOCKET;}
#else
  if (control_ls_!=INVALID_SOCKET) {::close(control_ls_); control_ls_=INVALID_SOCKET;}
  if (sensors_ls_!=INVALID_SOCKET) {::close(sensors_ls_); sensors_ls_=INVALID_SOCKET;}
  if (uwb_ls_!=INVALID_SOCKET) {::close(uwb_ls_); uwb_ls_=INVALID_SOCKET;}
#endif
  join_all_threads();
  if (telemetry_reporter_) telemetry_reporter_->stop();
}

void SplitBackendServer::run(){
  start_ctrl_event_sender();
  start_auto_gain_writer();
  start_auto_gain_command_worker();
  load_uwb_calibration_cache();
  audit_sd_upload_temp_files("startup");
  start_sensor_parser_workers();
  // control listener
  control_th_ = std::thread(&SplitBackendServer::control_listener_loop, this);
  // sensors & uwb listeners
  sensors_th_ = std::thread(&SplitBackendServer::sensors_listener_loop, this);
  uwb_th_     = std::thread(&SplitBackendServer::uwb_listener_loop, this);
  // background housekeeper
  housekeeper_th_ = std::thread(&SplitBackendServer::housekeeper_loop, this);

  join_all_threads();
}

static SOCKET make_listener(const std::string& ip, uint16_t port){
#ifdef _WIN32
  SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
  SOCKET s = ::socket(AF_INET, SOCK_STREAM, 0);
#endif
  if (s==INVALID_SOCKET) return INVALID_SOCKET;
  int opt=1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
  sockaddr_in addr{}; addr.sin_family=AF_INET; addr.sin_port=htons(port);
  inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);
  if (::bind(s, (sockaddr*)&addr, sizeof(addr))==SOCKET_ERROR) {
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
    return INVALID_SOCKET;
  }
  if (::listen(s, SOMAXCONN)==SOCKET_ERROR) {
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
    return INVALID_SOCKET;
  }
  return s;
}

static void close_socket_quietly(SOCKET s){
  if (s == INVALID_SOCKET) return;
#ifdef _WIN32
  ::shutdown(s, SD_BOTH);
  ::closesocket(s);
#else
  ::shutdown(s, SHUT_RDWR);
  ::close(s);
#endif
}

void SplitBackendServer::housekeeper_loop(){
  using clock = std::chrono::steady_clock;
  bool lastStaStatusPollEnabled = auto_sta_status_poll_enabled_.load();
  auto nextStaStatusPoll = lastStaStatusPollEnabled
    ? clock::now() + std::chrono::minutes(10)
    : clock::time_point::max();
  auto nextAutoFlowAudit = clock::now() + std::chrono::seconds(3);
  std::string lastAutoFlowSummary;
  while(!stopping_.load()){
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto now = clock::now();
    ota_watchdog_tick();
    // Local SD progress watchdog only.  It never sends a heartbeat or changes
    // TCP liveness; it reports once when an active upload stops advancing so
    // the operator can see the last accepted packet.
    struct SdStallNotice {
      std::string ip;
      std::string uuid6;
      uint32_t transfer_id{0};
      uint32_t packet_count{0};
      uint64_t received_packets{0};
      uint64_t received_bytes{0};
      uint32_t last_packet_index{0};
      bool has_last_packet{false};
      uint64_t idle_seconds{0};
    };
    std::vector<SdStallNotice> sdStalls;
    {
      constexpr auto kSdUploadStallTimeout = std::chrono::seconds(15);
      std::lock_guard<std::mutex> lk(sd_mtx_);
      for (auto& kv : sd_sessions_) {
        auto& session = kv.second;
        if (!session.active || session.progress_stall_reported
            || session.last_progress_at.time_since_epoch().count() == 0
            || (session.manifest_mode && session.manifest_packet_count != 0
                && session.manifest_received_packets >= session.manifest_packet_count)
            || now - session.last_progress_at < kSdUploadStallTimeout) continue;
        session.progress_stall_reported = true;
        SdStallNotice notice;
        notice.ip = kv.first;
        notice.uuid6 = session.uuid6;
        notice.transfer_id = session.transfer_id;
        notice.packet_count = session.manifest_mode ? session.manifest_packet_count : 0;
        notice.received_packets = session.manifest_mode
            ? session.manifest_received_packets : session.packets;
        notice.received_bytes = session.manifest_mode
            ? session.manifest_received_bytes : session.bytes;
        notice.last_packet_index = session.last_packet_index;
        notice.has_last_packet = session.has_last_packet;
        notice.idle_seconds = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(now - session.last_progress_at).count());
        sdStalls.emplace_back(std::move(notice));
      }
    }
    for (const auto& notice : sdStalls) {
      std::ostringstream detail;
      if (notice.has_last_packet) {
        detail << "last_packet=" << (static_cast<uint64_t>(notice.last_packet_index) + 1u)
               << "/" << notice.packet_count
               << " next_expected=" << (static_cast<uint64_t>(notice.last_packet_index) + 2u);
      } else {
        detail << "last_packet=none";
      }
      detail << " received=" << notice.received_packets;
      if (notice.packet_count != 0) detail << "/" << notice.packet_count;
      detail << " received_bytes=" << notice.received_bytes
             << " idle_seconds=" << notice.idle_seconds;
      publish_sd_upload_log(notice.ip, "PACKET_STUCK", detail.str(),
                            notice.transfer_id, 0, false);
    }
    const bool autoUuidEnabled = auto_uuid_on_connect_enabled_.load();
    const bool autoNtpEnabled = auto_ntp_after_uuid_enabled_.load();
    const bool staStatusPollEnabled = auto_sta_status_poll_enabled_.load();
    if (staStatusPollEnabled != lastStaStatusPollEnabled) {
      nextStaStatusPoll = staStatusPollEnabled
        ? now + std::chrono::minutes(10)
        : clock::time_point::max();
      lastStaStatusPollEnabled = staStatusPollEnabled;
    }
    // UUID tasks
    std::vector<std::string> toErase;
    std::vector<std::string> uuidRetryExhaustedIps;
    std::vector<std::string> dueUuidIps;
    // A runtime option change must take effect before an already queued task
    // reaches the send path. Otherwise disabling auto UUID/NTP leaves the
    // old retry queue active until it naturally expires.
    if (!autoUuidEnabled) {
      std::lock_guard<std::mutex> lk(tasks_mtx_);
      uuid_tasks_.clear();
    }
    {
      std::lock_guard<std::mutex> lk(tasks_mtx_);
      for (auto &kv : uuid_tasks_){
        const std::string& ip = kv.first; Pending &p = kv.second;
        if (now >= p.due){
          if (p.attempts >= cfg_.max_uuid_retries){ toErase.push_back(ip); uuidRetryExhaustedIps.push_back(ip); continue; }
          dueUuidIps.push_back(ip);
          p.attempts++; p.due = now + std::chrono::milliseconds(cfg_.retry_interval_ms);
        }
      }
      for (auto &ip: toErase) uuid_tasks_.erase(ip);
    }
    if (!uuidRetryExhaustedIps.empty()) {
      std::lock_guard<std::mutex> lk(map_mtx_);
      for (const auto& ip : uuidRetryExhaustedIps) sensors_meta_[ip].markUuidAutoRetryExhausted();
    }
    if (!dueUuidIps.empty()) {
      const auto pkt = uuidproto::build_request_at_eat();
      simple_json::Value sendResults = tx_send_list_collect("sensors", pkt, dueUuidIps, 0);
      try {
        for (const auto& entry : sendResults.as_array()) {
          const auto& obj = entry.as_object();
          const std::string ip = obj.at("ip").as_string();
          const bool ok = obj.at("success").as_bool();
          if (ok) sb::Logger::info(std::string("[auto] retry UUID -> ") + ip);
          else sb::Logger::warn(std::string("[auto] retry UUID send failed -> ") + ip);
        }
      } catch(...) { }
    }
    // NTP tasks
    toErase.clear();
    std::vector<std::string> dueNtpIps;
    std::vector<std::string> ntpRetryExhaustedIps;
    if (!autoNtpEnabled) {
      std::lock_guard<std::mutex> lk(tasks_mtx_);
      ntp_tasks_.clear();
      std::lock_guard<std::mutex> mapLock(map_mtx_);
      for (auto& kv : sensors_meta_) kv.second.setNtpRequested(false);
    }
    {
      std::lock_guard<std::mutex> lk(tasks_mtx_);
      for (auto &kv : ntp_tasks_){
        const std::string& ip = kv.first; Pending &p = kv.second;
        if (now >= p.due){
          if (p.attempts >= cfg_.max_ntp_retries){ toErase.push_back(ip); ntpRetryExhaustedIps.push_back(ip); continue; }
          dueNtpIps.push_back(ip);
          p.attempts++; p.due = now + std::chrono::milliseconds(cfg_.retry_interval_ms);
        }
      }
      for (auto &ip: toErase) ntp_tasks_.erase(ip);
    }
    if (!ntpRetryExhaustedIps.empty()) {
      std::lock_guard<std::mutex> lk(map_mtx_);
      for (const auto& ip : ntpRetryExhaustedIps) sensors_meta_[ip].markNtpAutoRetryExhausted();
    }
    if (!dueNtpIps.empty()) {
      // SD upload has priority over automatic NTP.  Re-check immediately
      // before sending because prearm can race with task collection above.
      dueNtpIps.erase(std::remove_if(dueNtpIps.begin(), dueNtpIps.end(),
                                     [this](const std::string& ip) {
                                       if (!is_sd_upload_active(ip)) return false;
                                       clear_ntp_task(ip);
                                       sb::Logger::info(std::string("[auto] skip NTP during SD upload -> ") + ip);
                                       return true;
                                     }), dueNtpIps.end());
    }
    if (!dueNtpIps.empty()) {
      const auto pkt = uuidproto::build_ntp_request_at_eat();
      simple_json::Value sendResults = tx_send_list_collect("sensors", pkt, dueNtpIps, 0);
      try {
        for (const auto& entry : sendResults.as_array()) {
          const auto& obj = entry.as_object();
          const std::string ip = obj.at("ip").as_string();
          const bool ok = obj.at("success").as_bool();
          if (ok) sb::Logger::info(std::string("[auto] send NTP -> ") + ip);
          else sb::Logger::warn(std::string("[auto] send NTP failed -> ") + ip);
        }
      } catch(...) { }
    }

    if (autoUuidEnabled) {
      std::vector<std::string> uuidCatchupCandidates;
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        const double minConnectedSec = std::max(1.0, static_cast<double>(cfg_.retry_interval_ms) / 1000.0);
        for (const auto& kv : sensors_conns_) {
          const std::string& ip = kv.first;
          auto metaIt = sensors_meta_.find(ip);
          if (metaIt == sensors_meta_.end()) continue;
          const SensorInfo& meta = metaIt->second;
          if (meta.hasUuid() || meta.uuidAutoRetryExhausted()) continue;
          if (meta.connectedSeconds() < minConnectedSec) continue;
          uuidCatchupCandidates.push_back(ip);
        }
      }
      if (!uuidCatchupCandidates.empty()) {
        std::vector<std::string> uuidCatchupIps;
        {
          std::lock_guard<std::mutex> lk(tasks_mtx_);
          for (const auto& ip : uuidCatchupCandidates) {
            if (uuid_tasks_.find(ip) == uuid_tasks_.end()) uuidCatchupIps.push_back(ip);
          }
        }
        for (const auto& ip : uuidCatchupIps) {
          schedule_uuid_task(ip, false);
          sb::Logger::info(std::string("[auto] schedule UUID catch-up -> ") + ip);
        }
      }
    }

    if (autoNtpEnabled) {
      std::vector<std::string> ntpCatchupIps;
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        const double minConnectedSec = std::max(1.0, static_cast<double>(ntp_initial_delay_ms_.load()) / 1000.0);
        for (const auto& kv : sensors_conns_) {
          const std::string& ip = kv.first;
          auto metaIt = sensors_meta_.find(ip);
          if (metaIt == sensors_meta_.end()) continue;
          const SensorInfo& meta = metaIt->second;
          if (meta.ntpOk() || meta.ntpRequested() || meta.ntpAutoRetryExhausted()) continue;
          if (meta.connectedSeconds() < minConnectedSec) continue;
          ntpCatchupIps.push_back(ip);
        }
      }
      ntpCatchupIps.erase(std::remove_if(ntpCatchupIps.begin(), ntpCatchupIps.end(),
                                         [this](const std::string& ip) {
                                           return is_sd_upload_active(ip);
                                         }), ntpCatchupIps.end());
      for (const auto& ip : ntpCatchupIps) {
        schedule_ntp_task(ip, 0);
        sb::Logger::info(std::string("[auto] schedule NTP catch-up -> ") + ip);
      }
    }

    if (now >= nextAutoFlowAudit) {
      int connectedCount = 0;
      int uuidDoneCount = 0;
      int ntpDoneCount = 0;
      int uuidPendingCount = 0;
      int ntpPendingCount = 0;
      std::vector<std::string> missingUuidIps;
      std::vector<std::string> missingNtpIps;
      std::vector<std::string> missingUuidLabels;
      std::vector<std::string> missingNtpLabels;
      {
        std::lock_guard<std::mutex> lkTasks(tasks_mtx_);
        uuidPendingCount = static_cast<int>(uuid_tasks_.size());
        ntpPendingCount = static_cast<int>(ntp_tasks_.size());
        std::lock_guard<std::mutex> lkMap(map_mtx_);
        connectedCount = static_cast<int>(sensors_conns_.size());
        for (const auto& kv : sensors_conns_) {
          const std::string& ip = kv.first;
          auto metaIt = sensors_meta_.find(ip);
          if (metaIt == sensors_meta_.end()) continue;
          const SensorInfo& meta = metaIt->second;
          const std::string label = meta.label().empty() ? ip : meta.label();
          const bool uuidPending = uuid_tasks_.find(ip) != uuid_tasks_.end();
          const bool ntpPending = ntp_tasks_.find(ip) != ntp_tasks_.end();
          if (meta.hasUuid()) ++uuidDoneCount;
          else if (autoUuidEnabled && !uuidPending && !meta.uuidAutoRetryExhausted()) {
            missingUuidIps.push_back(ip);
            missingUuidLabels.push_back(label);
          }
          if (meta.ntpOk()) ++ntpDoneCount;
          else if (autoNtpEnabled && !ntpPending && !meta.ntpAutoRetryExhausted()) {
            missingNtpIps.push_back(ip);
            missingNtpLabels.push_back(label);
          }
        }
      }

      if (!missingNtpIps.empty()) {
        std::vector<std::string> filteredIps;
        std::vector<std::string> filteredLabels;
        for (size_t i = 0; i < missingNtpIps.size(); ++i) {
          if (is_sd_upload_active(missingNtpIps[i])) continue;
          filteredIps.push_back(missingNtpIps[i]);
          filteredLabels.push_back(missingNtpLabels[i]);
        }
        missingNtpIps.swap(filteredIps);
        missingNtpLabels.swap(filteredLabels);
      }

      for (const auto& ip : missingUuidIps) {
        schedule_uuid_task(ip, false);
      }
      for (const auto& ip : missingNtpIps) {
        schedule_ntp_task(ip, 0);
      }

      auto join_labels = [](const std::vector<std::string>& labels) {
        std::ostringstream oss;
        const size_t limit = std::min<size_t>(labels.size(), 8u);
        for (size_t i = 0; i < limit; ++i) {
          if (i > 0) oss << ", ";
          oss << labels[i];
        }
        if (labels.size() > limit) oss << " ...";
        return oss.str();
      };

      std::ostringstream summary;
      summary << "[auto-flow] connected=" << connectedCount
              << " uuid_done=" << uuidDoneCount
              << " uuid_pending=" << uuidPendingCount
              << " ntp_done=" << ntpDoneCount
              << " ntp_pending=" << ntpPendingCount;
      if (!missingUuidIps.empty()) summary << " uuid_missing=" << missingUuidIps.size();
      if (!missingNtpIps.empty()) summary << " ntp_missing=" << missingNtpIps.size();
      const std::string summaryText = summary.str();
      const bool shouldNotify = (summaryText != lastAutoFlowSummary) || !missingUuidIps.empty() || !missingNtpIps.empty();
      if (shouldNotify) {
        sb::Logger::info(summaryText);
        try {
          simple_json::Value ev = simple_json::object();
          ev["kind"] = "event";
          ev["event"] = "status_line";
          ev["data"] = simple_json::object();
          std::string text = summaryText;
          if (!missingUuidLabels.empty()) text += std::string(" | UUID补发=") + join_labels(missingUuidLabels);
          if (!missingNtpLabels.empty()) text += std::string(" | NTP补发=") + join_labels(missingNtpLabels);
          ev["data"]["text"] = text;
          push_event(ev);
        } catch(...) { }
        lastAutoFlowSummary = summaryText;
      }
      nextAutoFlowAudit = now + std::chrono::seconds(3);
    }

    if (staStatusPollEnabled && now >= nextStaStatusPoll){
      std::vector<uint8_t> staPoll;
      std::string staCommand;
      (void)build_sensor_collection_packet("request_status", &staPoll, &staCommand);
      std::vector<std::pair<std::string, SOCKET>> sockets;
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        sockets.reserve(sensors_conns_.size());
        for (const auto& kv : sensors_conns_) sockets.push_back(kv);
      }
      for (const auto& entry : sockets){
        if (entry.second == INVALID_SOCKET) continue;
        const bool ok = send_all(entry.second, staPoll.data(), staPoll.size());
        if (ok) sb::Logger::info(std::string("[auto] request STS3 status -> ") + entry.first
                                 + " command=" + staCommand);
      }
      nextStaStatusPoll = now + std::chrono::minutes(10);
    }

    /*
    // Disabled: do not infer a device disconnect from RX inactivity.
    const int aggressiveDisconnectMs = aggressive_disconnect_ms_.load();
    if (aggressiveDisconnectMs > 0){
      std::vector<std::string> toDrop;
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        for (auto &kv : sensors_meta_){
          const std::string &ip = kv.first; const SensorInfo &info = kv.second;
          double idleSec = info.secondsSinceLastRx();
          if (idleSec * 1000.0 >= static_cast<double>(aggressiveDisconnectMs)){
            if (sensors_conns_.find(ip) != sensors_conns_.end()) toDrop.push_back(ip);
          }
        }
      }
      for (const auto &ip : toDrop){
        SOCKET s = INVALID_SOCKET;
        {
          std::lock_guard<std::mutex> lk(map_mtx_);
          auto it = sensors_conns_.find(ip);
          if (it!=sensors_conns_.end()) { s = it->second; sensors_conns_.erase(it); }
        }
        if (s!=INVALID_SOCKET){
#ifdef _WIN32
          closesocket(s);
#else
          ::close(s);
#endif
          sb::Logger::warn(std::string("[sensors] aggressive drop due to inactivity: ")+device_label(ip));
          {
            std::lock_guard<std::mutex> lk(tasks_mtx_);
            uuid_tasks_.erase(ip); ntp_tasks_.erase(ip);
          }
          try{
            simple_json::Value evt = simple_json::object(); evt["kind"] = "event"; evt["event"] = "sensors_count_changed"; simple_json::Value data = simple_json::object();
            data["ip"] = ip; data["uuid"] = device_label(ip); data["state"] = "disconnected"; data["count"] = (int)current_sensors_count(); evt["data"] = data; push_event(evt);
            if (should_publish_device_stats(ip, true)) publish_device_stats();
          }catch(...){ }
        }
      }
    }
    */
  }
}

void SplitBackendServer::schedule_uuid_task(const std::string& ip, bool already_sent){
  using clock = std::chrono::steady_clock;
  const auto desiredDue = clock::now() + std::chrono::milliseconds(cfg_.retry_interval_ms);
  std::lock_guard<std::mutex> lk(tasks_mtx_);
  auto it = uuid_tasks_.find(ip);
  if (it == uuid_tasks_.end()) {
    Pending p;
    p.attempts = already_sent ? 1 : 0;
    p.due = desiredDue;
    uuid_tasks_[ip] = p;
    return;
  }

  if (desiredDue < it->second.due) it->second.due = desiredDue;
  if (already_sent && it->second.attempts < 1) it->second.attempts = 1;
}
void SplitBackendServer::schedule_ntp_task(const std::string& ip, int initial_delay_ms, uint64_t session_id){
  // Hold the SD lock while inserting the task.  prearm_sd_upload_sessions()
  // takes the same lock before cancelling NTP, so the two operations cannot
  // cross and leave a newly scheduled task behind.
  std::unique_lock<std::mutex> sdLock(sd_mtx_);
  auto sdIt = sd_sessions_.find(ip);
  if (sdIt != sd_sessions_.end() && (sdIt->second.pending || sdIt->second.active)) return;
  using clock = std::chrono::steady_clock;
  const auto desiredDue = clock::now() + std::chrono::milliseconds(initial_delay_ms);
  {
    std::lock_guard<std::mutex> lk(tasks_mtx_);
    if (session_id && current_sensor_session(ip) != session_id) return;
    auto it = ntp_tasks_.find(ip);
    if (it == ntp_tasks_.end()) {
      Pending p; p.attempts = 0; p.due = desiredDue; ntp_tasks_[ip]=p;
    } else if (desiredDue < it->second.due) {
      it->second.due = desiredDue;
    }
  }
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    if (!session_id || current_sensor_session(ip) == session_id) sensors_meta_[ip].setNtpRequested(true);
  }
}
void SplitBackendServer::clear_uuid_task(const std::string& ip, uint64_t session_id){
  std::lock_guard<std::mutex> lk(tasks_mtx_);
  if (!session_id || current_sensor_session(ip) == session_id) uuid_tasks_.erase(ip);
}
void SplitBackendServer::clear_ntp_task(const std::string& ip){
  {
    std::lock_guard<std::mutex> lk(tasks_mtx_);
    ntp_tasks_.erase(ip);
  }
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto it = sensors_meta_.find(ip);
    if (it != sensors_meta_.end()) it->second.setNtpRequested(false);
  }
}

static void shutdown_socket_quietly(SOCKET s){
  if (s == INVALID_SOCKET) return;
#ifdef _WIN32
  ::shutdown(s, SD_BOTH);
#else
  ::shutdown(s, SHUT_RDWR);
#endif
}

bool SplitBackendServer::is_sd_upload_active(const std::string& ip){
  std::lock_guard<std::mutex> lk(sd_mtx_);
  auto it = sd_sessions_.find(ip);
  return it != sd_sessions_.end() && (it->second.pending || it->second.active);
}

void SplitBackendServer::abort_sd_upload_on_reconnect(const std::string& ip,
                                                       uint64_t new_session_id){
  // A new TCP session must never inherit the old connection's SD-upload mode.
  // Check without creating a session first; the IO lock is only needed when
  // there is an active/pending session to close.
  bool candidate = false;
  {
    std::lock_guard<std::mutex> lk(sd_mtx_);
    const auto it = sd_sessions_.find(ip);
    candidate = it != sd_sessions_.end()
        && (it->second.pending || it->second.active)
        && it->second.connection_session_id != new_session_id;
  }
  if (!candidate) return;

  const std::string before = sd_upload_session_snapshot(ip);
  const auto sdIoMutex = sd_io_mutex_for(ip);
  std::unique_lock<std::mutex> sdIoLock(*sdIoMutex);
  std::string uuid6;
  std::vector<std::string> fileMarkers;
  bool aborted = false;
  {
    std::lock_guard<std::mutex> lk(sd_mtx_);
    auto it = sd_sessions_.find(ip);
    if (it == sd_sessions_.end()) return;
    auto& session = it->second;
    if (!(session.pending || session.active)
        || session.connection_session_id == new_session_id) {
      return;
    }
    if (session.manifest_stream.is_open()) {
      session.manifest_stream.flush();
      session.manifest_stream.close();
    }
    if (session.stream.is_open()) {
      session.stream.flush();
      session.stream.close();
    }
    uuid6 = session.uuid6;
    fileMarkers.assign(session.file_markers_written.begin(),
                       session.file_markers_written.end());
    session.file_markers_written.clear();
    session.pending = false;
    session.active = false;
    session.finished = false;
    session.connection_session_id = 0;
    // Keep counters and paths for diagnostics/retry display, but make the
    // protocol inactive so stale SD frames cannot write after reconnect.
    session.manifest_mode = false;
    session.manifest_received_bitmap.clear();
    session.upload_marker_written = false;
    aborted = true;
  }
  sdIoLock.unlock();
  if (!aborted) return;

  try {
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path("SD_data")
                              / (std::string(".upload_ip_") + ip + ".flag"), ec);
    if (!uuid6.empty()) {
      ec.clear();
      std::filesystem::remove(std::filesystem::path("SD_data")
                                / (std::string(".upload_uuid_") + uuid6 + ".flag"), ec);
    }
    for (const auto& marker : fileMarkers) {
      ec.clear();
      std::filesystem::remove(marker, ec);
    }
  } catch (...) { }

  publish_sd_upload_log(ip, "RECONNECT_ABORT",
                        "new TCP session interrupted the previous SD upload; "
                        "partial data is kept and subsequent frames use normal DAT mode "
                          + before,
                        0, 0, true);
  publish_sd_upload_stats();
}

std::shared_ptr<std::mutex> SplitBackendServer::sd_io_mutex_for(const std::string& ip){
  std::lock_guard<std::mutex> lk(sd_mtx_);
  return sd_sessions_[ip].io_mtx;
}

void SplitBackendServer::control_listener_loop(){
  while(!stopping_.load()){
    if (control_ls_==INVALID_SOCKET){
      control_ls_ = make_listener(cfg_.control_bind_ip, cfg_.control_port);
      if (control_ls_==INVALID_SOCKET){
        sb::Logger::error("[control] listen failed on " + cfg_.control_bind_ip + ":" + std::to_string(cfg_.control_port) + ", retry in 1s");
        std::this_thread::sleep_for(1s);
        continue;
      }
      sb::Logger::info("[control] listening at " + cfg_.control_bind_ip + ":" + std::to_string(cfg_.control_port));
    }
#ifdef _WIN32
    SOCKET c = ::accept(control_ls_, nullptr, nullptr);
#else
    SOCKET c = ::accept(control_ls_, nullptr, nullptr);
#endif
    if (c==INVALID_SOCKET){ std::this_thread::sleep_for(100ms); continue; }
    {
      std::lock_guard<std::mutex> lk(ctrl_mtx_);
      if (ctrl_client_!=INVALID_SOCKET) {
#ifdef _WIN32
        closesocket(c);
#else
        ::close(c);
#endif
        continue;
      }
      ctrl_client_=c;
    }
    if (!register_client_handler(c)) {
      {
        std::lock_guard<std::mutex> lk(ctrl_mtx_);
        if (ctrl_client_ == c) ctrl_client_ = INVALID_SOCKET;
      }
      close_socket_quietly(c);
      continue;
    }
    try {
      std::thread([this, c]() {
        try { handle_control_client(c); }
        catch (const std::exception& e) { sb::Logger::exception("[control] handler", e); }
        catch (...) { sb::Logger::error("[control] handler unknown exception"); }
        unregister_client_handler(c);
      }).detach();
    } catch (...) {
      unregister_client_handler(c);
      {
        std::lock_guard<std::mutex> lk(ctrl_mtx_);
        if (ctrl_client_ == c) ctrl_client_ = INVALID_SOCKET;
      }
      close_socket_quietly(c);
      sb::Logger::error("[control] failed to create handler thread");
    }
  }
}

void SplitBackendServer::sensors_listener_loop(){
  while(!stopping_.load()){
    if (sensors_ls_==INVALID_SOCKET){
      sensors_ls_ = make_listener(cfg_.sensors_bind_ip, cfg_.sensors_port);
      if (sensors_ls_==INVALID_SOCKET){
        sb::Logger::error("[sensors] listen failed on " + cfg_.sensors_bind_ip + ":" + std::to_string(cfg_.sensors_port) + ", retry in 1s");
        std::this_thread::sleep_for(1s);
        continue;
      }
      sb::Logger::info("[sensors] listening at " + cfg_.sensors_bind_ip + ":" + std::to_string(cfg_.sensors_port));
    }
    SOCKET c = ::accept(sensors_ls_, nullptr, nullptr);
    if (c==INVALID_SOCKET){ std::this_thread::sleep_for(100ms); continue; }
    const size_t configuredMax = cfg_.max_sensor_connections < 32 ? 32 : (cfg_.max_sensor_connections > 1024 ? 1024 : cfg_.max_sensor_connections);
    bool reserved = false;
    for (;;) {
      size_t active = active_sensor_handlers_.load(std::memory_order_relaxed);
      if (active >= configuredMax) break;
      if (active_sensor_handlers_.compare_exchange_weak(active, active + 1,
                                                        std::memory_order_acq_rel,
                                                        std::memory_order_relaxed)) {
        reserved = true;
        break;
      }
    }
    if (!reserved) {
      close_socket_quietly(c);
      sb::Logger::warn("[sensors] connection limit reached; rejected new sensor connection");
      continue;
    }
    std::string ip = sock_peer_ip(c);
    sb::Logger::info(std::string("[sensors] accept from ")+ip);
    // 若已有同一 IP 的连接尚未断开，新连接视为“重启（TCP重连）”场景，进行一次性告警（带冷却）
    bool preemptRebootAlert = false;
    SOCKET replaced = INVALID_SOCKET;
    uint64_t sessionId = 0;
    std::unique_lock<std::mutex> lifecycle(sensor_lifecycle_mutex(ip));
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      auto nowSteady = std::chrono::steady_clock::now();
      auto itCd = reboot_tcp_cooldown_until_.find(ip);
      bool inCooldown = (itCd != reboot_tcp_cooldown_until_.end()) && (nowSteady < itCd->second);
      auto itExisting = sensors_conns_.find(ip);
      if (itExisting != sensors_conns_.end() && itExisting->second != INVALID_SOCKET) replaced = itExisting->second;
      if (itExisting != sensors_conns_.end() && itExisting->second != INVALID_SOCKET && !inCooldown){
        preemptRebootAlert = true;
        // 取消冷却：每次发生 TCP 重连抢占都上报告警
        reboot_tcp_cooldown_until_[ip] = nowSteady;
      }
      // 记录/覆盖当前连接，并初始化元信息
      sessionId = begin_sensor_session(ip);
      sensors_conns_[ip]=c;
      {
        std::lock_guard<std::mutex> otaLock(ota_mtx_);
        ota_sessions_.erase(ip);
      }
      auto &meta = sensors_meta_[ip];
      meta.setIp(ip);
      meta.markConnectedNow();
      meta.clearUuid();
    }
    if (replaced != INVALID_SOCKET && replaced != c) shutdown_socket_quietly(replaced);
    {
      std::lock_guard<std::mutex> tasks(tasks_mtx_);
      uuid_tasks_.erase(ip);
      ntp_tasks_.erase(ip);
    }
    lifecycle.unlock();
    if (preemptRebootAlert){
      try{
        simple_json::Value ev = simple_json::object();
        ev["kind"] = "event"; ev["event"] = "cmd_error"; ev["data"] = simple_json::object();
        // UUID 后缀若已登记则显示，否则显示 IP
        std::string u6; { std::lock_guard<std::mutex> lk(map_mtx_); auto it = sensors_meta_.find(ip); if (it!=sensors_meta_.end()) u6 = it->second.uuidSuffix(6); }
        ev["data"]["ip"] = ip; ev["data"]["uuid_suffix"] = u6; ev["data"]["time"] = iso_time(clock_sys::now());
        ev["data"]["message"] = "设备重启（TCP重连，旧连接未断）"; ev["data"]["raw_key"] = "REBOOT_TCP_PREEMPT";
        push_event(ev);
      }catch(...){ }
    }
    if (!register_client_handler(c)) {
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        const auto it = sensors_conns_.find(ip);
        if (it != sensors_conns_.end() && it->second == c) sensors_conns_.erase(it);
      }
      active_sensor_handlers_.fetch_sub(1, std::memory_order_acq_rel);
      close_socket_quietly(c);
      continue;
    }
    try {
      std::thread([this,c,ip,sessionId](){
        try { this->handle_sensors_client(c, ip, sessionId); }
        catch(const std::exception& e){ sb::Logger::exception(std::string("[sensors] handler exception for ")+ip, e); }
        catch(...){ sb::Logger::error(std::string("[sensors] handler unknown exception for ")+ip); }
        active_sensor_handlers_.fetch_sub(1, std::memory_order_acq_rel);
        unregister_client_handler(c);
      }).detach();
    } catch (...) {
      active_sensor_handlers_.fetch_sub(1, std::memory_order_acq_rel);
      unregister_client_handler(c);
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        auto it = sensors_conns_.find(ip);
        if (it != sensors_conns_.end() && it->second == c) sensors_conns_.erase(it);
      }
      close_socket_quietly(c);
      sb::Logger::error("[sensors] failed to create handler thread");
    }
  }
}

void SplitBackendServer::uwb_listener_loop(){
  while(!stopping_.load()){
    if (uwb_ls_==INVALID_SOCKET){
      uwb_ls_ = make_listener(cfg_.uwb_bind_ip, cfg_.uwb_port);
      if (uwb_ls_==INVALID_SOCKET){
        sb::Logger::error("[uwb] listen failed on " + cfg_.uwb_bind_ip + ":" + std::to_string(cfg_.uwb_port) + ", retry in 1s");
        std::this_thread::sleep_for(1s);
        continue;
      }
      sb::Logger::info("[uwb] listening at " + cfg_.uwb_bind_ip + ":" + std::to_string(cfg_.uwb_port));
    }
    SOCKET c = ::accept(uwb_ls_, nullptr, nullptr);
    if (c==INVALID_SOCKET){ std::this_thread::sleep_for(100ms); continue; }
    std::string ip = sock_peer_ip(c);
    sb::Logger::info(std::string("[uwb] accept from ")+ip);
    if (!register_client_handler(c)) {
      close_socket_quietly(c);
      continue;
    }
    SOCKET replaced = INVALID_SOCKET;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      const auto existing = uwb_conns_.find(ip);
      if (existing != uwb_conns_.end() && existing->second != INVALID_SOCKET) replaced = existing->second;
      uwb_conns_[ip]=c;
    }
    // The old handler owns and closes its socket. Only shutdown here to wake
    // recv(); closing it from both threads risks closing a newly reused handle.
    if (replaced != INVALID_SOCKET && replaced != c) shutdown_socket_quietly(replaced);
    try {
      std::thread([this,c,ip](){
        try { this->handle_uwb_client(c, ip); }
        catch(const std::exception& e){ sb::Logger::exception(std::string("[uwb] handler exception for ")+ip, e); }
        catch(...){ sb::Logger::error(std::string("[uwb] handler unknown exception for ")+ip); }
        unregister_client_handler(c);
      }).detach();
    } catch (...) {
      unregister_client_handler(c);
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        const auto it = uwb_conns_.find(ip);
        if (it != uwb_conns_.end() && it->second == c) uwb_conns_.erase(it);
      }
      close_socket_quietly(c);
      sb::Logger::error("[uwb] failed to create handler thread");
    }
  }
}

void SplitBackendServer::handle_control_client(SOCKET s){
  sb::Logger::info("[control] client connected");
  {
    // Serialize the initial handshake and snapshot with the shared control-event
    // sender so a newly connected CLI client does not receive interleaved frames.
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    simple_json::Value evt = simple_json::object();
    evt["kind"] = "event"; evt["event"] = "backend_ready";
    send_json(s, evt);
  }

  const bool cliStyleClient = socket_has_pending_read(s, 80);
  if (!cliStyleClient) {
    // 给 UI 一点初始化时间（如建立信号/槽、视图组件就绪），再补发缓存与快照。
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    {
      std::lock_guard<std::mutex> lk(ctrl_mtx_);
      try{ flush_event_cache(s); }catch(...){ }
      try{ send_initial_snapshot(s); }catch(...){ }
    }
    try{ publish_device_stats(); }catch(...){ }
    try{ publish_sd_upload_stats(); }catch(...){ }
  } else {
    sb::Logger::info("[control] immediate request detected, skip initial backlog replay");
  }

  while(!stopping_.load()){
    simple_json::Value req;
    if (!recv_json(s, req)) break;
    try{
      auto id = req["id"].as_string();
      auto action = req["action"].as_string();
      if(action=="set_project_scope"){set_project_scope(s,id,req["params"]);continue;}
      bool reject=false;
      {
        std::lock_guard<std::mutex> guard(map_mtx_);
        if(action!="hello" && action!="delivery_ack" && action!="list_devices" && action!="status_snapshot" && action!="get_uwb_range_logging" && action!="query_sensor_battery") {
          if((!scope_id_.empty() || req.contains("scope_epoch")) && (!req.contains("scope_epoch") || req["scope_epoch"].as_string()!=scope_epoch_))reject=true;
          if (!scope_id_.empty() && (action=="ota_start" || action=="ota_sd_flash")) {
            const auto& p = req["params"];
            OtaSession target;
            target.projectEpoch = scope_epoch_;
            if (p.contains("target_identity") && p["target_identity"].is_string())
              target.targetIdentity = p["target_identity"].as_string();
            if (!p.contains("ip") || !p["ip"].is_string() || !ota_target_locked(p["ip"].as_string(), target)) reject=true;
          } else if(!scope_id_.empty() && action!="uwb_v2" && action!="send_raw" && action!="send_sensor_at_command" && action!="set_uwb_calibration_mode" && action!="apply_distance_profile" && action!="uwb_calibration_update" && action!="set_options" && action!="set_uwb_range_logging" && action!="log_tunnel_decision")reject=true;
          if(action=="log_tunnel_decision"){
            const auto& p=req["params"];
            if(!p.contains("project_id") || !p["project_id"].is_string() || p["project_id"].as_string()!=scope_id_)reject=true;
            if(!scope_id_.empty() && p.contains("target") &&
               (!p["target"].is_string() || !scope_members_.count(p["target"].as_string())))reject=true;
          }
          if(!scope_id_.empty() && action=="uwb_calibration_update"){
            const auto& params=req["params"];
            if(!params.contains("uuid6") || !params.contains("source_uuid6") || !scope_member_locked({},std::strtoul(params["uuid6"].as_string().c_str(),nullptr,16)) || !scope_member_locked({},std::strtoul(params["source_uuid6"].as_string().c_str(),nullptr,16)))reject=true;
          }
        }
      }
      if(reject){auto r=simple_json::object();r["kind"]="response";r["id"]=id;r["status"]="error";r["error"]=simple_json::object();r["error"]["message"]="project scope denied";std::lock_guard<std::mutex> lk(ctrl_mtx_);send_json(s,r);continue;}
      if (action=="log_tunnel_decision") {
        static const std::set<std::string> events{"network_start","network_result","network_cancelled","network_applied","section_changed","section_rejected","side_review",
            "wall_constraint","section_candidate","section_no_fix","anchor_confirmed","anchor_cancelled","position_expired","position_online"};
        const auto& p=req["params"];
        const auto line=simple_json::dump(p);
        const bool valid=p.contains("event") && p["event"].is_string() && events.count(p["event"].as_string()) &&
            p.contains("time") && p["time"].is_string() && p.contains("section") && p["section"].is_string() &&
            line.size()<=65536;
        if(valid) sb::Logger::info("[TUNNEL_POSITION] "+line, true);
        auto response=simple_json::object();
        response["kind"]="response"; response["id"]=id; response["status"]=valid?"ok":"error";
        if(!valid) response["error"]["message"]="invalid tunnel decision record";
        std::lock_guard<std::mutex> lk(ctrl_mtx_);
        send_json(s,response);
      }
      else if (action=="delivery_ack") {
        const auto& params = req["params"];
        const std::string deliveryId = params.contains("delivery_id") && params["delivery_id"].is_string()
          ? params["delivery_id"].as_string() : std::string();
        const std::string hop = params.contains("hop") && params["hop"].is_string()
          ? params["hop"].as_string() : std::string("backend_to_receiver");
        sb::Logger::info("[delivery ACK] receiver confirmed OK, hop=" + hop + " delivery_id=" + deliveryId);
        simple_json::Value resp = simple_json::object();
        resp["kind"] = "response"; resp["id"] = id; resp["status"] = "ok";
        resp["result"] = simple_json::object(); resp["result"]["delivery_id"] = deliveryId;
        resp["result"]["acknowledged"] = true;
        std::lock_guard<std::mutex> lk(ctrl_mtx_);
        send_json(s, resp);
      }
      else if (action=="hello")        { act_hello(id); }
      else if (action=="list_devices") { act_list_devices(id); }
      else if (action=="status_snapshot") { act_status_snapshot(id); }
      else if (action=="control_sensor_collection") { act_control_sensor_collection(id, req["params"]); }
      else if (action=="get_sensor_collection_status") { act_get_sensor_collection_status(id, req["params"]); }
      else if (action=="query_sensor_battery") { act_query_sensor_battery(id, req["params"]); }
      else if (action=="send_sensor_at_command") { act_send_sensor_at_command(id, req["params"]); }
      else if (action=="send_sensor_config") { act_send_sensor_config(id, req["params"]); }
      else if (action=="set_sensor_trigger_mode") { act_set_sensor_trigger_mode(id, req["params"]); }
      else if (action=="set_sensor_uuid") { act_set_sensor_uuid(id, req["params"]); }
      else if (action=="send_raw")     { act_send_raw(id, req["params"]); }
      else if (action=="uwb_v2")       { resident_request(id,req); }
      else if (action=="broadcast_raw"){ act_broadcast_raw(id, req["params"]); }
      else if (action=="set_options")  { act_set_options(id, req["params"]); }
      else if (action=="ota_start")    { act_ota_start(id, req["params"]); }
      else if (action=="ota_sd_flash") { act_ota_sd_flash(id, req["params"]); }
      else if (action=="ota_start_broadcast")    { act_ota_start_broadcast(id, req["params"]); }
      else if (action=="ota_sd_flash_broadcast") { act_ota_sd_flash_broadcast(id, req["params"]); }
      else if (action=="finish_sd_upload_all") { act_finish_sd_upload_all(id, req["params"]); }
      else if (action=="sd_upload_start") { act_sd_upload_start(id, req["params"]); }
      else if (action=="sd_upload_cancel") { act_sd_upload_cancel(id, req["params"]); }
      else if (action=="udp_brod")     { act_udp_brod(id); }
      else if (action=="send_uwb_host_config") { act_send_uwb_host_config(id, req["params"]); }
      else if (action=="set_uwb_calibration_mode") { act_set_uwb_calibration_mode(id, req["params"]); }
      else if (action=="set_uwb_range_logging") { act_set_uwb_range_logging(id, req["params"]); }
      else if (action=="get_uwb_range_logging") { act_get_uwb_range_logging(id, req["params"]); }
      else if (action=="apply_distance_profile") { apply_distance_profile(s,id,req); }
      else if (action=="uwb_calibration_update") { act_uwb_calibration_update(id, req["params"]); }
      else if (action=="save_data")     { act_save_data(id, req["params"]); }
      else if (action=="adjust_mode_start") { act_adjust_mode_start(id, req["params"]); }
      else if (action=="adjust_mode_stop")  { act_adjust_mode_stop(id, req["params"]); }
      else {
        simple_json::Value resp = simple_json::object();
        resp["kind"]="response"; resp["id"]=id; resp["status"]="error";
        simple_json::Value err = simple_json::object(); err["code"]="unknown_action"; err["message"]=action; resp["error"]=err;
        std::lock_guard<std::mutex> lk(ctrl_mtx_);
        send_json(s, resp);
      }
    }catch(const std::exception& e){ sb::Logger::exception("[control] request handling", e); break; }
    catch(...){ sb::Logger::error("[control] request handling unknown exception"); break; }
  }
  sb::Logger::info("[control] client disconnected");
  {
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    if (ctrl_client_!=INVALID_SOCKET && ctrl_client_==s) ctrl_client_=INVALID_SOCKET;
  }
  ui_raw_sensor_bytes_enabled_.store(false, std::memory_order_relaxed);
  ui_wave_samples_enabled_.store(true, std::memory_order_relaxed);
  sensor_dat_frame_stream_enabled_.store(false, std::memory_order_relaxed);
  { std::lock_guard<std::mutex> lock(map_mtx_); resident_reset_locked(); }
  clear_uwb_calibration_mode("[UWB_CAL] UI control disconnected; backend auto exited calibration sampling mode");
#ifdef _WIN32
  closesocket(s);
#else
  ::close(s);
#endif
}

void SplitBackendServer::mark_slpc_disconnected(const std::string& ip, uint64_t session_id) {
  bool marked = false;
  {
    std::lock_guard<std::mutex> lk(slpc_mtx_);
    auto it = slpc_pending_.find(ip);
    if (it != slpc_pending_.end() && it->second.active
        && (it->second.session_id == 0u || it->second.session_id == session_id)) {
      it->second.disconnected = true;
      it->second.done = true;
      it->second.success = false;
      it->second.reply_state = "disconnected";
      marked = true;
    }
  }
  if (marked) {
    sb::Logger::warn("[SLPC] sensor disconnected before confirmation ip=" + ip
                     + " session=" + std::to_string(session_id));
    slpc_cv_.notify_all();
  }
}

void SplitBackendServer::handle_sensors_client(SOCKET s, const std::string& ip, uint64_t sessionId){
  // Enable only the operating-system TCP liveness mechanism.  Do not restore
  // the application's HRT/ALE heartbeat packet or receive-side heartbeat
  // timeout logic.
  if (!enable_tcp_keepalive(s, keepalive_idle_sec_.load(),
                            keepalive_interval_sec_.load(), keepalive_probes_.load())) {
    sb::Logger::warn(std::string("[sensors] TCP keepalive setup failed for ") + ip);
  }
  // Keep the per-connection kernel buffer bounded. A fixed 4 MiB window costs
  // hundreds of MiB at 100 sensors; the sharded parser queue already absorbs
  // short simultaneous bursts at application level.
  const size_t configuredReceiveBuffer = std::clamp<size_t>(
      cfg_.sensor_receive_buffer_bytes, 64u * 1024u, 4u * 1024u * 1024u);
  int receiveBufferBytes = static_cast<int>(configuredReceiveBuffer);
  ::setsockopt(s, SOL_SOCKET, SO_RCVBUF,
               reinterpret_cast<const char*>(&receiveBufferBytes),
               static_cast<int>(sizeof(receiveBufferBytes)));
  std::unique_lock<std::mutex> lifecycle(sensor_lifecycle_mutex(ip));
  if (current_sensor_session(ip) != sessionId) {
    close_socket_quietly(s);
    return;
  }
  abort_sd_upload_on_reconnect(ip, sessionId);
  // No receive timeout is installed: an idle device remains connected until
  // the socket itself reports a real close/error.  Business sends still have
  // a bounded timeout so a blocked outbound command cannot stall forever.
  /*
  // Disabled device-heartbeat receive timeout setup:
  const int heartbeatReceiveTimeoutMs = std::clamp(receive_timeout_ms_.load(), 100, 1000);
#ifdef _WIN32
  DWORD rcvTimeoutMs = static_cast<DWORD>(heartbeatReceiveTimeoutMs); ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeoutMs, sizeof(rcvTimeoutMs));
#else
  const int receiveTimeoutMs = heartbeatReceiveTimeoutMs;
  struct timeval tv; tv.tv_sec = receiveTimeoutMs / 1000; tv.tv_usec = (receiveTimeoutMs % 1000) * 1000; ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
  */
#ifdef _WIN32
  DWORD sndTimeoutMs = 3000; ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sndTimeoutMs, sizeof(sndTimeoutMs));
#else
  struct timeval sndTv; sndTv.tv_sec = 3; sndTv.tv_usec = 0; ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &sndTv, sizeof(sndTv));
#endif
  sb::Logger::info(std::string("[sensors] device connected: ")+device_label(ip)+" (count="+std::to_string(current_sensors_count())+")");
  if (is_sd_upload_active(ip)) {
    publish_sd_upload_log(ip, "CONNECT", "sensor TCP connection established during SD upload");
  }
  // notify UI: sensors count changed (connected)
  try {
    simple_json::Value evt = simple_json::object();
    evt["kind"] = "event";
    evt["event"] = "sensors_count_changed";
    simple_json::Value data = simple_json::object();
    data["ip"] = ip;
    data["uuid"] = device_label(ip);
    data["state"] = "connected";
    data["session_id"] = std::to_string(sessionId);
    data["connection_session_id"] = static_cast<double>(sessionId);
    data["count"] = (int)current_sensors_count();
    evt["data"] = data;
    push_event(evt);
    if (should_publish_device_stats(ip, true)) publish_device_stats();
  } catch(...) { /* best-effort event push */ }

  // TCP 重连判定：若该 IP 曾记录过断开时间，且不在冷却期，则视为设备重启（基于 TCP 层重连），推送一次告警
  {
    bool shouldAlert = false;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      auto nowSteady = std::chrono::steady_clock::now();
      auto itCd = reboot_tcp_cooldown_until_.find(ip);
      bool inCooldown = (itCd != reboot_tcp_cooldown_until_.end()) && (nowSteady < itCd->second);
      // 是否存在断开记录（首次连接不会有断开记录）
      bool hadDisconnect = (last_tcp_disconnect_at_.find(ip) != last_tcp_disconnect_at_.end());
      if (hadDisconnect && !inCooldown){
        shouldAlert = true;
        // 取消冷却：每次断开后重连都上报告警
        reboot_tcp_cooldown_until_[ip] = nowSteady;
      }
    }
    if (shouldAlert){
#ifdef _WIN32
      std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_s(&tm_buf, &now_t);
#else
      std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_r(&now_t, &tm_buf);
#endif
      char ts[32]{}; std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
      // 读取已知的 UUID 后缀（如有）以便 UI 显示
      std::string u6;
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        auto it = sensors_meta_.find(ip);
        if (it != sensors_meta_.end()) u6 = it->second.uuidSuffix(6);
      }
      try{
        simple_json::Value ev = simple_json::object();
        ev["kind"] = "event"; ev["event"] = "cmd_error"; ev["data"] = simple_json::object();
        ev["data"]["ip"] = ip; ev["data"]["uuid_suffix"] = u6; ev["data"]["time"] = ts;
        ev["data"]["message"] = "设备重启（TCP重连）"; ev["data"]["raw_key"] = "REBOOT_TCP";
        push_event(ev);
      }catch(...){ }
    }
  }
    // 新会话重置 NTP 状态，确保重启后会补做 NTP
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      auto &meta = sensors_meta_[ip];
      meta.setNtpOk(false);
    }
  // Each connection has to identify itself, even when the IP has been seen before.
  clear_uuid_task(ip);
  const auto uuidRequest = uuidproto::build_request_at_eat();
  const bool uuidSent = send_all(s, uuidRequest.data(), uuidRequest.size());
  if (uuidSent) sb::Logger::info("[sensors] uuid request sent to " + ip);
  else sb::Logger::warn("[sensors] uuid request send failed to " + ip);
  if (auto_uuid_on_connect_enabled_.load()) schedule_uuid_task(ip, uuidSent);
  if (auto_ntp_after_uuid_enabled_.load()) {
    schedule_ntp_task(ip, ntp_initial_delay_ms_.load());
    sb::Logger::info(std::string("[sensors] ntp task scheduled for ") + ip);
  }
  lifecycle.unlock();
  // DAT2 frames routinely arrive in tens-of-kilobyte bursts.  Reading only
  // 2 KiB per syscall created excessive allocations and parser queue nodes.
  std::vector<uint8_t> buf(64u * 1024u);
  /*
  // Disabled device application heartbeat and inactivity detection:
  constexpr auto kHostHeartbeatPeriod = 5s;
  constexpr auto kHostInactivityTimeout = 15s;
  const auto connectedAt = std::chrono::steady_clock::now();
  auto lastDeviceActivity = connectedAt;
  auto nextHeartbeat = connectedAt + kHostHeartbeatPeriod;
  bool heartbeatSuppressed = is_sd_upload_active(ip);
  if (heartbeatSuppressed) {
    sb::Logger::info(std::string("[sensors] suppress heartbeat during SD upload -> ") + ip);
    publish_sd_upload_log(ip, "HEARTBEAT", "suppressed while SD upload is active");
  }
  const std::array<uint8_t, 3> heartbeat{{'H', 'R', 'T'}};
  const auto loopNow = std::chrono::steady_clock::now();
  const bool sdUploadActive = is_sd_upload_active(ip);
  if (sdUploadActive && !heartbeatSuppressed) {
    heartbeatSuppressed = true;
    sb::Logger::info(std::string("[sensors] suppress heartbeat during SD upload -> ") + ip);
    publish_sd_upload_log(ip, "HEARTBEAT", "suppressed while SD upload is active");
  } else if (!sdUploadActive && heartbeatSuppressed) {
    heartbeatSuppressed = false;
    lastDeviceActivity = loopNow;
    nextHeartbeat = loopNow + kHostHeartbeatPeriod;
    sb::Logger::info(std::string("[sensors] resume heartbeat after SD upload -> ") + ip);
    publish_sd_upload_log(ip, "HEARTBEAT", "resumed after SD upload session closed");
  }
  if (!heartbeatSuppressed && loopNow >= nextHeartbeat) {
    if (!send_all(s, heartbeat.data(), heartbeat.size())) {
      sb::Logger::warn(std::string("[sensors] heartbeat HRT send failed for ") + ip);
      publish_sd_upload_log(ip, "HEARTBEAT_ERROR", "HRT send failed", 0, 0, true);
      break;
    }
    do {
      nextHeartbeat += kHostHeartbeatPeriod;
    } while (nextHeartbeat <= loopNow);
  }
  // The old receive-side timeout/ALE filtering was also part of the disabled
  // device heartbeat path and is intentionally retained only as a comment:
#ifdef _WIN32
  int n = ::recv(s, (char*)buf.data(), (int)buf.size(), 0);
  if (n<=0){
    const int err = WSAGetLastError();
    if (err==WSAETIMEDOUT) {
      if (!heartbeatSuppressed &&
          std::chrono::steady_clock::now() - lastDeviceActivity >= kHostInactivityTimeout) {
        sb::Logger::warn(std::string("[sensors] heartbeat inactivity timeout for ") + ip);
        break;
      }
      continue;
    }
    break;
  }
#else
  int n = (int)::recv(s, buf.data(), buf.size(), 0);
  if (n<=0){
    if (errno==EAGAIN || errno==EWOULDBLOCK) {
      if (!heartbeatSuppressed &&
          std::chrono::steady_clock::now() - lastDeviceActivity >= kHostInactivityTimeout) {
        sb::Logger::warn(std::string("[sensors] heartbeat inactivity timeout for ") + ip);
        break;
      }
      continue;
    }
    break;
  }
#endif
  lastDeviceActivity = std::chrono::steady_clock::now();
  if (n == 3 && buf[0] == 'A' && buf[1] == 'L' && buf[2] == 'E') continue;
  */
  while(!stopping_.load()){
#ifdef _WIN32
    int n = ::recv(s, (char*)buf.data(), (int)buf.size(), 0);
    if (n<=0){
      // No heartbeat/inactivity timeout: only a real socket close/error ends
      // this device session.
      break;
    }
#else
    int n = (int)::recv(s, buf.data(), buf.size(), 0);
    if (n<=0){
      // No heartbeat/inactivity timeout: only a real socket close/error ends
      // this device session.
      break;
    }
#endif
    if (!enqueue_sensor_rx(ip, sessionId, buf.data(), (size_t)n)) {
      if (stopping_.load()) break;
      sb::Logger::warn(std::string("[sensors] rx enqueue failed for ") + ip);
      if (is_sd_upload_active(ip)) {
        publish_sd_upload_log(ip, "RX_ERROR", "sensor parser queue rejected received bytes", 0, 0, true);
      }
      break;
    }
  }
  lifecycle.lock();
  const bool sdUploadActiveAtDisconnect = is_sd_upload_active(ip);
  bool ownsConnection = false;
  size_t cnt_after = 0;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto it = sensors_conns_.find(ip);
    ownsConnection = it != sensors_conns_.end() && it->second == s && current_sensor_session(ip) == sessionId;
    if (ownsConnection) {
      sensors_conns_.erase(it);
      last_tcp_disconnect_at_[ip] = std::chrono::system_clock::now();
    }
    cnt_after = sensors_conns_.size();
  }
  // A SLPC request that loses its TCP connection before the device reply is
  // deliberately reported as unknown; the hardware may already have saved
  // the configuration and must not be retriggered solely because it slept.
  mark_slpc_disconnected(ip, sessionId);
  // Notify the UI immediately after the socket leaves the active connection
  // map.  SD stream cleanup and durable diagnostics may perform disk I/O and
  // must not delay the visible disconnected state.
  if (ownsConnection) try {
    simple_json::Value evt = simple_json::object();
    evt["kind"] = "event";
    evt["event"] = "sensors_count_changed";
    simple_json::Value data = simple_json::object();
    data["ip"] = ip;
    data["uuid"] = device_label(ip);
    data["state"] = "disconnected";
    data["session_id"] = std::to_string(sessionId);
    data["connection_session_id"] = static_cast<double>(sessionId);
    data["count"] = static_cast<double>(cnt_after);
    evt["data"] = data;
    push_event(evt);
  } catch (...) { /* best-effort UI notification */ }
  // Keep already queued bytes alive until the parser worker consumes them.
  // If no old chunks remain, its session-local partial buffer can be released.
  bool queuedOldRx = false;
  if (!sensor_parser_shards_.empty()) {
    size_t shardIndex = 0;
    {
      std::lock_guard<std::mutex> lk(sensors_session_mtx_);
      auto itShard = sensor_parser_shard_by_ip_.find(ip);
      if (itShard != sensor_parser_shard_by_ip_.end()) shardIndex = itShard->second % sensor_parser_shards_.size();
    }
    auto& shard = sensor_parser_shards_[shardIndex];
    std::lock_guard<std::mutex> lk(shard.mtx);
    for (const auto& pending : shard.queue) {
      if (pending.ip == ip && pending.session_id == sessionId) {
        queuedOldRx = true;
        break;
      }
    }
  }
  if (!queuedOldRx) {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto itBuf = sensors_rxbufs_.find(ip);
    if (itBuf != sensors_rxbufs_.end()) {
      itBuf->second.erase(sessionId);
      if (itBuf->second.empty()) sensors_rxbufs_.erase(itBuf);
    }
  }
  if (!ownsConnection) {
    close_socket_quietly(s);
    return;
  }
  {
    std::lock_guard<std::mutex> lk(ota_mtx_);
    auto it = ota_sessions_.find(ip);
    if (it != ota_sessions_.end() && it->second.connectionId == sessionId) ota_sessions_.erase(it);
  }
  {
    const auto sdIoMutex = sd_io_mutex_for(ip);
    std::unique_lock<std::mutex> sdIoLock(*sdIoMutex);
    std::ofstream* oldStream = nullptr;
    {
      std::lock_guard<std::mutex> lk(sd_mtx_);
      auto itSd = sd_sessions_.find(ip);
      if (itSd != sd_sessions_.end() && itSd->second.connection_session_id == sessionId) {
        if (itSd->second.stream.is_open()) oldStream = &itSd->second.stream;
      }
    }
    if (oldStream) { oldStream->flush(); oldStream->close(); }
    {
      std::lock_guard<std::mutex> lk(sd_mtx_);
      auto itSd = sd_sessions_.find(ip);
      if (itSd != sd_sessions_.end() && itSd->second.connection_session_id == sessionId) {
        itSd->second.connection_session_id = 0;
      }
    }
  }
  if (sdUploadActiveAtDisconnect) {
    publish_sd_upload_log(ip, "DISCONNECT",
                          "sensor TCP connection closed while SD upload was active "
                            + sd_upload_session_snapshot(ip), 0, 0, true);
  }
  sb::Logger::info(std::string("[sensors] device disconnected: ")+device_label(ip)+" (count="+std::to_string(cnt_after)+")");
  // clear any pending tasks for this ip
  {
    std::lock_guard<std::mutex> lk(tasks_mtx_);
    uuid_tasks_.erase(ip); ntp_tasks_.erase(ip);
  }
  // Publish the UUID-addressable offline event after the immediate TCP state
  // notification so cloud_gateway and WebServer can also mark this sensor
  // offline without delaying the local UI.
  try {
    std::string uuidFull;
    std::string uuidSuffix;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      const auto metaIt = sensors_meta_.find(ip);
      if (metaIt != sensors_meta_.end()) {
        uuidFull = metaIt->second.uuidFull();
        uuidSuffix = metaIt->second.uuidSuffix(6);
      }
    }
    if (!uuidFull.empty() || !uuidSuffix.empty()) {
      simple_json::Value offline = simple_json::object();
      offline["kind"] = "event";
      offline["event"] = "sensor_offline";
      offline["data"] = simple_json::object();
      offline["data"]["ip"] = ip;
      tag_sensor_session(offline["data"], sessionId);
      offline["data"]["uuid_full"] = uuidFull;
      offline["data"]["uuid_suffix"] = uuidSuffix;
      const std::string uuidDisplay = uuidproto::decode_display_text(uuidFull);
      if (!uuidDisplay.empty()) offline["data"]["uuid_display"] = uuidDisplay;
      offline["data"]["reason"] = "tcp_disconnected";
      push_event(offline);
    }
    if (should_publish_device_stats(ip, true)) publish_device_stats();
  } catch(...) { /* best-effort event push */ }
#ifdef _WIN32
  closesocket(s);
#else
  ::close(s);
#endif
}

bool SplitBackendServer::should_publish_device_stats(const std::string& ip, bool force){
  (void)ip;
  (void)force;
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lk(device_stats_pub_mtx_);
  if (device_stats_last_pub_at_.time_since_epoch().count() != 0 &&
      now - device_stats_last_pub_at_ < std::chrono::milliseconds(250)) {
    return false;
  }
  device_stats_last_pub_at_ = now;
  return true;
}

void SplitBackendServer::publish_device_stats(){
  simple_json::Value evt = simple_json::object();
  evt["kind"] = "event";
  evt["event"] = "device_stats";
  simple_json::Value data = simple_json::object();
  simple_json::Value arr = simple_json::array();
  std::vector<std::string> ips;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    for (const auto &kv : sensors_conns_){
      const std::string &ip = kv.first;
      ips.push_back(ip);
      auto it = sensors_meta_.find(ip);
      simple_json::Value e = simple_json::object();
      e["ip"] = ip;
      if (it != sensors_meta_.end()){
        const SensorInfo &m = it->second;
        std::string uuid6 = m.uuidSuffix(6);
        if (!uuid6.empty()) e["uuid_suffix"] = uuid6;
        if (m.hasUuid()) {
          e["uuid_full"] = m.uuidFull();
          e["uuid_display"] = uuid_display_text_from_full_hex(m.uuidFull());
        }
        e["connected_at"] = iso_time(m.connectedAt());
        e["duration_sec"] = m.connectedSeconds();
        e["dat_packets"] = (double)m.datFrames();
        e["rx_bytes"] = (double)m.rxBytes();
      } else {
        e["connected_at"] = "";
        e["duration_sec"] = 0.0;
        e["dat_packets"] = 0.0;
        e["rx_bytes"] = 0.0;
      }
      arr.as_array().push_back(e);
    }
  }
  data["devices"] = arr;
  evt["data"] = data;
  push_event(evt);
}

void SplitBackendServer::publish_sd_upload_stats(bool force){
  // This event contains the complete state of every SD session.  The upload
  // parser can receive packets much faster than the UI can repaint a table,
  // so only allow one snapshot per 100 ms unless a state transition explicitly
  // asks for an immediate refresh.
  if (!force) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> publishLock(sd_stats_publish_mtx_);
    if (sd_stats_last_published_at_.time_since_epoch().count() != 0
        && now - sd_stats_last_published_at_ < std::chrono::milliseconds(100)) {
      return;
    }
    sd_stats_last_published_at_ = now;
  } else {
    std::lock_guard<std::mutex> publishLock(sd_stats_publish_mtx_);
    sd_stats_last_published_at_ = std::chrono::steady_clock::now();
  }
  simple_json::Value evt = simple_json::object();
  evt["kind"] = "event";
  evt["event"] = "sd_upload_stats";
  simple_json::Value data = simple_json::object();
  simple_json::Value arr = simple_json::array();
  {
    std::lock_guard<std::mutex> lk(sd_mtx_);
    for (const auto &kv : sd_sessions_) {
      const std::string &ip = kv.first; const SdUploadSession &s = kv.second;
      simple_json::Value e = simple_json::object();
      e["ip"] = ip;
      e["uuid_suffix"] = s.uuid6;
      e["path"] = s.path;
      e["packets"] = (double)(s.manifest_mode ? s.manifest_received_packets : s.packets);
      e["bytes"] = (double)(s.manifest_mode ? s.manifest_received_bytes : s.bytes);
      e["write_failures"] = (double)s.write_failures;
      e["status"] = s.finished ? std::string("finished") : (s.active ? std::string("transferring") : (s.pending ? std::string("pending") : std::string("idle")));
      e["protocol"] = s.manifest_mode ? std::string("manifest_v1") : std::string("legacy");
      e["transfer_id"] = (double)s.transfer_id;
      e["packet_count"] = (double)(s.manifest_mode ? s.manifest_packet_count : s.packets);
      e["total_bytes"] = (double)(s.manifest_mode ? s.manifest_total_bytes : s.bytes);
      e["received_packets"] = (double)(s.manifest_mode ? s.manifest_received_packets : s.packets);
      e["received_bytes"] = (double)(s.manifest_mode ? s.manifest_received_bytes : s.bytes);
      e["missing_packets"] = (double)(s.manifest_mode && s.manifest_packet_count >= s.manifest_received_packets
          ? s.manifest_packet_count - s.manifest_received_packets : 0);
      e["crc_errors"] = (double)s.manifest_crc_errors;
      e["duplicates"] = (double)s.manifest_duplicates;
      arr.as_array().push_back(e);
    }
  }
  data["devices"] = arr;
  // 兼容 UI 读取 entries 字段
  data["entries"] = arr;
  evt["data"] = data;
  push_event(evt);
}

void SplitBackendServer::publish_sd_upload_log(const std::string& ip,
                                               const std::string& phase,
                                               const std::string& text,
                                               uint32_t transfer_id,
                                               uint32_t sequence,
                                               bool error){
  try {
    std::ostringstream line;
    if (phase == "TIMEOUT") {
      const std::string displayDevice = device_label(ip);
      line << "[设备连接超时]";
      if (!ip.empty()) {
        line << " UUID流水号="
             << ((displayDevice.empty() || displayDevice == ip) ? "未获取" : displayDevice);
      }
    } else {
      line << "[SD][" << phase << "]";
      if (!ip.empty()) line << " ip=" << ip;
    }
    if (transfer_id != 0) {
      line << " transfer_id=0x" << std::uppercase << std::hex
           << std::setw(8) << std::setfill('0') << transfer_id
           << std::setfill(' ') << std::dec;
    }
    if (sequence != 0) line << " seq=" << sequence;
    if (!text.empty()) line << " | " << text;
    const std::string output = line.str();
    if (error) sb::Logger::error(output);
    else sb::Logger::info(output);

    simple_json::Value event = simple_json::object();
    event["kind"] = "event";
    event["event"] = "sd_upload_log";
    event["data"] = simple_json::object();
    event["data"]["ip"] = ip;
    event["data"]["phase"] = phase;
    event["data"]["text"] = output;
    if (transfer_id != 0) event["data"]["transfer_id"] = static_cast<double>(transfer_id);
    if (sequence != 0) event["data"]["sequence"] = static_cast<double>(sequence);
    event["data"]["severity"] = error ? "error" : "info";
    push_event(event);
  } catch (...) {
    sb::Logger::error("[SD][LOG] failed to publish SD upload diagnostic");
  }
}

static std::string sd_path_state_for_log(const std::string& path){
  if (path.empty()) return "path=<empty> exists=0";
  std::error_code ec;
  const std::filesystem::path file(path);
  const bool exists = std::filesystem::exists(file, ec);
  if (ec) {
    return "path=" + path + " exists=? stat_error=" + ec.message();
  }
  if (!exists) return "path=" + path + " exists=0";
  const bool regular = std::filesystem::is_regular_file(file, ec);
  if (ec) {
    return "path=" + path + " exists=1 regular=? stat_error=" + ec.message();
  }
  if (!regular) return "path=" + path + " exists=1 regular=0";
  const uintmax_t size = std::filesystem::file_size(file, ec);
  if (ec) {
    return "path=" + path + " exists=1 regular=1 size=? stat_error=" + ec.message();
  }
  return "path=" + path + " exists=1 regular=1 size=" + std::to_string(size);
}

std::string SplitBackendServer::sd_upload_session_snapshot(const std::string& ip){
  bool found = false;
  bool pending = false;
  bool active = false;
  bool finished = false;
  bool manifestMode = false;
  bool streamOpen = false;
  uint32_t transferId = 0;
  uint32_t packetCount = 0;
  uint64_t totalBytes = 0;
  uint64_t receivedPackets = 0;
  uint64_t receivedBytes = 0;
  uint64_t writeFailures = 0;
  uint32_t roundId = 0;
  uint64_t crcErrors = 0;
  uint64_t duplicates = 0;
  uint64_t connectionSessionId = 0;
  bool replayed = false;
  bool localFinalized = false;
  std::string uuid6;
  std::string tempPath;
  std::string finalPath;
  {
    std::lock_guard<std::mutex> lk(sd_mtx_);
    const auto it = sd_sessions_.find(ip);
    if (it != sd_sessions_.end()) {
      found = true;
      const auto& s = it->second;
      pending = s.pending;
      active = s.active;
      finished = s.finished;
      manifestMode = s.manifest_mode;
      streamOpen = s.manifest_stream.is_open();
      transferId = s.transfer_id;
      packetCount = s.manifest_packet_count;
      totalBytes = s.manifest_total_bytes;
      receivedPackets = s.manifest_received_packets;
      receivedBytes = s.manifest_received_bytes;
      writeFailures = s.write_failures;
      roundId = s.manifest_round_id;
      crcErrors = s.manifest_crc_errors;
      duplicates = s.manifest_duplicates;
      connectionSessionId = s.connection_session_id;
      replayed = s.manifest_replayed;
      localFinalized = s.manifest_local_finalized;
      uuid6 = s.uuid6;
      tempPath = s.manifest_temp_path;
      finalPath = s.manifest_final_path;
    }
  }
  if (!found) return "session=none";

  std::ostringstream out;
  out << "session=found pending=" << (pending ? 1 : 0)
      << " active=" << (active ? 1 : 0)
      << " finished=" << (finished ? 1 : 0)
      << " manifest_mode=" << (manifestMode ? 1 : 0)
      << " stream_open=" << (streamOpen ? 1 : 0)
      << " uuid6=" << (uuid6.empty() ? "<empty>" : uuid6)
      << " transfer_id=0x" << std::uppercase << std::hex << std::setw(8)
      << std::setfill('0') << transferId << std::setfill(' ') << std::dec
      << " received=" << receivedPackets << "/" << packetCount
      << " received_bytes=" << receivedBytes << "/" << totalBytes
      << " write_failures=" << writeFailures
      << " round=" << roundId
      << " crc_errors=" << crcErrors
      << " duplicates=" << duplicates
      << " replayed=" << (replayed ? 1 : 0)
      << " local_finalized=" << (localFinalized ? 1 : 0)
      << " connection_session_id=" << connectionSessionId
      << " temp_state={" << sd_path_state_for_log(tempPath) << "}"
      << " final_state={" << sd_path_state_for_log(finalPath) << "}";
  return out.str();
}

static std::string recovery_current_ymd(){
  std::time_t now_t = std::time(nullptr);
  std::tm tm_buf{};
#ifdef _WIN32
  localtime_s(&tm_buf, &now_t);
#else
  localtime_r(&now_t, &tm_buf);
#endif
  char value[16]{};
  std::strftime(value, sizeof(value), "%Y%m%d", &tm_buf);
  return std::string(value);
}

static std::string recovery_dat_ymd(const std::vector<uint8_t>& frame){
  const DatFrameLayout layout = inspect_dat_frame(frame);
  if (!layout.valid) return recovery_current_ymd();
  const uint64_t timestampUs = dat_effective_timestamp_us(layout);
  constexpr uint64_t kMinTimestampUs = 946684800ULL * 1000000ULL;  // 2000-01-01
  constexpr uint64_t kMaxTimestampUs = 4102444800ULL * 1000000ULL; // 2100-01-01
  if (timestampUs < kMinTimestampUs || timestampUs > kMaxTimestampUs) {
    return recovery_current_ymd();
  }
  const std::time_t seconds = static_cast<std::time_t>(timestampUs / 1000000ULL);
  std::tm tm_buf{};
#ifdef _WIN32
  localtime_s(&tm_buf, &seconds);
#else
  localtime_r(&seconds, &tm_buf);
#endif
  char value[16]{};
  if (std::strftime(value, sizeof(value), "%Y%m%d", &tm_buf) == 0) {
    return recovery_current_ymd();
  }
  return std::string(value);
}

static std::string recovery_dat_uuid6(const std::vector<uint8_t>& frame,
                                      const DatFrameLayout& layout){
  if (!layout.valid || layout.uuid_offset + 32u > frame.size()) return {};
  std::ostringstream hex;
  hex << std::uppercase << std::hex << std::setfill('0');
  for (size_t i = 0; i < 32u; ++i) {
    hex << std::setw(2) << static_cast<int>(frame[layout.uuid_offset + i]);
  }
  const std::string fullHex = hex.str();
  const std::string display = uuidproto::decode_display_text(fullHex);
  const std::string displaySuffix = uuidproto::extract_suffix6_from_display_text(display);
  if (!displaySuffix.empty() && displaySuffix != "000000") return displaySuffix;
  return fullHex.size() >= 6u ? fullHex.substr(fullHex.size() - 6u) : std::string();
}

// Extract one complete DAT frame from a raw cache stream.  Manifest cache
// files can be sparse after an interrupted transfer, so the scanner skips
// zero-filled/malformed gaps and keeps every complete frame it can recover.
static bool recovery_next_dat_frame(std::vector<uint8_t>& buffer,
                                    std::vector<uint8_t>* frame){
  if (!frame) return false;
  frame->clear();
  constexpr uint32_t kMaxDatFrameBytes = 4u * 1024u * 1024u;
  for (;;) {
    size_t head = std::string::npos;
    for (size_t i = 0; i + 2u < buffer.size(); ++i) {
      if (buffer[i] == 'D' && buffer[i + 1u] == 'A' && buffer[i + 2u] == 'T') {
        head = i;
        break;
      }
    }
    if (head == std::string::npos) {
      if (buffer.size() > 2u) buffer.erase(buffer.begin(), buffer.end() - 2);
      return false;
    }
    if (head > 0u) buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(head));
    if (buffer.size() < 59u) return false;

    const uint32_t size1 = dat_le32_at(buffer, 35u);
    const uint32_t size2 = buffer.size() >= 80u ? dat_le32_at(buffer, 36u) : 0u;
    bool hasIncompleteCandidate = false;
    size_t bestSize = 0u;
    DatFrameLayout bestLayout{};
    const std::array<uint32_t, 2> candidates{{size1, size2}};
    for (const uint32_t candidate : candidates) {
      if (candidate < 59u || candidate > kMaxDatFrameBytes) continue;
      if (candidate > buffer.size()) {
        hasIncompleteCandidate = true;
        continue;
      }
      std::vector<uint8_t> candidateFrame(
          buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(candidate));
      const DatFrameLayout layout = inspect_dat_frame(candidateFrame);
      if (!layout.valid || layout.size_field_value != candidate) continue;
      if (bestSize == 0u || (layout.is_flag2 && !bestLayout.is_flag2)) {
        bestSize = candidate;
        bestLayout = layout;
      }
    }
    if (bestSize != 0u) {
      frame->assign(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(bestSize));
      buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(bestSize));
      return true;
    }
    if (hasIncompleteCandidate) return false;
    buffer.erase(buffer.begin());
  }
}

static bool recovery_append_dat_frame(
    const std::vector<uint8_t>& frame,
    const std::string& fallbackUuid6,
    std::map<std::string, std::ofstream>* outputs){
  if (!outputs || frame.empty()) return false;
  const DatFrameLayout layout = inspect_dat_frame(frame);
  if (!layout.valid) return false;
  std::string uuid6 = recovery_dat_uuid6(frame, layout);
  if (uuid6.empty() || uuid6 == "000000") uuid6 = fallbackUuid6;
  if (uuid6.empty()) uuid6 = "000000";
  const std::string ymd = recovery_dat_ymd(frame);
  const std::filesystem::path dateDir = std::filesystem::path("data") / ymd;
  std::error_code ec;
  std::filesystem::create_directories(dateDir, ec);
  if (ec) return false;
  const std::string outPath = (dateDir / (uuid6 + "_" + ymd + ".dat")).string();
  auto it = outputs->find(outPath);
  if (it == outputs->end()) {
    std::ofstream out(outPath, std::ios::binary | std::ios::app);
    if (!out.is_open()) return false;
    it = outputs->emplace(outPath, std::move(out)).first;
  }
  it->second.write(reinterpret_cast<const char*>(frame.data()),
                   static_cast<std::streamsize>(frame.size()));
  return it->second.good();
}

struct SdCacheRecoveryStats {
  size_t valid_frames{0};
  size_t written_frames{0};
  uint64_t written_bytes{0};
  bool read_failed{false};
  bool write_failed{false};
};

static SdCacheRecoveryStats recover_sd_cache_file(
    const std::filesystem::path& path,
    const std::string& fallbackUuid6,
    std::map<std::string, std::ofstream>* outputs){
  SdCacheRecoveryStats stats;
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    stats.read_failed = true;
    return stats;
  }
  std::vector<uint8_t> buffer;
  std::vector<uint8_t> chunk(256u * 1024u);
  for (;;) {
    input.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
    const std::streamsize got = input.gcount();
    if (got > 0) buffer.insert(buffer.end(), chunk.begin(), chunk.begin() + got);
    for (;;) {
      std::vector<uint8_t> frame;
      if (!recovery_next_dat_frame(buffer, &frame)) break;
      ++stats.valid_frames;
      if (recovery_append_dat_frame(frame, fallbackUuid6, outputs)) {
        ++stats.written_frames;
        stats.written_bytes += static_cast<uint64_t>(frame.size());
      } else {
        stats.write_failed = true;
      }
    }
    if (got <= 0) break;
  }
  if (input.bad()) stats.read_failed = true;
  return stats;
}

void SplitBackendServer::audit_sd_upload_temp_files(const std::string& reason){
  // Startup only reports leftovers.  Destructive recovery is restricted to
  // the explicit finish action, after all SD session streams have been closed.
  const bool cleanup = reason.rfind("after_finish_request=", 0) == 0;
  std::map<std::string, std::string> fallbackUuidByTemp;
  {
    std::lock_guard<std::mutex> lk(sd_mtx_);
    for (const auto& kv : sd_sessions_) {
      if (!kv.second.manifest_temp_path.empty()) {
        fallbackUuidByTemp[kv.second.manifest_temp_path] = kv.second.uuid6;
      }
    }
  }

  struct PendingFile {
    std::filesystem::path path;
    SdCacheRecoveryStats stats;
  };
  std::vector<PendingFile> pending;
  std::map<std::string, std::ofstream> outputs;
  size_t candidates = 0;
  size_t removed = 0;
  size_t kept = 0;
  size_t recoveredFrames = 0;
  uint64_t recoveredBytes = 0;

  const auto isApplicationCache = [](const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    return (name.rfind(".sdmanifest_", 0) == 0 && path.extension() == ".part")
        || (name.rfind(".upload_", 0) == 0 && path.extension() == ".flag");
  };
  const auto scanEntry = [&](const std::filesystem::directory_entry& entry) {
    std::error_code entryEc;
    if (!entry.is_regular_file(entryEc) || entryEc || !isApplicationCache(entry.path())) return;
    ++candidates;
    if (!cleanup) {
      publish_sd_upload_log("", "TEMP_SCAN",
                            "reason=" + reason + " action=report path=" + entry.path().string()
                              + " " + sd_path_state_for_log(entry.path().string()));
      return;
    }
    std::string fallbackUuid6;
    const auto fallback = fallbackUuidByTemp.find(entry.path().string());
    if (fallback != fallbackUuidByTemp.end()) fallbackUuid6 = fallback->second;
    PendingFile item;
    item.path = entry.path();
    item.stats = recover_sd_cache_file(item.path, fallbackUuid6, &outputs);
    recoveredFrames += item.stats.written_frames;
    recoveredBytes += item.stats.written_bytes;
    pending.emplace_back(std::move(item));
  };

  std::error_code dataEc;
  const std::filesystem::path dataRoot("data");
  if (std::filesystem::exists(dataRoot, dataEc)) {
    std::filesystem::recursive_directory_iterator it(dataRoot, dataEc), end;
    for (; it != end && !dataEc; it.increment(dataEc)) scanEntry(*it);
  }
  std::error_code markerEc;
  const std::filesystem::path markerRoot("SD_data");
  if (std::filesystem::exists(markerRoot, markerEc)) {
    std::filesystem::directory_iterator it(markerRoot, markerEc), end;
    for (; it != end && !markerEc; it.increment(markerEc)) scanEntry(*it);
  }

  bool outputsFlushed = true;
  if (cleanup) {
    for (auto& output : outputs) {
      output.second.flush();
      if (!output.second.good()) outputsFlushed = false;
    }
    for (const auto& item : pending) {
      const bool complete = !item.stats.read_failed && !item.stats.write_failed
          && (item.stats.valid_frames == 0u || outputsFlushed)
          && item.stats.written_frames == item.stats.valid_frames;
      if (!complete) {
        ++kept;
        publish_sd_upload_log("", "TEMP_RECOVER",
                              "action=keep path=" + item.path.string()
                                + " valid_frames=" + std::to_string(item.stats.valid_frames)
                                + " written_frames=" + std::to_string(item.stats.written_frames)
                                + " read_failed=" + std::to_string(item.stats.read_failed ? 1 : 0)
                                + " write_failed=" + std::to_string(item.stats.write_failed ? 1 : 0),
                              0, 0, true);
        continue;
      }
      std::error_code removeEc;
      std::filesystem::remove(item.path, removeEc);
      if (removeEc) {
        ++kept;
        publish_sd_upload_log("", "TEMP_RECOVER",
                              "action=keep_remove_failed path=" + item.path.string()
                                + " error=" + removeEc.message(), 0, 0, true);
      } else {
        ++removed;
        publish_sd_upload_log("", "TEMP_RECOVER",
                              "action=delete path=" + item.path.string()
                                + " valid_frames=" + std::to_string(item.stats.valid_frames)
                                + " written_frames=" + std::to_string(item.stats.written_frames)
                                + " bytes=" + std::to_string(item.stats.written_bytes));
      }
    }
  }

  const std::string eventName = cleanup ? "TEMP_RECOVER" : "TEMP_SCAN";
  std::ostringstream summary;
  summary << "reason=" << reason
          << " action=" << (cleanup ? "recover" : "report")
          << " candidates=" << candidates;
  if (cleanup) {
    summary << " removed=" << removed
            << " kept=" << kept
            << " recovered_frames=" << recoveredFrames
            << " recovered_bytes=" << recoveredBytes;
  }
  if (dataEc) summary << " data_scan_error=" << dataEc.message();
  if (markerEc) summary << " marker_scan_error=" << markerEc.message();
  publish_sd_upload_log("", eventName, summary.str(), 0, 0,
                        (dataEc || markerEc || !outputsFlushed));
}

void SplitBackendServer::recover_sd_upload_temp_files_for_device(
    const std::string& ip,
    const std::string& expected_temp_path,
    uint32_t expected_transfer_id,
    const std::string& reason){
  if (ip.empty()) return;

  // A write failure aborts only this device's SD session.  Serialize the
  // close/recovery with that device's parser and leave other uploads alone.
  const auto sdIoMutex = sd_io_mutex_for(ip);
  std::unique_lock<std::mutex> sdIoLock(*sdIoMutex);
  std::string tempPath;
  std::string uuid6;
  std::vector<std::string> fileMarkers;
  bool matched = false;
  {
    std::lock_guard<std::mutex> lk(sd_mtx_);
    auto it = sd_sessions_.find(ip);
    if (it == sd_sessions_.end()) return;
    auto& session = it->second;
    if (expected_transfer_id != 0 && session.transfer_id != expected_transfer_id) return;
    if (!expected_temp_path.empty() && session.manifest_temp_path != expected_temp_path) return;
    if (expected_temp_path.empty() && expected_transfer_id == 0
        && !(session.pending || session.active)) return;
    matched = true;
    tempPath = session.manifest_temp_path;
    if (tempPath.empty()) tempPath = expected_temp_path;
    uuid6 = session.uuid6;
    fileMarkers.assign(session.file_markers_written.begin(),
                       session.file_markers_written.end());
    if (session.manifest_stream.is_open()) {
      session.manifest_stream.flush();
      session.manifest_stream.close();
    }
    if (session.stream.is_open()) {
      session.stream.flush();
      session.stream.close();
    }
    session.pending = false;
    session.active = false;
    session.finished = true;
    session.connection_session_id = 0;
    session.manifest_mode = false;
    session.manifest_received_bitmap.clear();
    session.upload_marker_written = false;
    session.file_markers_written.clear();
  }
  sdIoLock.unlock();
  if (!matched) return;

  std::set<std::string> candidateNames;
  if (!tempPath.empty()) candidateNames.insert(tempPath);
  candidateNames.insert((std::filesystem::path("SD_data")
                         / (std::string(".upload_ip_") + ip + ".flag")).string());
  if (!uuid6.empty() && uuid6 != "000000") {
    candidateNames.insert((std::filesystem::path("SD_data")
                           / (std::string(".upload_uuid_") + uuid6 + ".flag")).string());
  }
  candidateNames.insert(fileMarkers.begin(), fileMarkers.end());

  struct PendingFile {
    std::filesystem::path path;
    SdCacheRecoveryStats stats;
  };
  std::vector<PendingFile> pending;
  std::map<std::string, std::ofstream> outputs;
  size_t candidates = 0;
  size_t removed = 0;
  size_t kept = 0;
  size_t recoveredFrames = 0;
  uint64_t recoveredBytes = 0;
  for (const auto& name : candidateNames) {
    if (name.empty()) continue;
    std::error_code ec;
    const std::filesystem::path path(name);
    if (!std::filesystem::is_regular_file(path, ec) || ec) continue;
    ++candidates;
    PendingFile item;
    item.path = path;
    item.stats = recover_sd_cache_file(path, uuid6, &outputs);
    recoveredFrames += item.stats.written_frames;
    recoveredBytes += item.stats.written_bytes;
    pending.emplace_back(std::move(item));
  }

  bool outputsFlushed = true;
  for (auto& output : outputs) {
    output.second.flush();
    if (!output.second.good()) outputsFlushed = false;
  }
  outputs.clear();
  for (const auto& item : pending) {
    const bool complete = !item.stats.read_failed && !item.stats.write_failed
        && (item.stats.valid_frames == 0u || outputsFlushed)
        && item.stats.written_frames == item.stats.valid_frames;
    if (!complete) {
      ++kept;
      continue;
    }
    std::error_code ec;
    std::filesystem::remove(item.path, ec);
    if (ec) ++kept;
    else ++removed;
  }

  std::ostringstream summary;
  summary << "reason=" << reason
          << " device=" << ip
          << " candidates=" << candidates
          << " removed=" << removed
          << " kept=" << kept
          << " recovered_frames=" << recoveredFrames
          << " recovered_bytes=" << recoveredBytes;
  if (!outputsFlushed) summary << " output_flush_failed=1";
  publish_sd_upload_log(ip, "TEMP_RECOVER", summary.str(), expected_transfer_id, 0,
                        kept != 0u || !outputsFlushed);
  publish_sd_upload_stats(true);
}

void SplitBackendServer::prearm_sd_upload_sessions(const std::vector<std::string>& ips){
  if (ips.empty()) return;

  try {
    std::error_code ec;
    std::filesystem::create_directories("SD_data", ec);
  } catch(...) {}

  for (const auto& ip : ips) {
      if (ip.empty()) continue;
      const auto sdIoMutex = sd_io_mutex_for(ip);
      std::unique_lock<std::mutex> sdIoLock(*sdIoMutex);
      std::ofstream* oldStream = nullptr;
      bool oldManifestState = false;
      bool oldManifestStreamOpen = false;
      bool oldPending = false;
      bool oldActive = false;
      bool oldFinished = false;
      uint32_t oldTransferId = 0;
      uint64_t oldReceivedPackets = 0;
      uint64_t oldReceivedBytes = 0;
      uint32_t oldPacketCount = 0;
      uint64_t oldTotalBytes = 0;
      bool oldTempExists = false;
      std::string oldTempPath;
      std::string oldFinalPath;
      {
        std::lock_guard<std::mutex> lk(sd_mtx_);
        auto& sess = sd_sessions_[ip];
        if (sess.stream.is_open()) oldStream = &sess.stream;
        oldManifestState = sess.manifest_mode || sess.manifest_stream.is_open()
                         || !sess.manifest_temp_path.empty();
        oldManifestStreamOpen = sess.manifest_stream.is_open();
        oldPending = sess.pending;
        oldActive = sess.active;
        oldFinished = sess.finished;
        oldTransferId = sess.transfer_id;
        oldReceivedPackets = sess.manifest_received_packets;
        oldReceivedBytes = sess.manifest_received_bytes;
        oldPacketCount = sess.manifest_packet_count;
        oldTotalBytes = sess.manifest_total_bytes;
        oldTempPath = sess.manifest_temp_path;
        oldFinalPath = sess.manifest_final_path;
        if (sess.manifest_stream.is_open()) {
          sess.manifest_stream.flush();
          sess.manifest_stream.close();
        }
      }
      if (oldStream) { oldStream->flush(); oldStream->close(); }
      if (!oldTempPath.empty()) {
        std::error_code oldTempEc;
        oldTempExists = std::filesystem::exists(oldTempPath, oldTempEc) && !oldTempEc;
      }
      if (oldManifestState) {
        std::ostringstream replaced;
        replaced << "reason=prearm_new_upload replaced_previous_session"
                 << " previous_pending=" << (oldPending ? 1 : 0)
                 << " previous_active=" << (oldActive ? 1 : 0)
                 << " previous_finished=" << (oldFinished ? 1 : 0)
                 << " previous_stream_open=" << (oldManifestStreamOpen ? 1 : 0)
                 << " previous_transfer_id=0x" << std::uppercase << std::hex
                 << std::setw(8) << std::setfill('0') << oldTransferId
                 << std::setfill(' ') << std::dec
                 << " previous_received=" << oldReceivedPackets << "/" << oldPacketCount
                 << " previous_received_bytes=" << oldReceivedBytes << "/" << oldTotalBytes
                 << " previous_temp_state={" << sd_path_state_for_log(oldTempPath) << "}"
                 << " previous_final_state={" << sd_path_state_for_log(oldFinalPath) << "}";
        publish_sd_upload_log(ip, "SESSION_REPLACED", replaced.str(), oldTransferId, 0,
                              oldTempExists);
      }
      {
        std::lock_guard<std::mutex> lk(sd_mtx_);
        auto& sess = sd_sessions_[ip];
        sess.pending = true;
        sess.active = false;
        sess.finished = false;
        sess.path.clear();
        sess.prepared_directory.clear();
        sess.directory_ready = false;
        sess.uuid6.clear();
        sess.packets = 0;
        sess.bytes = 0;
        sess.write_failures = 0;
        sess.bytes_since_flush = 0;
        sess.bytes_since_space_check = 0;
        sess.available_bytes = 0;
        sess.disk_space_known = false;
        sess.last_flush_at = std::chrono::steady_clock::now();
        sess.last_space_check_at = std::chrono::steady_clock::time_point{};
        sess.last_stats_at = std::chrono::steady_clock::time_point{};
        sess.last_progress_at = std::chrono::steady_clock::now();
        sess.last_packet_index = 0;
        sess.has_last_packet = false;
        sess.progress_stall_reported = false;
        sess.connection_session_id = current_sensor_session(ip);
        sess.upload_marker_written = false;
        sess.file_markers_written.clear();
        sess.manifest_mode = false;
        sess.transfer_id = 0;
        sess.manifest_received_bitmap.clear();
        sess.manifest_temp_path.clear();
        sess.manifest_final_path.clear();
      }
      publish_sd_upload_log(ip, "PREARM", "session armed; heartbeat suppression enabled");
  }

  // Mark SD sessions first, then cancel queued automatic NTP.  This ordering
  // closes the race where the housekeeper schedules NTP while SD is starting.
  for (const auto& ip : ips) {
    if (!ip.empty()) clear_ntp_task(ip);
  }

  publish_sd_upload_stats();
}

void SplitBackendServer::act_finish_sd_upload_all(const std::string& id,
                                                   const simple_json::Value& params){
  try{
    const std::string source = params.is_object() && params.contains("source")
        && params["source"].is_string() ? params["source"].as_string() : "unknown";
    publish_sd_upload_log("", "FINISH_RX",
                          "finish_sd_upload_all request received request_id=" + id
                            + " source=" + source);
    std::vector<std::pair<std::string, std::string>> markers;
    std::vector<std::string> fileMarkers;
    std::vector<std::string> sessionIps;
    int affected = 0;
    {
      std::lock_guard<std::mutex> lk(sd_mtx_);
      for (auto& kv : sd_sessions_) {
        auto& sess = kv.second;
        if (!(sess.pending || sess.active || sess.finished)) continue;
        sessionIps.push_back(kv.first);
      }
    }
    for (const auto& ip : sessionIps) {
      publish_sd_upload_log(ip, "FINISH_BEFORE",
                            "request_id=" + id + " source=" + source + " "
                              + sd_upload_session_snapshot(ip));
      const auto sdIoMutex = sd_io_mutex_for(ip);
      std::unique_lock<std::mutex> sdIoLock(*sdIoMutex);
      std::ofstream* oldStream = nullptr;
      {
        std::lock_guard<std::mutex> lk(sd_mtx_);
        auto it = sd_sessions_.find(ip);
        if (it == sd_sessions_.end()) continue;
        auto& sess = it->second;
        if (!(sess.pending || sess.active || sess.finished)) continue;
        if (sess.stream.is_open()) oldStream = &sess.stream;
        if (sess.manifest_stream.is_open()) {
          sess.manifest_stream.flush();
          sess.manifest_stream.close();
        }
      }
      if (oldStream) { oldStream->flush(); oldStream->close(); }
      {
        std::lock_guard<std::mutex> lk(sd_mtx_);
        auto it = sd_sessions_.find(ip);
        if (it == sd_sessions_.end()) continue;
        auto& sess = it->second;
        if (!(sess.pending || sess.active || sess.finished)) continue;
        markers.emplace_back(ip, sess.uuid6);
        fileMarkers.insert(fileMarkers.end(),
                           sess.file_markers_written.begin(),
                           sess.file_markers_written.end());
        sess.file_markers_written.clear();
        sess.pending = false;
        sess.active = false;
        sess.finished = true;
        sess.connection_session_id = 0;
        ++affected;
      }
      publish_sd_upload_log(ip, "FINISH",
                            "request_id=" + id + " source=" + source
                              + " session closed; heartbeat can resume "
                              + sd_upload_session_snapshot(ip));
    }

    // Recover application-owned dot cache files before removing upload
    // markers.  A marker normally contains only text, but older versions
    // could leave raw DAT bytes there after an interrupted transfer.
    audit_sd_upload_temp_files("after_finish_request=" + id);

    for (const auto& marker : markers) {
      try {
        const std::filesystem::path ipMarker = std::string("SD_data/.upload_ip_") + marker.first + ".flag";
        if (std::filesystem::exists(ipMarker)) std::filesystem::remove(ipMarker);
        if (!marker.second.empty()) {
          const std::filesystem::path uuidMarker = std::string("SD_data/.upload_uuid_") + marker.second + ".flag";
          if (std::filesystem::exists(uuidMarker)) std::filesystem::remove(uuidMarker);
        }
      } catch(...) {}
    }
    for (const auto& markerPath : fileMarkers) {
      try {
        std::error_code ec;
        std::filesystem::remove(markerPath, ec);
      } catch(...) {}
    }

    publish_sd_upload_log("", "FINISH_DONE",
                          "request_id=" + id + " all SD sessions closed; affected="
                            + std::to_string(affected) + " source=" + source);
    try {
      simple_json::Value ev = simple_json::object();
      ev["kind"] = "event";
      ev["event"] = "status_line";
      ev["data"] = simple_json::object();
      ev["data"]["text"] = std::string("[SD] 已手动结束全部 SD 上传，会话数=") + std::to_string(affected);
      push_event(ev);
    } catch(...) {}

    publish_sd_upload_stats();

    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response";
    resp["id"] = id;
    resp["status"] = "ok";
    simple_json::Value result = simple_json::object();
    result["affected"] = (double)affected;
    resp["result"] = result;
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
  }catch(...){
    publish_sd_upload_log("", "FINISH_ERROR", "finish_sd_upload_all failed", 0, 0, true);
    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response";
    resp["id"] = id;
    resp["status"] = "error";
    simple_json::Value err = simple_json::object();
    err["code"] = "finish_sd_upload_all_failed";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
  }
}

void SplitBackendServer::handle_uwb_client(SOCKET s, const std::string& ip){
  // Device TCP keepalive/liveness detection is intentionally disabled.
  /*
  // Disabled device receive timeout setup:
#ifdef _WIN32
  DWORD rcvTimeoutMs = static_cast<DWORD>(receive_timeout_ms_.load()); ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeoutMs, sizeof(rcvTimeoutMs));
#else
  const int receiveTimeoutMs = receive_timeout_ms_.load();
  struct timeval tv; tv.tv_sec = receiveTimeoutMs / 1000; tv.tv_usec = (receiveTimeoutMs % 1000) * 1000; ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
  */
  sb::Logger::info(std::string("[uwb] device connected: ")+ip);
  // send HELLO to the newly connected UWB device
  {
    const char* hello = "HELLO\n";
    bool ok = send_all(s, hello, strlen(hello));
    if (ok) sb::Logger::info(std::string("[uwb] hello sent to ")+ip);
    else sb::Logger::warn(std::string("[uwb] hello send failed to ")+ip);
  }
  std::vector<uint8_t> buf(1024);
  while(!stopping_.load()){
#ifdef _WIN32
    int n = ::recv(s, (char*)buf.data(), (int)buf.size(), 0);
    if (n<=0){ break; }
#else
    int n = (int)::recv(s, buf.data(), buf.size(), 0);
    if (n<=0){ break; }
#endif
    try {
      rx_handle_uwb_bytes(ip, buf.data(), (size_t)n);
    } catch(const std::exception& e){ sb::Logger::exception(std::string("[uwb] rx handler for ")+ip, e);} catch(...){ sb::Logger::error(std::string("[uwb] rx handler unknown for ")+ip);}    
  }
  sb::Logger::info(std::string("[uwb] device disconnected: ")+ip);
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto it = uwb_conns_.find(ip);
    if (it!=uwb_conns_.end() && it->second==s) uwb_conns_.erase(it);
  }
#ifdef _WIN32
  closesocket(s);
#else
  ::close(s);
#endif
}

bool SplitBackendServer::send_json(SOCKET s, const simple_json::Value& v){
  auto sdata = simple_json::dump(v);
  uint32_t len = (uint32_t)sdata.size();
  uint32_t be = hton32(len);
  if (!send_all(s, &be, sizeof(be))) return false;
  return send_all(s, sdata.data(), sdata.size());
}

bool SplitBackendServer::recv_json(SOCKET s, simple_json::Value& out){
  uint32_t be=0; if (!recv_all(s, &be, sizeof(be))) return false; uint32_t len = ntoh32(be);
  if (len==0 || len>16*1024*1024) return false; std::string buf; buf.resize(len);
  if (!recv_all(s, buf.data(), buf.size())) return false; out=simple_json::parse(buf); return true;
}

void SplitBackendServer::push_event(const simple_json::Value& payload){
  simple_json::Value delivered = payload;
  std::string eventName;
  try { eventName = delivered["event"].as_string(); } catch(...) {}
  // SD upload progress is already represented by sd_upload_stats.  Keep the
  // normal per-packet chatter in the backend Logger, but do not push it into
  // the UI log/queue.  The UI still receives failures, disconnect/reconnect
  // transitions, duplicate packets and the local upload-stall diagnostic.
  if (eventName == "sd_upload_log") {
    std::string phase;
    std::string severity;
    std::string text;
    try { phase = delivered["data"]["phase"].as_string(); } catch (...) { }
    try { severity = delivered["data"]["severity"].as_string(); } catch (...) { }
    try { text = delivered["data"]["text"].as_string(); } catch (...) { }
    const bool abnormalInfo =
        phase == "CONNECT" || phase == "DISCONNECT" ||
        phase == "RECONNECT" || phase == "RECONNECT_ABORT" ||
        phase == "DATA_DUP" || phase == "PACKET_STUCK" ||
        (phase == "TEMP_RECOVER" && text.find("after_write_failure=") != std::string::npos);
    if (severity != "error" && !abnormalInfo) {
      report_telemetry_event(eventName, delivered);
      return;
    }
  }
  const bool requiresAck = eventName == "sensor_uuid" || eventName == "sensor_battery" ||
    eventName == "sensor_status" || eventName == "sensor_runtime_status" ||
    eventName == "sensor_offline" || eventName == "sensor_disconnected" ||
    eventName == "cpu_drift_status" || eventName == "backend_exception";
  if (requiresAck && !delivered.contains("delivery_id")) {
    static std::atomic<unsigned long long> deliverySequence{0};
    delivered["delivery_id"] = "backend-" + std::to_string(epoch_ms_now()) + "-" +
      std::to_string(++deliverySequence);
    delivered["requires_ack"] = true;
    delivered["source"] = "backend";
  }
  PendingCtrlEvent event;
  event.payload = simple_json::dump(delivered);
  try {
    event.event_name = delivered["event"].as_string();
  } catch(...) {
    event.event_name = "unknown";
  }
  if (event.event_name == "wave_samples" || event.event_name == "sensor_dat_frame") {
    try { event.coalesce_key = delivered["data"]["ip"].as_string(); } catch(...) {}
  }
  if (event.event_name == "sd_upload_stats") {
    // This is one full snapshot for all devices; keep only the newest one.
    event.coalesce_key = "sd_upload_stats";
  } else if (event.event_name == "sd_upload_log") {
    bool errorLog = false;
    try {
      errorLog = delivered["data"]["severity"].as_string() == "error";
    } catch (...) { }
    if (!errorLog) {
      std::string ip;
      try { ip = delivered["data"]["ip"].as_string(); } catch (...) { }
      event.coalesce_key = "sd_upload_log:" + ip;
    }
  }
  if (event.event_name == "status_line") {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk(status_line_debounce_mtx_);
    if (event.payload == last_status_line_payload_ &&
        now - last_status_line_at_ < std::chrono::milliseconds(800)) {
      return;
    }
    last_status_line_payload_ = event.payload;
    last_status_line_at_ = now;
  }
  SOCKET client = INVALID_SOCKET;
  {
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    client = ctrl_client_;
  }
  if (client==INVALID_SOCKET) {
    if (event.event_name == "wave_samples" ||
        event.event_name == "sensor_dat_frame" ||
        event.event_name == "sensor_rx_raw") {
      return;
    }
    // 缓存事件以便 UI 连接后补发（限最大条数）
    {
      std::lock_guard<std::mutex> lk2(event_cache_mtx_);
      if (event_cache_.size() >= event_cache_max_) {
        // 丢弃最旧的一条，避免无限增长
        event_cache_.pop_front();
      }
      event_cache_.push_back(delivered);
    }
    // Keep UI delivery independent from telemetry disk I/O.  The event is
    // already cached for a future UI connection, while durable reporting can
    // continue without holding up the producer thread before notification.
    report_telemetry_event(eventName, delivered);
    return;
  }
  event.droppable =
    event.event_name == "sensor_rx" ||
    event.event_name == "sensor_rx_raw" ||
    event.event_name == "uwb_rx" ||
    event.event_name == "wave_samples" ||
    event.event_name == "sensor_dat_frame" ||
    event.event_name == "ota_progress" ||
    event.event_name == "status_line" ||
    event.event_name == "gps_time_offset" ||
    event.event_name == "sd_upload_stats" ||
    (event.event_name == "sd_upload_log" && event.coalesce_key.rfind("sd_upload_log:", 0) == 0);
  if (!enqueue_ctrl_event(std::move(event))) {
    sb::Logger::warn("[control] event queue overflow, dropping event");
  }
  // Enqueue first so a slow telemetry outbox cannot delay the visible device
  // state on the UI control connection.
  report_telemetry_event(eventName, delivered);
}

void SplitBackendServer::report_telemetry_event(const std::string& event_name,
                                                const simple_json::Value& event,
                                                const std::string& sensor_ip_hint,
                                                const std::string& session_id_hint) {
  if (!telemetry_reporter_ || event_name.empty()) return;

  // Persist lifecycle, health and operation events. Raw DAT bytes and live
  // waveform samples stay on the existing data path; putting them in a
  // database would make a telemetry database grow at acquisition speed.
  static const std::set<std::string> kPersistedEvents = {
    "sensors_count_changed", "sensor_offline", "sensor_disconnected",
    "sensor_uuid", "sensor_battery", "sensor_status", "sensor_runtime_status",
    "cpu_drift_status", "gps_time_offset", "uwb_result", "sd_upload_log",
    "sd_upload_stats", "ota_start", "ota_progress", "ota_finished",
    "ota_result", "cmd_error", "backend_exception", "device_stats"
  };
  if (kPersistedEvents.find(event_name) == kPersistedEvents.end()) return;

  const simple_json::Value* data = &event;
  if (event.is_object() && event.contains("data") && event["data"].is_object()) data = &event["data"];
  auto text_field = [&](const char* key) -> std::string {
    if (!data->is_object() || !data->contains(key)) return {};
    const auto& value = (*data)[key];
    return value.is_string() ? value.as_string() : std::string();
  };

  // SD progress is already delivered live to the UI.  Persisting every
  // progress snapshot/log synchronously would put file I/O on the sensor
  // parser thread and serialize all devices behind one telemetry mutex.  Keep
  // only exceptional SD phases in the durable telemetry stream.
  if (event_name == "sd_upload_stats") return;
  if (event_name == "sd_upload_log") {
    const std::string phase = text_field("phase");
    static const std::set<std::string> kDurableSdPhases = {
      "ACK_ERROR", "DATA_ERROR", "DISCONNECT", "ERROR_TX", "FINALIZE_ERROR",
      "FINISH_ERROR", "MANIFEST_REJECT", "PARSER_ERROR", "RECONNECT_ABORT",
      "RX_ERROR", "STATUS_ERROR", "START_ERROR", "CANCEL_ERROR"
    };
    if (kDurableSdPhases.find(phase) == kDurableSdPhases.end()) return;
  }
  std::string sensor_ip = sensor_ip_hint.empty() ? text_field("ip") : sensor_ip_hint;
  std::string sensor_uuid = text_field("uuid_full");
  if (sensor_uuid.empty()) sensor_uuid = text_field("uuidFull");
  if (sensor_uuid.empty()) sensor_uuid = text_field("uuid_display");
  if (sensor_uuid.empty()) sensor_uuid = text_field("uuid_suffix");
  if (sensor_uuid.empty()) sensor_uuid = text_field("uuidSuffix");
  if (sensor_uuid.empty()) sensor_uuid = text_field("uuid6");
  std::string session_id = session_id_hint;
  if (session_id.empty()) session_id = text_field("session_id");
  if (session_id.empty()) session_id = text_field("connection_session_id");
  if (session_id.empty() && data->is_object() && data->contains("session_id") && (*data)["session_id"].is_number()) {
    session_id = std::to_string(static_cast<long long>((*data)["session_id"].as_number()));
  }

  // Status/measurement events are snapshots. Limit their database rate while
  // never coalescing connect/disconnect records.
  const bool lifecycle = event_name == "sensors_count_changed" ||
                         event_name == "sensor_offline" ||
                         event_name == "sensor_disconnected";
  const int interval_ms = lifecycle ? 0 :
    (event_name == "uwb_result" ? 1000 :
     (event_name == "device_stats" ? 5000 :
      (event_name == "ota_progress" || event_name == "sd_upload_stats" ? 1000 : 5000)));
  const std::string rate_key = event_name + ":" + (sensor_uuid.empty() ? sensor_ip : sensor_uuid);
  if (interval_ms > 0) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(telemetry_rate_mtx_);
    const auto it = telemetry_last_report_at_.find(rate_key);
    if (it != telemetry_last_report_at_.end() &&
        now - it->second < std::chrono::milliseconds(interval_ms)) return;
    telemetry_last_report_at_[rate_key] = now;
  }

  std::string occurred_at;
  if (event.is_object() && event.contains("timestamp") && event["timestamp"].is_string()) {
    occurred_at = event["timestamp"].as_string();
  }
  if (occurred_at.empty()) occurred_at = text_field("time");
  telemetry_reporter_->report(event_name, event, sensor_uuid, sensor_ip, session_id, occurred_at);
}

void SplitBackendServer::publish_cloud_sensor_dat_frame(const std::string& ip,
                                                        const std::string& uuid_full_hex,
                                                        const std::string& uuid6,
                                                        const std::vector<uint8_t>& frame,
                                                        int bit_depth,
                                                        bool is_flag2){
  if (frame.empty() || !sensor_dat_frame_stream_enabled_.load(std::memory_order_relaxed)) return;
  std::string suffix = uuid6;
  if (suffix.empty() || suffix == "000000") {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto it = sensors_meta_.find(ip);
    if (it != sensors_meta_.end()) suffix = it->second.uuidSuffix(6);
  }
  if (suffix.empty() || suffix == "000000") suffix = ip;
  suffix = safe_file_token(suffix);

  simple_json::Value ev = simple_json::object();
  ev["kind"] = "event";
  ev["event"] = "sensor_dat_frame";
  ev["data"] = simple_json::object();
  ev["data"]["ip"] = ip;
  ev["data"]["uuid_full"] = uuid_full_hex;
  ev["data"]["uuid_suffix"] = suffix;
  ev["data"]["bit_depth"] = (double)bit_depth;
  ev["data"]["frame_format"] = is_flag2 ? "flag2" : "flag1";
  ev["data"]["file_name"] = suffix + "_" + today_yyyymmdd() + ".dat";
  ev["data"]["storage_format"] = "backend_raw_dat_frame";
  ev["data"]["bytes"] = (double)frame.size();
  ev["data"]["payload_b64"] = base64::encode(frame);
  push_event(ev);
}

void SplitBackendServer::act_hello(const std::string& id){
  simple_json::Value resp = simple_json::object();
  resp["kind"]="response"; resp["id"]=id; resp["status"]="ok";
  simple_json::Value result = simple_json::object();
  result["backend"] = "split_backend_0107"; result["features"]=simple_json::array();
  result["features"].as_array().push_back("sensors");
  result["features"].as_array().push_back("uwb");
  result["features"].as_array().push_back("commands");
  result["features"].as_array().push_back("status_snapshot");
  result["features"].as_array().push_back("control_sensor_collection");
  result["features"].as_array().push_back("get_sensor_collection_status");
  result["features"].as_array().push_back("query_sensor_battery");
  result["features"].as_array().push_back("send_sensor_at_command");
  result["control_bind_ip"] = cfg_.control_bind_ip;
  result["control_port"] = static_cast<double>(cfg_.control_port);
  result["sensors_bind_ip"] = cfg_.sensors_bind_ip;
  result["sensors_port"] = static_cast<double>(cfg_.sensors_port);
  result["uwb_bind_ip"] = cfg_.uwb_bind_ip;
  result["uwb_port"] = static_cast<double>(cfg_.uwb_port);
  result["started_at"] = iso_time(started_sys_at_);
  result["uptime_sec"] = static_cast<double>(std::chrono::duration_cast<std::chrono::seconds>(
    std::chrono::steady_clock::now() - started_steady_at_).count());
  resp["result"]=result;
  std::lock_guard<std::mutex> lk(ctrl_mtx_);
  if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_list_devices(const std::string& id){
  simple_json::Value resp = simple_json::object();
  resp["kind"]="response"; resp["id"]=id; resp["status"]="ok";
  resp["result"]=build_devices_result();
  std::lock_guard<std::mutex> lk2(ctrl_mtx_);
  if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_status_snapshot(const std::string& id){
  simple_json::Value resp = simple_json::object();
  resp["kind"]="response"; resp["id"]=id; resp["status"]="ok";
  resp["result"] = build_status_snapshot_result();
  std::lock_guard<std::mutex> lk(ctrl_mtx_);
  if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
}

simple_json::Value SplitBackendServer::build_devices_result(){
  simple_json::Value result = simple_json::object();
  simple_json::Value arrSensors = simple_json::array();
  simple_json::Value arrUwb = simple_json::array();
  simple_json::Value arrDevices = simple_json::array();
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    for (const auto& kv : sensors_conns_) {
      const std::string& ip = kv.first;
      simple_json::Value entry = simple_json::object();
      entry["kind"] = "sensor";
      entry["ip"] = ip;
      entry["connected"] = true;
      auto it = sensors_meta_.find(ip);
      if (it != sensors_meta_.end()) {
        const SensorInfo& meta = it->second;
        if (meta.hasUuid()) {
          entry["uuid_suffix"] = meta.uuidSuffix(6);
          entry["uuid_full"] = meta.uuidFull();
          const std::string uuidDisplay = uuid_display_text_from_full_hex(meta.uuidFull());
          if (!uuidDisplay.empty()) entry["uuid_display"] = uuidDisplay;
        }
        entry["connected_at"] = iso_time(meta.connectedAt());
        entry["last_rx_at"] = iso_time(meta.lastRxAt());
        entry["idle_sec"] = meta.secondsSinceLastRx();
        entry["duration_sec"] = static_cast<double>(meta.connectedSeconds());
        entry["dat_packets"] = static_cast<double>(meta.datFrames());
        entry["rx_bytes"] = static_cast<double>(meta.rxBytes());
        entry["ntp_ok"] = meta.ntpOk();
        entry["ntp_requested"] = meta.ntpRequested();
        if (meta.hasBatteryMv()) entry["battery_mv"] = static_cast<double>(meta.batteryMv());
        if (meta.hasRuntimeStatus()) {
          const SensorInfo::RuntimeStatus& status = meta.runtimeStatus();
          entry["status_time"] = status.timeText;
          entry["sampling_known"] = status.isSampling >= 0;
          entry["is_sampling"] = status.isSampling > 0;
          entry["uploading_known"] = status.isUploading >= 0;
          entry["is_uploading"] = status.isUploading > 0;
          entry["is_ntp"] = status.isNtp;
          entry["is_pps"] = status.isPps;
          entry["is_writing_sdcard"] = status.isWritingSdcard;
          entry["gain"] = status.gain;
          entry["ads1220_pga_gain"] = status.ads1220PgaGain;
          entry["tpl0401_gain_wiper"] = status.tpl0401GainWiper;
          entry["tpl1401_gain_position"] = status.tpl1401GainPosition;
          entry["tpl0401_offset_wiper"] = status.tpl0401OffsetWiper;
          entry["tpl1401_offset_position"] = status.tpl1401OffsetPosition;
          entry["sdcard_free_bytes"] = std::to_string(status.sdcardFreeBytes);
          entry["startup_us"] = std::to_string(status.startupTimeUs);
          entry["last_pps_us"] = std::to_string(status.lastPpsTimeUs);
          entry["startup_time_us"] = std::to_string(status.startupTimeUs);
          entry["last_pps_time_us"] = std::to_string(status.lastPpsTimeUs);
          entry["gps_status_valid"] = status.gpsState >= 0;
          entry["time_source_filter_valid"] = status.timeSourceMask >= 0;
          if (status.timeSourceMask >= 0) {
            entry["time_source_mask"] = status.timeSourceMask;
            entry["time_accept_ntp"] = (status.timeSourceMask & 1) != 0;
            entry["time_accept_rmt"] = (status.timeSourceMask & 2) != 0;
            entry["time_accept_uwb"] = (status.timeSourceMask & 4) != 0;
            entry["time_accept_gps"] = (status.timeSourceMask & 8) != 0;
          }
          entry["rmt_status_valid"] = status.rmtState >= 0;
          entry["uwb_time_broadcast_valid"] = status.uwbTimeBroadcastEnabled >= 0;
          entry["ir_wakeup_valid"] = status.irWakeupEnabled >= 0;
          if (status.irWakeupEnabled >= 0) entry["ir_wakeup_enabled"] = status.irWakeupEnabled != 0;
          if (status.uwbTimeBroadcastEnabled >= 0) {
            entry["uwb_time_broadcast_enabled"] = status.uwbTimeBroadcastEnabled != 0;
            entry["uwb_time_broadcast_active"] = status.uwbTimeBroadcastActive != 0;
          }
          if (status.rmtState >= 0) {
            entry["rmt_state"] = status.rmtState;
            entry["rmt_state_name"] = status.rmtStateName;
          }
          if (status.gpsState >= 0) {
            entry["gps_state"] = status.gpsState; entry["gps_state_name"] = status.gpsStateName;
            entry["gps_reason"] = status.gpsReason; entry["gps_reason_name"] = status.gpsReasonName;
            entry["gps_flags"] = status.gpsFlags;
            entry["gps_enabled"] = (status.gpsFlags & 1) != 0;
            entry["gps_nmea_alive"] = (status.gpsFlags & 2) != 0;
            entry["gps_fix_valid"] = (status.gpsFlags & 4) != 0;
            entry["gps_pps_alive"] = (status.gpsFlags & 8) != 0;
          }
          if (status.hasStateWord) {
            entry["state_word"] = static_cast<double>(status.stateWord);
            entry["phase"] = status.phase; entry["acquisition"] = status.acquisition;
            entry["network"] = status.network; entry["time_sync"] = status.timeSync;
            entry["storage"] = status.storage; entry["ota"] = status.ota;
            entry["power"] = status.power; entry["uwb"] = status.uwb;
            entry["output_sd"] = status.outputSd; entry["output_tcp"] = status.outputTcp;
            entry["fault_adc"] = status.faultAdc; entry["fault_sd"] = status.faultSd;
            entry["fault_uwb"] = status.faultUwb; entry["fault_ota"] = status.faultOta;
          }
        }
      }
      arrSensors.as_array().push_back(entry);
      arrDevices.as_array().push_back(entry);
    }
    for (const auto& kv : uwb_conns_) {
      simple_json::Value entry = simple_json::object();
      entry["kind"] = "uwb";
      entry["ip"] = kv.first;
      entry["connected"] = true;
      arrUwb.as_array().push_back(entry);
      arrDevices.as_array().push_back(entry);
    }
  }
  result["sensors"] = arrSensors;
  result["uwb"] = arrUwb;
  result["devices"] = arrDevices;
  result["sensor_count"] = static_cast<double>(arrSensors.as_array().size());
  result["uwb_count"] = static_cast<double>(arrUwb.as_array().size());
  result["total_count"] = static_cast<double>(arrDevices.as_array().size());
  return result;
}

simple_json::Value SplitBackendServer::build_status_snapshot_result(){
  simple_json::Value result = simple_json::object();
  result["backend"] = "split_backend_0107";
  result["started_at"] = iso_time(started_sys_at_);
  result["uptime_sec"] = static_cast<double>(std::chrono::duration_cast<std::chrono::seconds>(
    std::chrono::steady_clock::now() - started_steady_at_).count());
  result["stopping"] = stopping_.load();
  result["control_bind_ip"] = cfg_.control_bind_ip;
  result["control_port"] = static_cast<double>(cfg_.control_port);
  result["sensors_bind_ip"] = cfg_.sensors_bind_ip;
  result["sensors_port"] = static_cast<double>(cfg_.sensors_port);
  result["uwb_bind_ip"] = cfg_.uwb_bind_ip;
  result["uwb_port"] = static_cast<double>(cfg_.uwb_port);
  result["auto_uuid_on_connect"] = auto_uuid_on_connect_enabled_.load();
  result["auto_ntp_after_uuid"] = auto_ntp_after_uuid_enabled_.load();
  result["auto_sta_status_poll"] = auto_sta_status_poll_enabled_.load();
  result["uwb_range_log_enabled"] = uwb_range_logger_.enabled();
  result["ntp_initial_delay_ms"] = static_cast<double>(ntp_initial_delay_ms_.load());
  result["retry_interval_ms"] = static_cast<double>(cfg_.retry_interval_ms);
  result["max_uuid_retries"] = static_cast<double>(cfg_.max_uuid_retries);
  result["max_ntp_retries"] = static_cast<double>(cfg_.max_ntp_retries);
  result["devices"] = build_devices_result();
  return result;
}

simple_json::Value SplitBackendServer::build_sensor_collection_status_result(bool refresh_requested){
  simple_json::Value result = simple_json::object();
  simple_json::Value devices = simple_json::array();
  int knownStatusCount = 0;
  int samplingCount = 0;
  int uploadCount = 0;
  int serial = 0;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    for (const auto& kv : sensors_conns_) {
      ++serial;
      const std::string& ip = kv.first;
      simple_json::Value device = simple_json::object();
      device["serial"] = static_cast<double>(serial);
      device["ip"] = ip;

      auto it = sensors_meta_.find(ip);
      std::string uuid6;
      std::string timeText = "未记录";
      bool hasStatus = false;
      int isSampling = -1;
      int isUploading = -1;
      int gain = -1;
      int64_t batteryMv = -1;
      if (it != sensors_meta_.end()) {
        const SensorInfo& meta = it->second;
        uuid6 = meta.uuidSuffix(6);
        if (meta.hasBatteryMv()) batteryMv = meta.batteryMv();
        if (meta.hasRuntimeStatus()) {
          const SensorInfo::RuntimeStatus& status = meta.runtimeStatus();
          hasStatus = true;
          timeText = status.timeText.empty() ? iso_time(meta.connectedAt()) : status.timeText;
          isSampling = status.isSampling;
          isUploading = status.isUploading;
          gain = status.gain;
          if (status.batteryMv >= 0) batteryMv = status.batteryMv;
          ++knownStatusCount;
          if (isSampling > 0) ++samplingCount;
          if (isUploading > 0) ++uploadCount;
        } else if (meta.connectedAt().time_since_epoch().count() != 0) {
          timeText = iso_time(meta.connectedAt());
        }
      }

      device["uuid6"] = uuid6;
      device["time"] = timeText;
      device["hasStatus"] = hasStatus;
      device["isSampling"] = isSampling > 0;
      device["samplingKnown"] = isSampling >= 0;
      device["gain"] = static_cast<double>(gain);
      device["batteryMv"] = static_cast<double>(batteryMv);
      device["uploadingKnown"] = isUploading >= 0;
      device["isUploading"] = isUploading > 0;
      if (it != sensors_meta_.end() && it->second.hasRuntimeStatus() && it->second.runtimeStatus().hasStateWord) {
        const SensorInfo::RuntimeStatus& status = it->second.runtimeStatus();
        device["protocol"] = status.protocol.empty() ? std::string("legacy") : status.protocol;
        device["requestId"] = static_cast<double>(status.requestId);
        device["validMask"] = static_cast<double>(status.validMask);
        if (!status.firmwareVersion.empty()) device["firmwareVersion"] = status.firmwareVersion;
        device["lastSyncSource"] = status.lastSyncSource;
        device["lastSyncTimeUs"] = std::to_string(status.lastSyncTimeUs);
        device["gpsStatusValid"] = status.gpsState >= 0;
        device["gpsState"] = status.gpsState; device["gpsStateName"] = status.gpsStateName;
        device["gpsReason"] = status.gpsReason; device["gpsReasonName"] = status.gpsReasonName;
        device["gpsFlags"] = status.gpsFlags;
        device["timeSourceFilterValid"] = status.timeSourceMask >= 0;
        device["timeSourceMask"] = status.timeSourceMask;
        device["rmtStatusValid"] = status.rmtState >= 0;
        device["rmtState"] = status.rmtState;
        device["rmtStateName"] = status.rmtStateName;
        device["uwbTimeBroadcastValid"] = status.uwbTimeBroadcastEnabled >= 0;
        device["irWakeupValid"] = status.irWakeupEnabled >= 0;
        if (status.irWakeupEnabled >= 0) device["irWakeupEnabled"] = status.irWakeupEnabled != 0;
        if (status.uwbTimeBroadcastEnabled >= 0) {
          device["uwbTimeBroadcastEnabled"] = status.uwbTimeBroadcastEnabled != 0;
          device["uwbTimeBroadcastActive"] = status.uwbTimeBroadcastActive != 0;
        }
        device["sleepPhase"] = status.sleepPhase;
        device["sleepTimerActive"] = status.sleepTimerActive;
        device["sleepAfterS"] = static_cast<double>(status.sleepAfterS);
        device["wakeupAfterS"] = static_cast<double>(status.wakeupAfterS);
        device["sleepRemainingS"] = static_cast<double>(status.sleepRemainingS);
        device["nvsSleepAfterS"] = static_cast<double>(status.nvsSleepAfterS);
        device["nvsWakeupAfterS"] = static_cast<double>(status.nvsWakeupAfterS);
        device["sdTotalBytes"] = std::to_string(status.sdTotalBytes);
        device["sdUsedBytes"] = std::to_string(status.sdUsedBytes);
        device["stateWord"] = static_cast<double>(status.stateWord);
        device["phase"] = status.phase; device["acquisition"] = status.acquisition;
        device["network"] = status.network; device["timeSync"] = status.timeSync;
        device["storage"] = status.storage; device["ota"] = status.ota;
        device["power"] = status.power; device["uwb"] = status.uwb;
      }
      devices.as_array().push_back(device);
    }
  }

  result["ok"] = true;
  result["refreshRequested"] = refresh_requested;
  result["count"] = static_cast<double>(devices.as_array().size());
  result["knownStatusCount"] = static_cast<double>(knownStatusCount);
  result["samplingCount"] = static_cast<double>(samplingCount);
  result["uploadingCount"] = static_cast<double>(uploadCount);
  result["devices"] = devices;
  return result;
}

simple_json::Value SplitBackendServer::dispatch_sensor_command(const std::vector<uint8_t>& payload,
                                                              const std::vector<std::string>& requested_targets,
                                                              bool apply_to_all,
                                                              int delay_ms,
                                                              const std::string& channel) {
  std::vector<std::string> resolvedTargets;
  simple_json::Value targetsJson = simple_json::array();
  simple_json::Value requestedResults = simple_json::array();
  for (const auto& token : requested_targets) {
    std::string uuidSuffix;
    bool remapped = false;
    const std::string resolved = (channel == "sensors")
      ? resolve_sensor_target_ip(token, &uuidSuffix, &remapped)
      : token;
    bool sendable = false;
    simple_json::Value item = (channel == "sensors")
      ? describe_sensor_target(token, resolved, uuidSuffix, remapped, &sendable)
      : simple_json::object();
    if (channel != "sensors") {
      item["requested"] = token;
      item["requestedKind"] = "ip";
      item["remapped"] = false;
      item["found"] = !resolved.empty();
      item["connected"] = !resolved.empty();
      item["target"] = resolved;
      sendable = !resolved.empty();
    }

    const bool duplicate = sendable && !resolved.empty()
      && std::find(resolvedTargets.begin(), resolvedTargets.end(), resolved) != resolvedTargets.end();
    item["deduplicated"] = duplicate;
    if (sendable && !resolved.empty() && !duplicate) {
      resolvedTargets.push_back(resolved);
      simple_json::Value targetRow = simple_json::object();
      targetRow["ip"] = resolved;
      if (!uuidSuffix.empty()) targetRow["uuid6"] = uuidSuffix;
      targetRow["requested"] = token;
      targetRow["remapped"] = remapped;
      targetsJson.as_array().push_back(targetRow);
    }
    requestedResults.as_array().push_back(item);
  }

  const bool useBroadcast = apply_to_all || resolvedTargets.empty();
  simple_json::Value sendResults = useBroadcast
    ? tx_broadcast_collect(channel, payload, delay_ms)
    : tx_send_list_collect(channel, payload, resolvedTargets, delay_ms);

  int requestedCount = 0;
  int failedCount = 0;
  if (!useBroadcast) {
    std::map<std::string, bool> sendSuccessByIp;
    try {
      for (const auto& row : sendResults.as_array()) {
        const simple_json::Object& obj = row.as_object();
        sendSuccessByIp[obj.at("ip").as_string()] = obj.at("success").as_bool();
      }
    } catch(...) {}

    simple_json::Value detailedResults = simple_json::array();
    try {
      for (const auto& row : requestedResults.as_array()) {
        ++requestedCount;
        simple_json::Value item = row;
        bool connected = false;
        std::string targetIp;
        try { connected = item.as_object().at("connected").as_bool(); } catch(...) {}
        try { targetIp = item.as_object().at("target").as_string(); } catch(...) {}
        if (!connected || targetIp.empty()) {
          item.as_object()["success"] = false;
          ++failedCount;
        } else {
          const auto it = sendSuccessByIp.find(targetIp);
          const bool ok = it != sendSuccessByIp.end() && it->second;
          item.as_object()["success"] = ok;
          if (!ok) {
            item.as_object()["error_code"] = "send_failed";
            item.as_object()["error_message"] = "设备在线，但指令发送失败";
            ++failedCount;
          }
        }
        detailedResults.as_array().push_back(item);
      }
    } catch(...) {
      detailedResults = requestedResults;
    }
    requestedResults = detailedResults;
  } else {
    try {
      for (auto& row : sendResults.as_array()) {
        ++requestedCount;
        bool ok = false;
        try { ok = row.as_object().at("success").as_bool(); } catch(...) {}
        if (!ok) {
          row.as_object()["error_code"] = "send_failed";
          row.as_object()["error_message"] = "设备在线，但广播发送失败";
          ++failedCount;
        }
      }
    } catch(...) {}
    requestedResults = sendResults;
  }

  int targetCount = 0;
  int successCount = 0;
  try {
    for (const auto& row : sendResults.as_array()) {
      ++targetCount;
      bool ok = false;
      try { ok = row.as_object().at("success").as_bool(); } catch(...) {}
      if (ok) ++successCount;
    }
  } catch(...) {}

  if (useBroadcast && channel == "sensors") {
    try {
      targetsJson = simple_json::array();
      for (const auto& row : sendResults.as_array()) {
        simple_json::Value item = simple_json::object();
        const std::string ip = row.as_object().at("ip").as_string();
        item["ip"] = ip;
        std::string uuid6;
        {
          std::lock_guard<std::mutex> lk(map_mtx_);
          auto it = sensors_meta_.find(ip);
          if (it != sensors_meta_.end()) uuid6 = it->second.uuidSuffix(6);
        }
        if (!uuid6.empty()) item["uuid6"] = uuid6;
        targetsJson.as_array().push_back(item);
      }
    } catch(...) {}
  }

  simple_json::Value result = simple_json::object();
  result["broadcast"] = useBroadcast;
  result["requestedCount"] = static_cast<double>(useBroadcast ? requestedCount : requested_targets.size());
  result["targetCount"] = static_cast<double>(targetCount);
  result["successCount"] = static_cast<double>(successCount);
  result["failedCount"] = static_cast<double>(failedCount);
  result["targets"] = targetsJson;
  result["results"] = sendResults;
  result["requestedResults"] = requestedResults;
  return result;
}

void SplitBackendServer::act_control_sensor_collection(const std::string& id, const simple_json::Value& params){
  const std::string action = params.contains("action") ? params["action"].as_string() : std::string();
  std::vector<uint8_t> payload;
  std::string command;
  if (!build_sensor_collection_packet(action, &payload, &command)) {
    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
    simple_json::Value err = simple_json::object(); err["code"] = "unsupported_sensor_collection_action"; err["message"] = action;
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }

  std::vector<std::string> requestedTargets;
  if (params.contains("targets")) {
    try {
      for (const auto& value : params["targets"].as_array()) {
        const std::string token = value.as_string();
        if (!token.empty()) requestedTargets.push_back(token);
      }
    } catch(...) {}
  }
  if (params.contains("target")) {
    const std::string token = params["target"].as_string();
    if (!token.empty()) requestedTargets.push_back(token);
  }

  const bool applyToAll = params.contains("applyToAll") && params["applyToAll"].as_bool();
  simple_json::Value dispatchResult = dispatch_sensor_command(payload, requestedTargets, applyToAll, 5, "sensors");

  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response"; resp["id"] = id; resp["status"] = "ok";
  simple_json::Value result = simple_json::object();
  result["ok"] = true;
  result["action"] = action;
  result["actionLabel"] = sensor_collection_action_label(action);
  result["command"] = command;
  result["broadcast"] = dispatchResult["broadcast"];
  result["requestedCount"] = dispatchResult["requestedCount"];
  result["targetCount"] = dispatchResult["targetCount"];
  result["successCount"] = dispatchResult["successCount"];
  result["failedCount"] = dispatchResult["failedCount"];
  result["targets"] = dispatchResult["targets"];
  result["results"] = dispatchResult["results"];
  result["requestedResults"] = dispatchResult["requestedResults"];
  result["summary"] = result["broadcast"].as_bool()
    ? std::string("requested all online sensors: ") + sensor_collection_action_label(action)
    : std::string("requested ") + std::to_string((int)dispatchResult["targetCount"].as_number()) + " sensors: " + sensor_collection_action_label(action);
  resp["result"] = result;
  std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_get_sensor_collection_status(const std::string& id, const simple_json::Value& params){
  const bool refreshRequested = params.contains("refreshFirst") && params["refreshFirst"].as_bool();
  if (refreshRequested) {
    std::vector<uint8_t> payload;
    if (build_sensor_collection_packet("request_status", &payload, nullptr)) {
      (void)tx_broadcast_collect("sensors", payload, 5);
    }
  }
  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response"; resp["id"] = id; resp["status"] = "ok";
  resp["result"] = build_sensor_collection_status_result(refreshRequested);
  std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_query_sensor_battery(const std::string& id, const simple_json::Value& params){
  std::vector<uint8_t> payload;
  std::string command;
  std::string templateName;
  std::string paramValue;
  if (!build_at_command_packet_parts("AT+BAT", 0, &payload, &command, &templateName, &paramValue)) {
    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
    simple_json::Value err = simple_json::object(); err["code"] = "invalid_battery_command";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }

  std::vector<std::string> requestedTargets;
  if (params.contains("targets")) {
    try {
      for (const auto& value : params["targets"].as_array()) {
        const std::string token = value.as_string();
        if (!token.empty()) requestedTargets.push_back(token);
      }
    } catch(...) {}
  }
  if (params.contains("target")) {
    const std::string token = params["target"].as_string();
    if (!token.empty()) requestedTargets.push_back(token);
  }
  const bool applyToAll = params.contains("applyToAll") && params["applyToAll"].as_bool();
  simple_json::Value dispatchResult = dispatch_sensor_command(payload, requestedTargets, applyToAll, 5, "sensors");

  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response"; resp["id"] = id; resp["status"] = "ok";
  simple_json::Value result = simple_json::object();
  result["ok"] = true;
  result["command"] = command;
  result["templateName"] = templateName;
  result["paramValue"] = paramValue;
  result["broadcast"] = dispatchResult["broadcast"];
  result["requestedCount"] = dispatchResult["requestedCount"];
  result["targetCount"] = dispatchResult["targetCount"];
  result["successCount"] = dispatchResult["successCount"];
  result["failedCount"] = dispatchResult["failedCount"];
  result["targets"] = dispatchResult["targets"];
  result["results"] = dispatchResult["results"];
  result["requestedResults"] = dispatchResult["requestedResults"];
  result["summary"] = std::string("requested sensor battery query: ") + command;
  resp["result"] = result;
  std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_send_sensor_at_command(const std::string& id, const simple_json::Value& params){
  std::vector<uint8_t> payload;
  std::string normalizedCommand;
  std::string normalizedTemplate;
  std::string normalizedParam;
  uint64_t parsedParamValue = 0;
  bool usedStructuredParams = false;

  if (params.contains("templateName")) {
    const std::string templateName = params["templateName"].as_string();
    uint64_t paramValue = 0;
    std::string parsedParamToken = "0";
    if (params.contains("paramValue") && !try_read_json_u64(params["paramValue"], &paramValue, &parsedParamToken)) {
      simple_json::Value resp = simple_json::object();
      resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
      simple_json::Value err = simple_json::object(); err["code"] = "invalid_at_param_value";
      resp["error"] = err;
      std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
      return;
    }
    if (params.contains("param") && !params.contains("paramValue") && !try_read_json_u64(params["param"], &paramValue, &parsedParamToken)) {
      simple_json::Value resp = simple_json::object();
      resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
      simple_json::Value err = simple_json::object(); err["code"] = "invalid_at_param_value";
      resp["error"] = err;
      std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
      return;
    }
    usedStructuredParams = true;
    parsedParamValue = paramValue;
    if (!build_at_command_packet_parts(templateName, paramValue, &payload, &normalizedCommand, &normalizedTemplate, &normalizedParam)) {
      simple_json::Value resp = simple_json::object();
      resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
      simple_json::Value err = simple_json::object(); err["code"] = "invalid_at_template_name"; err["message"] = templateName;
      resp["error"] = err;
      std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
      return;
    }
  } else {
    const std::string rawCommand = params.contains("command") ? params["command"].as_string() : std::string();
    if (!build_at_command_packet(rawCommand, &payload, &normalizedCommand)) {
      simple_json::Value resp = simple_json::object();
      resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
      simple_json::Value err = simple_json::object(); err["code"] = "invalid_at_command"; err["message"] = rawCommand;
      resp["error"] = err;
      std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
      return;
    }
    const std::string::size_type spacePos = normalizedCommand.find(' ');
    normalizedTemplate = (spacePos == std::string::npos) ? normalizedCommand : normalizedCommand.substr(0, spacePos);
    normalizedParam = (spacePos == std::string::npos) ? std::string("0") : normalizedCommand.substr(spacePos + 1);
    // Legacy command text is already normalized by build_at_command_packet;
    // parse the numeric token again so SLPC receives the same packed value as
    // structured callers.
    if (spacePos == std::string::npos) {
      parsedParamValue = 0;
    } else {
      (void)parse_u64_token(normalizedCommand.substr(spacePos + 1), &parsedParamValue);
    }
  }

  std::vector<std::string> requestedTargets;
  if (params.contains("targets")) {
    try {
      for (const auto& value : params["targets"].as_array()) {
        const std::string token = value.as_string();
        if (!token.empty()) requestedTargets.push_back(token);
      }
    } catch(...) {}
  }
  if (params.contains("target")) {
    const std::string token = params["target"].as_string();
    if (!token.empty()) requestedTargets.push_back(token);
  }
  const bool applyToAll = params.contains("applyToAll") && params["applyToAll"].as_bool();
  int delayMs = 5;
  if (params.contains("delay_ms")) {
    int parsedDelayMs = delayMs;
    if (try_read_json_int(params["delay_ms"], &parsedDelayMs)) delayMs = parsedDelayMs;
    if (delayMs < 0) delayMs = 0;
  }
  if (normalizedTemplate == "AT+SLPC") {
    act_send_slpc_command(id, parsedParamValue, payload, requestedTargets, applyToAll,
                          delayMs, normalizedCommand, normalizedTemplate, normalizedParam);
    return;
  }
  const bool isSdUploadCommand = payload.size() >= 19 &&
      payload[0]=='A' && payload[1]=='T' && payload[2]=='+' && payload[3]==0x00 &&
      payload[4]=='F' && payload[5]=='I' && payload[6]=='L' && payload[7]=='E' &&
      payload[16]=='E' && payload[17]=='A' && payload[18]=='T' && payload[15]==0x1F &&
      std::all_of(payload.begin()+8, payload.begin()+15, [](uint8_t v){ return v == 0xFF; });
  if (isSdUploadCommand) {
    std::vector<std::string> sdTargets;
    if (applyToAll || requestedTargets.empty()) {
      std::lock_guard<std::mutex> lk(map_mtx_);
      for (const auto& entry : sensors_conns_) sdTargets.push_back(entry.first);
    } else {
      for (const auto& token : requestedTargets) {
        std::string uuidSuffix; bool remapped = false;
        const std::string resolved = resolve_sensor_target_ip(token, &uuidSuffix, &remapped);
        if (!resolved.empty() && std::find(sdTargets.begin(), sdTargets.end(), resolved) == sdTargets.end()) sdTargets.push_back(resolved);
      }
    }
    if (!sdTargets.empty()) prearm_sd_upload_sessions(sdTargets);
    publish_sd_upload_log("", "START_RX",
                          "legacy AT+FILE upload command received targets=" + std::to_string(sdTargets.size()));
  }
  simple_json::Value dispatchResult = dispatch_sensor_command(payload, requestedTargets, applyToAll, delayMs, "sensors");

  if (normalizedTemplate == "AT+BAT") {
    std::ostringstream batteryLog;
    batteryLog << "[BAT] query dispatched: broadcast=" << (applyToAll ? "true" : "false")
               << " requested=" << static_cast<int>(dispatchResult["requestedCount"].as_number())
               << " targets=" << static_cast<int>(dispatchResult["targetCount"].as_number())
               << " success=" << static_cast<int>(dispatchResult["successCount"].as_number())
               << " failed=" << static_cast<int>(dispatchResult["failedCount"].as_number());
    sb::Logger::info(batteryLog.str());
  }

  if (isSdUploadCommand) {
    try {
      for (const auto& row : dispatchResult["results"].as_array()) {
        const auto& object = row.as_object();
        const std::string target = object.at("ip").as_string();
        const bool ok = object.at("success").as_bool();
        publish_sd_upload_log(target, "START_TX",
                              std::string("legacy AT+FILE command send=") + (ok ? "ok" : "failed"),
                              0, 0, !ok);
      }
    } catch(...) {}
    publish_sd_upload_log("", "START_DONE", "legacy AT+FILE dispatch completed");
  }

  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response"; resp["id"] = id; resp["status"] = "ok";
  simple_json::Value result = simple_json::object();
  result["ok"] = true;
  result["command"] = normalizedCommand;
  result["templateName"] = normalizedTemplate;
  result["paramValue"] = normalizedParam;
  result["inputMode"] = usedStructuredParams ? "structured" : "legacy_command";
  result["broadcast"] = dispatchResult["broadcast"];
  result["requestedCount"] = dispatchResult["requestedCount"];
  result["targetCount"] = dispatchResult["targetCount"];
  result["successCount"] = dispatchResult["successCount"];
  result["failedCount"] = dispatchResult["failedCount"];
  result["targets"] = dispatchResult["targets"];
  result["results"] = dispatchResult["results"];
  result["requestedResults"] = dispatchResult["requestedResults"];
  result["summary"] = std::string("requested sensor AT command: ") + normalizedCommand;
  resp["result"] = result;
  std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_send_slpc_command(const std::string& id,
                                               uint64_t packed_param,
                                               const std::vector<uint8_t>& payload,
                                               const std::vector<std::string>& requested_targets,
                                               bool apply_to_all,
                                               int delay_ms,
                                               const std::string& normalized_command,
                                               const std::string& normalized_template,
                                               const std::string& normalized_param) {
  const uint32_t wakeupAfterSleep = static_cast<uint32_t>(packed_param & 0xFFFFFFFFULL);
  const uint32_t sleepAfterBoot = static_cast<uint32_t>((packed_param >> 32) & 0xFFFFFFFFULL);

  auto send_error = [this, &id](const std::string& code, const std::string& message) {
    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response";
    resp["id"] = id;
    resp["status"] = "error";
    simple_json::Value err = simple_json::object();
    err["code"] = code;
    err["message"] = message;
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
  };

  if (sleepAfterBoot != 0u && sleepAfterBoot < 60u) {
    send_error("invalid_slpc_sleep_after_boot",
               "SLPC 的自动睡眠倒计时只能为 0 或不少于 60 秒");
    sb::Logger::warn("[SLPC] rejected locally: sleep_after_boot_s="
                     + std::to_string(sleepAfterBoot));
    return;
  }
  if (payload.size() != 19u) {
    send_error("invalid_slpc_payload", "SLPC 帧长度必须为 19 字节");
    return;
  }

  struct TargetResult {
    std::string ip;
    bool sent{false};
    bool confirmed{false};
    bool disconnected{false};
    int attempts{0};
    uint64_t errorCode{0};
    uint32_t receivedWakeup{0};
    uint32_t receivedSleep{0};
    std::string state;
    std::string message;
  };

  std::vector<std::string> targetIps;
  simple_json::Value requestedResults = simple_json::array();
  auto addTarget = [&targetIps](const std::string& ip) {
    if (!ip.empty() && std::find(targetIps.begin(), targetIps.end(), ip) == targetIps.end()) {
      targetIps.push_back(ip);
    }
  };

  if (apply_to_all || requested_targets.empty()) {
    std::lock_guard<std::mutex> lk(map_mtx_);
    for (const auto& entry : sensors_conns_) addTarget(entry.first);
  } else {
    for (const auto& token : requested_targets) {
      std::string uuidSuffix;
      bool remapped = false;
      const std::string resolved = resolve_sensor_target_ip(token, &uuidSuffix, &remapped);
      bool sendable = false;
      simple_json::Value detail = describe_sensor_target(token, resolved, uuidSuffix, remapped, &sendable);
      if (sendable && !resolved.empty()) {
        detail["target"] = resolved;
        addTarget(resolved);
      }
      requestedResults.as_array().push_back(detail);
    }
  }

  for (const auto& ip : targetIps) {
    if (apply_to_all || requested_targets.empty()) {
      simple_json::Value detail = simple_json::object();
      detail["requested"] = ip;
      detail["requestedKind"] = "ip";
      detail["target"] = ip;
      detail["found"] = true;
      detail["connected"] = true;
      requestedResults.as_array().push_back(detail);
    }
  }

  auto errorName = [](uint64_t code) -> std::string {
    switch (code) {
      case 1: return "invalid_sleep_countdown";
      case 2: return "nvs_failure";
      case 3: return "sleep_timer_create_failure";
      case 4: return "sleep_timer_start_stop_failure";
      case 5: return "deep_sleep_already_started";
      default: return "unknown_device_error";
    }
  };

  auto runOne = [this, &payload, wakeupAfterSleep, sleepAfterBoot, errorName](const std::string& ip) {
    TargetResult out;
    out.ip = ip;
    constexpr int kMaxAttempts = 3;
    constexpr auto kReplyTimeout = std::chrono::seconds(5);
    constexpr auto kRetryDelay = std::chrono::seconds(1);

    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
      if (stopping_.load()) {
        out.state = "unknown_stopping";
        out.message = "backend 正在停止";
        break;
      }

      const uint64_t sessionId = current_sensor_session(ip);
      {
        std::lock_guard<std::mutex> lk(slpc_mtx_);
        auto& pending = slpc_pending_[ip];
        if (pending.active) {
          out.state = "busy";
          out.message = "该设备已有 SLPC 请求正在等待确认";
          out.attempts = attempt - 1;
          return out;
        }
        pending = SlpcPending{};
        pending.active = true;
        pending.expected_wakeup_s = wakeupAfterSleep;
        pending.expected_sleep_s = sleepAfterBoot;
        pending.session_id = sessionId;
        pending.attempt = attempt;
      }

      out.attempts = attempt;
      out.sent = tx_send_to_device("sensors", ip, payload);
      if (!out.sent) {
        std::lock_guard<std::mutex> lk(slpc_mtx_);
        auto it = slpc_pending_.find(ip);
        if (it != slpc_pending_.end() && it->second.session_id == sessionId) slpc_pending_.erase(it);
        out.state = "send_failed";
        out.message = "设备在线状态发生变化，SLPC 发送失败";
        return out;
      }

      sb::Logger::info("[SLPC] sent ip=" + ip + " attempt=" + std::to_string(attempt)
                       + " sleep_after_boot_s=" + std::to_string(sleepAfterBoot)
                       + " wakeup_after_sleep_s=" + std::to_string(wakeupAfterSleep));

      SlpcPending reply;
      bool timedOut = false;
      {
        std::unique_lock<std::mutex> lk(slpc_mtx_);
        const bool notified = slpc_cv_.wait_for(lk, kReplyTimeout, [this, &ip] {
          const auto it = slpc_pending_.find(ip);
          return stopping_.load() || it == slpc_pending_.end() || it->second.done;
        });
        auto it = slpc_pending_.find(ip);
        if (it != slpc_pending_.end()) {
          reply = it->second;
          timedOut = !notified && !reply.done;
          slpc_pending_.erase(it);
        } else {
          timedOut = !notified;
        }
      }

      if (stopping_.load()) {
        out.state = "unknown_stopping";
        out.message = "backend 在等待 SLPC 回复时停止";
        return out;
      }
      if (timedOut) {
        sb::Logger::warn("[SLPC] reply timeout ip=" + ip + " attempt=" + std::to_string(attempt));
        if (attempt < kMaxAttempts) {
          std::this_thread::sleep_for(kRetryDelay);
          continue;
        }
        out.state = "unknown_timeout";
        out.message = "5 秒内未收到有效 SLPC 回复，已达到最大重试次数，结果未知";
        return out;
      }

      out.receivedWakeup = reply.received_wakeup_s;
      out.receivedSleep = reply.received_sleep_s;
      out.errorCode = reply.error_code;
      out.disconnected = reply.disconnected;
      if (reply.disconnected) {
        out.state = "unknown_disconnected";
        out.message = "设备在收到回复前断开连接，结果未知";
        return out;
      }
      if (reply.success) {
        out.confirmed = true;
        out.state = "confirmed";
        out.message = "设备已保存并启用 SLPC 配置";
        return out;
      }

      out.state = "device_error";
      out.message = "设备返回错误码 " + std::to_string(reply.error_code)
                  + " (" + errorName(reply.error_code) + ")";
      if (reply.error_code == 1u || reply.error_code == 5u) return out;
      if ((reply.error_code == 2u || reply.error_code == 3u || reply.error_code == 4u)
          && attempt < kMaxAttempts) {
        std::this_thread::sleep_for(kRetryDelay);
        continue;
      }
      return out;
    }
    if (out.state.empty()) {
      out.state = "unknown";
      out.message = "SLPC 结果未知";
    }
    return out;
  };

  std::vector<TargetResult> targetResults(targetIps.size());
  std::vector<std::thread> workers;
  workers.reserve(targetIps.size());
  for (size_t index = 0; index < targetIps.size(); ++index) {
    workers.emplace_back([&, index] { targetResults[index] = runOne(targetIps[index]); });
    if (delay_ms > 0 && index + 1u < targetIps.size()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
  }
  for (auto& worker : workers) {
    if (worker.joinable()) worker.join();
  }

  simple_json::Value results = simple_json::array();
  int successCount = 0;
  int failedCount = 0;
  int unknownCount = 0;
  int sentCount = 0;
  for (const auto& row : targetResults) {
    simple_json::Value item = simple_json::object();
    item["ip"] = row.ip;
    item["success"] = row.confirmed;
    item["sent"] = row.sent;
    item["confirmed"] = row.confirmed;
    item["state"] = row.state;
    item["message"] = row.message;
    item["attempts"] = row.attempts;
    item["sleep_after_boot_s"] = static_cast<double>(sleepAfterBoot);
    item["wakeup_after_sleep_s"] = static_cast<double>(wakeupAfterSleep);
    item["received_sleep_after_boot_s"] = static_cast<double>(row.receivedSleep);
    item["received_wakeup_after_sleep_s"] = static_cast<double>(row.receivedWakeup);
    if (row.errorCode != 0u) {
      item["error_code"] = static_cast<double>(row.errorCode);
      item["error_name"] = errorName(row.errorCode);
    }
    if (row.sent) ++sentCount;
    if (row.confirmed) ++successCount;
    else {
      ++failedCount;
      if (row.state.rfind("unknown", 0) == 0) ++unknownCount;
    }
    results.as_array().push_back(item);
  }

  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response";
  resp["id"] = id;
  resp["status"] = (!targetResults.empty() && failedCount == 0) ? "ok" : "error";
  simple_json::Value result = simple_json::object();
  result["ok"] = (!targetResults.empty() && failedCount == 0);
  result["slpc"] = true;
  result["command"] = normalized_command;
  result["templateName"] = normalized_template;
  result["paramValue"] = normalized_param;
  result["sleep_after_boot_s"] = static_cast<double>(sleepAfterBoot);
  result["wakeup_after_sleep_s"] = static_cast<double>(wakeupAfterSleep);
  result["count_total"] = static_cast<double>(targetResults.size());
  result["count_success"] = static_cast<double>(successCount);
  result["count_failed"] = static_cast<double>(failedCount);
  result["count_unknown"] = static_cast<double>(unknownCount);
  result["sent_count"] = static_cast<double>(sentCount);
  result["targets"] = requestedResults;
  result["results"] = results;
  result["requestedResults"] = requestedResults;
  result["summary"] = "SLPC device confirmation completed";
  resp["result"] = result;
  if (failedCount > 0) {
    simple_json::Value err = simple_json::object();
    err["code"] = "slpc_confirmation_failed";
    err["message"] = "部分或全部设备未确认 SLPC 配置";
    resp["error"] = err;
  }
  {
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
  }
}

void SplitBackendServer::act_send_sensor_config(const std::string& id, const simple_json::Value& params){
  std::vector<uint8_t> payload;
  simple_json::Value normalizedConfig = simple_json::object();
  if (!build_sensor_config_packet(params, &payload, &normalizedConfig)) {
    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
    simple_json::Value err = simple_json::object(); err["code"] = "invalid_sensor_config_payload";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }

  std::vector<std::string> requestedTargets;
  if (params.contains("targets")) {
    try {
      for (const auto& value : params["targets"].as_array()) {
        const std::string token = value.as_string();
        if (!token.empty()) requestedTargets.push_back(token);
      }
    } catch(...) {}
  }
  if (params.contains("target")) {
    const std::string token = params["target"].as_string();
    if (!token.empty()) requestedTargets.push_back(token);
  }
  const bool applyToAll = params.contains("applyToAll") && params["applyToAll"].as_bool();
  int delayMs = 5;
  if (params.contains("delay_ms")) {
    int parsedDelayMs = delayMs;
    if (try_read_json_int(params["delay_ms"], &parsedDelayMs)) delayMs = parsedDelayMs;
    if (delayMs < 0) delayMs = 0;
  }

  simple_json::Value dispatchResult = dispatch_sensor_command(payload, requestedTargets, applyToAll, delayMs, "sensors");

  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response"; resp["id"] = id; resp["status"] = "ok";
  simple_json::Value result = simple_json::object();
  result["ok"] = true;
  result["config"] = normalizedConfig;
  result["broadcast"] = dispatchResult["broadcast"];
  result["requestedCount"] = dispatchResult["requestedCount"];
  result["targetCount"] = dispatchResult["targetCount"];
  result["successCount"] = dispatchResult["successCount"];
  result["failedCount"] = dispatchResult["failedCount"];
  result["targets"] = dispatchResult["targets"];
  result["results"] = dispatchResult["results"];
  result["requestedResults"] = dispatchResult["requestedResults"];
  result["summary"] = result["broadcast"].as_bool()
    ? std::string("requested sensor config for all online sensors")
    : std::string("requested sensor config for ") + std::to_string((int)dispatchResult["targetCount"].as_number()) + " sensors";
  resp["result"] = result;
  std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_set_sensor_trigger_mode(const std::string& id, const simple_json::Value& params){
  uint64_t rawValue = 0;
  if (!params.contains("value") || !try_read_json_u64(params["value"], &rawValue)) {
    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
    simple_json::Value err = simple_json::object(); err["code"] = "invalid_sensor_trigger_value";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }
  if (rawValue > 0xFFFFFFFFull) {
    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
    simple_json::Value err = simple_json::object(); err["code"] = "invalid_sensor_trigger_value";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }

  const std::string rawMode = params.contains("mode") ? params["mode"].as_string() : std::string();
  std::vector<uint8_t> payload;
  std::string normalizedMode;
  uint32_t normalizedValue = 0;
  if (!build_set_trigger_mode_packet(rawMode,
                                     static_cast<uint32_t>(rawValue),
                                     &payload,
                                     &normalizedMode,
                                     &normalizedValue)) {
    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
    simple_json::Value err = simple_json::object(); err["code"] = "invalid_sensor_trigger_mode";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }

  std::vector<std::string> requestedTargets;
  if (params.contains("targets")) {
    try {
      for (const auto& value : params["targets"].as_array()) {
        const std::string token = value.as_string();
        if (!token.empty()) requestedTargets.push_back(token);
      }
    } catch(...) {}
  }
  if (params.contains("target")) {
    const std::string token = params["target"].as_string();
    if (!token.empty()) requestedTargets.push_back(token);
  }
  const bool applyToAll = params.contains("applyToAll") && params["applyToAll"].as_bool();
  int delayMs = 5;
  if (params.contains("delay_ms")) {
    int parsedDelayMs = delayMs;
    if (try_read_json_int(params["delay_ms"], &parsedDelayMs)) delayMs = parsedDelayMs;
    if (delayMs < 0) delayMs = 0;
  }

  simple_json::Value dispatchResult = dispatch_sensor_command(payload, requestedTargets, applyToAll, delayMs, "sensors");

  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response"; resp["id"] = id; resp["status"] = "ok";
  simple_json::Value result = simple_json::object();
  result["ok"] = true;
  result["mode"] = normalizedMode;
  result["value"] = static_cast<double>(normalizedValue);
  result["broadcast"] = dispatchResult["broadcast"];
  result["requestedCount"] = dispatchResult["requestedCount"];
  result["targetCount"] = dispatchResult["targetCount"];
  result["successCount"] = dispatchResult["successCount"];
  result["failedCount"] = dispatchResult["failedCount"];
  result["targets"] = dispatchResult["targets"];
  result["results"] = dispatchResult["results"];
  result["requestedResults"] = dispatchResult["requestedResults"];
  result["summary"] = dispatchResult["broadcast"].as_bool()
    ? std::string("requested sensor trigger mode for all online sensors")
    : std::string("requested sensor trigger mode for ") + std::to_string((int)dispatchResult["targetCount"].as_number()) + " sensors";
  resp["result"] = result;
  std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_set_sensor_uuid(const std::string& id, const simple_json::Value& params){
  const bool exactIp = params.contains("exact_ip") && params["exact_ip"].as_bool();
  std::vector<std::pair<std::string, std::string>> assignments;
  if (params.contains("assignments")) {
    try {
      for (const auto& item : params["assignments"].as_array()) {
        const auto& object = item.as_object();
        const std::string target = object.at("target").as_string();
        std::string uuidValue;
        auto itUuid = object.find("uuid");
        if (itUuid != object.end()) uuidValue = itUuid->second.as_string();
        else {
          auto itUuid6 = object.find("uuid6");
          if (itUuid6 != object.end()) uuidValue = itUuid6->second.as_string();
        }
        if (!target.empty() && !uuidValue.empty()) assignments.emplace_back(target, uuidValue);
      }
    } catch (...) {
      assignments.clear();
    }
  }

  std::string singleUuidValue;
  if (params.contains("uuid")) singleUuidValue = params["uuid"].as_string();
  else if (params.contains("uuid6")) singleUuidValue = params["uuid6"].as_string();

  if (assignments.empty() && !singleUuidValue.empty()) {
    std::vector<std::string> requestedTargets;
    if (params.contains("targets")) {
      try {
        for (const auto& value : params["targets"].as_array()) {
          const std::string token = value.as_string();
          if (!token.empty()) requestedTargets.push_back(token);
        }
      } catch(...) {}
    }
    if (params.contains("target")) {
      const std::string token = params["target"].as_string();
      if (!token.empty()) requestedTargets.push_back(token);
    }
    const bool applyToAll = params.contains("applyToAll") && params["applyToAll"].as_bool();
    if (applyToAll && requestedTargets.empty()) {
      std::lock_guard<std::mutex> mapLk(map_mtx_);
      for (const auto& entry : sensors_conns_) requestedTargets.push_back(entry.first);
    }
    for (const auto& target : requestedTargets) assignments.emplace_back(target, singleUuidValue);
  }

  if (assignments.empty()) {
    simple_json::Value resp = simple_json::object();
    resp["kind"] = "response"; resp["id"] = id; resp["status"] = "error";
    simple_json::Value err = simple_json::object(); err["code"] = "missing_sensor_uuid_assignments";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }

  int delayMs = 5;
  if (params.contains("delay_ms")) {
    int parsedDelayMs = delayMs;
    if (try_read_json_int(params["delay_ms"], &parsedDelayMs)) delayMs = parsedDelayMs;
    if (delayMs < 0) delayMs = 0;
  }

  simple_json::Value resultItems = simple_json::array();
  simple_json::Value normalizedAssignments = simple_json::array();
  int successCount = 0;
  for (size_t index = 0; index < assignments.size(); ++index) {
    const std::string requestedTarget = assignments[index].first;
    std::string normalizedUuid;
    std::string compatibilitySuffix;
    std::string inputMode;
    std::vector<uint8_t> payload;
    bool packetOk = build_set_uuid_packet(assignments[index].second, &payload, &normalizedUuid, &compatibilitySuffix, &inputMode);

    simple_json::Value normalizedItem = simple_json::object();
    normalizedItem["target"] = requestedTarget;
    normalizedItem["uuid"] = packetOk ? normalizedUuid : trim_ascii_space(assignments[index].second);
    if (!compatibilitySuffix.empty()) normalizedItem["uuid_suffix"] = compatibilitySuffix;
    if (!inputMode.empty()) normalizedItem["inputMode"] = inputMode;
    normalizedAssignments.as_array().push_back(normalizedItem);

    simple_json::Value itemResult = simple_json::object();
    itemResult["requested_target"] = requestedTarget;
    itemResult["uuid"] = normalizedItem["uuid"];
    if (!compatibilitySuffix.empty()) itemResult["uuid_suffix"] = compatibilitySuffix;
    if (!inputMode.empty()) itemResult["inputMode"] = inputMode;

    if (!packetOk) {
      itemResult["success"] = false;
      itemResult["error"] = "invalid_uuid_value";
      itemResult["error_code"] = "invalid_uuid_value";
      itemResult["error_message"] = "UUID 值无效，必须是旧 6 位格式或新的文本 UUID";
      resultItems.as_array().push_back(itemResult);
      continue;
    }

    std::string uuidSuffix;
    bool remapped = false;
    const std::string targetIp = exactIp ? requestedTarget
        : resolve_sensor_target_ip(requestedTarget, &uuidSuffix, &remapped);
    bool sendable = false;
    simple_json::Value targetDetail = describe_sensor_target(requestedTarget, targetIp, uuidSuffix, remapped, &sendable);
    try {
      const simple_json::Object& detailObject = targetDetail.as_object();
      for (const auto& kv : detailObject) itemResult[kv.first] = kv.second;
    } catch(...) {}

    bool ok = false;
    if (sendable) ok = tx_send_to_device("sensors", targetIp, payload, exactIp);
    itemResult["target"] = targetIp;
    itemResult["success"] = ok;
    itemResult["remapped"] = remapped;
    if (!uuidSuffix.empty()) itemResult["uuid_suffix"] = uuidSuffix;
    if (!sendable) {
      try { itemResult["error"] = itemResult.as_object().at("error_code"); } catch(...) {}
    } else if (!ok) {
      itemResult["error"] = "send_failed";
      itemResult["error_code"] = "send_failed";
      itemResult["error_message"] = "设备在线，但 UUID 设置指令发送失败";
    }
    resultItems.as_array().push_back(itemResult);
    if (ok) ++successCount;
    if (delayMs > 0 && index + 1 < assignments.size()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    }
  }

  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response"; resp["id"] = id; resp["status"] = "ok";
  simple_json::Value result = simple_json::object();
  result["ok"] = true;
  result["assignments"] = normalizedAssignments;
  result["targetCount"] = static_cast<double>(assignments.size());
  result["successCount"] = static_cast<double>(successCount);
  result["results"] = resultItems;
  result["summary"] = std::string("requested UUID update for ") + std::to_string(assignments.size()) + " sensors";
  resp["result"] = result;
  std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_send_raw(const std::string& id, const simple_json::Value& params){
  const std::string originalIp = params["ip"].as_string();
  std::string channel = "sensors";
  if (params.contains("channel")) channel = params["channel"].as_string();
  std::string uuidSuffix;
  bool remapped = false;
  const bool exactIp = params.contains("exact_ip") && params["exact_ip"].as_bool();
  std::string ip = (channel == "sensors" && !exactIp) ? resolve_sensor_target_ip(originalIp, &uuidSuffix, &remapped) : originalIp;
  auto bytes = base64::decode(params["payload"].as_string());
  const bool isSdUploadCommand = channel == "sensors" && bytes.size() >= 19 &&
      bytes[0]=='A' && bytes[1]=='T' && bytes[2]=='+' && bytes[3]==0x00 &&
      bytes[4]=='F' && bytes[5]=='I' && bytes[6]=='L' && bytes[7]=='E' &&
      bytes[16]=='E' && bytes[17]=='A' && bytes[18]=='T' && bytes[15]==0x1F &&
      std::all_of(bytes.begin()+8, bytes.begin()+15, [](uint8_t v){ return v == 0xFF; });
  if (isSdUploadCommand && !ip.empty()) {
    prearm_sd_upload_sessions(std::vector<std::string>{ip});
    publish_sd_upload_log(ip, "START_RX", "legacy AT+FILE upload command received");
  }
  bool ok = tx_send_to_device(channel, ip, bytes, exactIp);
  if (isSdUploadCommand) {
    publish_sd_upload_log(ip, "START_TX",
                          std::string("legacy AT+FILE command send=") + (ok ? "ok" : "failed"),
                          0, 0, !ok);
  }
  if (remapped) {
    try {
      std::ostringstream oss;
      oss << "[route] send_raw target remapped " << originalIp << " -> " << ip;
      if (!uuidSuffix.empty()) oss << " (uuid=" << uuidSuffix << ")";
      sb::Logger::info(oss.str());

      simple_json::Value ev = simple_json::object();
      ev["kind"] = "event";
      ev["event"] = "status_line";
      ev["data"] = simple_json::object();
      ev["data"]["text"] = oss.str();
      push_event(ev);
    } catch(...){ }
  }
  // 特例：AT+FILE 0x1FFF —— 单设备发送后提示并准备统计
  if (ok && !isSdUploadCommand && bytes.size() >= 19 && bytes[0]=='A' && bytes[1]=='T' && bytes[2]=='+' && bytes[3]==0x00 &&
      bytes[4]=='F' && bytes[5]=='I' && bytes[6]=='L' && bytes[7]=='E' &&
      bytes[16]=='E' && bytes[17]=='A' && bytes[18]=='T') {
    bool argMatch = true;
    for (int i=0;i<7;++i){ if (bytes[8+i] != (uint8_t)0xFF) { argMatch=false; break; } }
    if (argMatch && bytes[15] == (uint8_t)0x1F){
      prearm_sd_upload_sessions(std::vector<std::string>{ip});
      try{
        simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object();
        ev["data"]["text"] = std::string("[SD] 已发送 AT+FILE(0x1FFF) 到 ") + device_label(ip) + ", 等待设备确认并开始保存";
        push_event(ev);
      }catch(...){ }
    }
  }
  simple_json::Value resp = simple_json::object();
  resp["kind"]="response"; resp["id"]=id; resp["status"]= ok?"ok":"error";
  simple_json::Value result = simple_json::object();
  result["ip"] = ip;
  result["requested_ip"] = originalIp;
  result["remapped"] = remapped;
  if (!uuidSuffix.empty()) result["uuid_suffix"] = uuidSuffix;
  resp["result"] = result;
  std::lock_guard<std::mutex> lk2(ctrl_mtx_);
  if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_broadcast_raw(const std::string& id, const simple_json::Value& params){
  std::string channel="sensors"; if (params.contains("channel")) channel=params["channel"].as_string();
  auto bytes = base64::decode(params["payload"].as_string());
  int delay_ms = 5; // default small delay to avoid burst congestion
  if (params.contains("delay_ms")) {
    try { delay_ms = std::stoi(params["delay_ms"].as_string()); }
    catch(...){}
    if (delay_ms < 0) delay_ms = 0;
  }
  int retry_attempts = 2; int retry_delay_ms = std::max(delay_ms, 10); // defaults: two retries for high fan-out delivery
  if (params.contains("retry_attempts")) { try{ retry_attempts = std::stoi(params["retry_attempts"].as_string()); }catch(...){} }
  if (params.contains("retry_delay_ms")) { try{ retry_delay_ms = std::stoi(params["retry_delay_ms"].as_string()); }catch(...){} }
  const bool isSdUploadCommand = channel == "sensors" && bytes.size() >= 19 &&
      bytes[0]=='A' && bytes[1]=='T' && bytes[2]=='+' && bytes[3]==0x00 &&
      bytes[4]=='F' && bytes[5]=='I' && bytes[6]=='L' && bytes[7]=='E' &&
      bytes[16]=='E' && bytes[17]=='A' && bytes[18]=='T' && bytes[15]==0x1F &&
      std::all_of(bytes.begin()+8, bytes.begin()+15, [](uint8_t v){ return v == 0xFF; });
  if (isSdUploadCommand) {
    std::vector<std::string> sdTargets;
    { std::lock_guard<std::mutex> lk(map_mtx_); for (const auto& entry : sensors_conns_) sdTargets.push_back(entry.first); }
    if (!sdTargets.empty()) prearm_sd_upload_sessions(sdTargets);
    publish_sd_upload_log("", "START_RX",
                          "legacy AT+FILE broadcast received targets=" + std::to_string(sdTargets.size()));
  }
  simple_json::Value results = tx_broadcast_collect(channel, bytes, delay_ms);
  // Retry on failed ones if requested
  for (int att=0; att<retry_attempts; ++att){
    std::vector<std::string> failedIps;
    try{
      for (const auto &e : results.as_array()){
        bool ok=false; try{ ok = e.as_object().at("success").as_bool(); }catch(...){ }
        if (!ok){ try{ failedIps.push_back(e.as_object().at("ip").as_string()); }catch(...){ }
        }
      }
    }catch(...){ }
    if (failedIps.empty()) break;
    // resend only to failed IPs
    simple_json::Value retryRes = tx_send_list_collect(channel, bytes, failedIps, retry_delay_ms);
    // merge: mark success true if any attempt succeeded
    try{
      for (auto &baseE : results.as_array()){
        std::string ip; try{ ip = baseE.as_object().at("ip").as_string(); }catch(...){ }
        for (const auto &rE : retryRes.as_array()){
          std::string rip; bool rok=false; try{ rip = rE.as_object().at("ip").as_string(); rok = rE.as_object().at("success").as_bool(); }catch(...){ }
          if (rip == ip && rok){ baseE.as_object()["success"] = true; break; }
        }
      }
    }catch(...){ }
  }
  // 统计成功/失败数量用于反馈
  if (isSdUploadCommand) {
    try {
      for (const auto& row : results.as_array()) {
        const auto& object = row.as_object();
        const std::string target = object.at("ip").as_string();
        const bool ok = object.at("success").as_bool();
        publish_sd_upload_log(target, "START_TX",
                              std::string("legacy AT+FILE broadcast send=") + (ok ? "ok" : "failed"),
                              0, 0, !ok);
      }
    } catch(...) {}
    publish_sd_upload_log("", "START_DONE", "legacy AT+FILE broadcast completed");
  }
  int total = 0, success = 0, failed = 0;
  try{
    for (const auto &e : results.as_array()){ ++total; bool ok = false; try{ ok = e.as_object().at("success").as_bool(); }catch(...){ }
      if (ok) ++success; else ++failed; }
  }catch(...){ }
  // 特例：AT+FILE 0x1FFF —— 群发提示
  if (!isSdUploadCommand && bytes.size() >= 19 && bytes[0]=='A' && bytes[1]=='T' && bytes[2]=='+' && bytes[3]==0x00 &&
      bytes[4]=='F' && bytes[5]=='I' && bytes[6]=='L' && bytes[7]=='E' &&
      bytes[16]=='E' && bytes[17]=='A' && bytes[18]=='T') {
    bool argMatch = true; for (int i=0;i<7;++i){ if (bytes[8+i] != (uint8_t)0xFF) { argMatch=false; break; } }
    if (argMatch && bytes[15] == (uint8_t)0x1F){
      std::vector<std::string> successIps;
      try {
        for (const auto& e : results.as_array()) {
          bool ok = false;
          std::string successIp;
          try {
            ok = e.as_object().at("success").as_bool();
            successIp = e.as_object().at("ip").as_string();
          } catch(...) {}
          if (ok && !successIp.empty()) successIps.push_back(successIp);
        }
      } catch(...) {}
      prearm_sd_upload_sessions(successIps);
      try{ simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object();
            ev["data"]["text"] = std::string("[SD] 群发 AT+FILE(0x1FFF)，等待设备确认并开始保存"); push_event(ev);}catch(...){ }
    }
  }
  simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="ok";
  simple_json::Value r=simple_json::object(); r["results"]=results; r["count_total"]= (double)total; r["count_success"]= (double)success; r["count_failed"]= (double)failed; resp["result"]=r;
  std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
}

bool SplitBackendServer::send_sd_protocol_frame(const std::string& ip,
                                                 sdproto::FrameType type,
                                                 uint32_t transfer_id,
                                                 uint32_t sequence,
                                                 const std::vector<uint8_t>& payload) {
  const auto frame = sdproto::build_frame(type, transfer_id, sequence, payload);
  return tx_send_to_device("sensors", ip, frame);
}

void SplitBackendServer::act_sd_upload_start(const std::string& id, const simple_json::Value& params) {
  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response";
  resp["id"] = id;
  try {
    std::vector<std::string> targets;
    if (params.contains("ip")) targets.push_back(params["ip"].as_string());
    if (params.contains("target")) targets.push_back(params["target"].as_string());
    if (params.contains("targets")) {
      for (const auto& value : params["targets"].as_array()) targets.push_back(value.as_string());
    }
    bool applyAll = false;
    if (params.contains("applyToAll")) {
      if (params["applyToAll"].is_bool()) applyAll = params["applyToAll"].as_bool();
      else {
        const std::string value = params["applyToAll"].as_string();
        applyAll = value == "1" || value == "true" || value == "TRUE";
      }
    }
    if (applyAll || targets.empty()) {
      std::lock_guard<std::mutex> lock(map_mtx_);
      for (const auto& entry : sensors_conns_) targets.push_back(entry.first);
    }
    std::vector<std::string> unique;
    for (const auto& target : targets) {
      if (!target.empty() && std::find(unique.begin(), unique.end(), target) == unique.end()) unique.push_back(target);
    }
    constexpr uint32_t packetSize = 15u * 1024u;
    const std::vector<uint8_t> request = build_sd_upload_start_command();
    simple_json::Value results = simple_json::array();
    int success = 0;
    publish_sd_upload_log("", "START_RX",
                          "sd_upload_start request received targets=" + std::to_string(unique.size()));
    for (const auto& target : unique) {
      // Pre-arm before sending the legacy command so liveness/heartbeat
      // handling is already paused when the device stops answering HRT.
      prearm_sd_upload_sessions(std::vector<std::string>{target});
      publish_sd_upload_log(target, "START_TX", "sending legacy AT+FILE upload start command");
      const bool ok = tx_send_to_device("sensors", target, request);
      publish_sd_upload_log(target, "START_TX",
                            std::string("AT+FILE command send=") + (ok ? "ok" : "failed"),
                            0, 0, !ok);
      simple_json::Value item = simple_json::object();
      item["target"] = target;
      item["success"] = ok;
      item["packet_size"] = static_cast<double>(packetSize);
      results.as_array().push_back(item);
      if (ok) ++success;
    }
    resp["status"] = "ok";
    resp["result"] = simple_json::object();
    resp["result"]["results"] = results;
    resp["result"]["count_total"] = static_cast<double>(unique.size());
    resp["result"]["count_success"] = static_cast<double>(success);
    resp["result"]["protocol"] = "manifest_v1_host_profile";
    publish_sd_upload_log("", "START_DONE",
                          "start requests completed success=" + std::to_string(success)
                            + "/" + std::to_string(unique.size()), 0, 0,
                          success != static_cast<int>(unique.size()));
    std::lock_guard<std::mutex> lock(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
  } catch (...) {
    publish_sd_upload_log("", "START_ERROR", "sd_upload_start failed", 0, 0, true);
    resp["status"] = "error";
    resp["error"] = simple_json::object();
    resp["error"]["code"] = "sd_upload_start_failed";
    std::lock_guard<std::mutex> lock(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
  }
}

void SplitBackendServer::act_sd_upload_cancel(const std::string& id, const simple_json::Value& params) {
  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response";
  resp["id"] = id;
  try {
    std::vector<std::string> targets;
    if (params.contains("ip")) targets.push_back(params["ip"].as_string());
    if (params.contains("target")) targets.push_back(params["target"].as_string());
    if (params.contains("targets")) {
      for (const auto& value : params["targets"].as_array()) targets.push_back(value.as_string());
    }
    bool applyAll = false;
    if (params.contains("applyToAll")) {
      if (params["applyToAll"].is_bool()) applyAll = params["applyToAll"].as_bool();
      else {
        const std::string value = params["applyToAll"].as_string();
        applyAll = value == "1" || value == "true" || value == "TRUE";
      }
    }
    if (applyAll || targets.empty()) {
      std::lock_guard<std::mutex> lock(sd_mtx_);
      for (const auto& entry : sd_sessions_) {
        if (entry.second.manifest_mode && (entry.second.pending || entry.second.active)) targets.push_back(entry.first);
      }
    }
    simple_json::Value results = simple_json::array();
    int success = 0;
    publish_sd_upload_log("", "CANCEL_RX", "sd_upload_cancel request received");
    for (const auto& target : targets) {
      uint32_t transferId = 0;
      uint32_t sequence = 1;
      {
        const auto io = sd_io_mutex_for(target);
        std::lock_guard<std::mutex> ioLock(*io);
        std::lock_guard<std::mutex> lock(sd_mtx_);
        auto it = sd_sessions_.find(target);
        if (it != sd_sessions_.end() && it->second.manifest_mode) {
          transferId = it->second.transfer_id;
          sequence = it->second.manifest_next_sequence++;
          it->second.pending = false;
          it->second.active = false;
        }
      }
      const bool ok = transferId != 0 && send_sd_protocol_frame(target, sdproto::FrameType::Cancel,
                                                                 transferId, sequence, {});
      publish_sd_upload_log(target, "CANCEL_TX",
                            std::string("CANCEL send=") + (ok ? "ok" : "failed"),
                            transferId, sequence, !ok);
      simple_json::Value item = simple_json::object();
      item["target"] = target;
      item["success"] = ok;
      item["transfer_id"] = static_cast<double>(transferId);
      results.as_array().push_back(item);
      if (ok) ++success;
    }
    resp["status"] = "ok";
    resp["result"] = simple_json::object();
    resp["result"]["results"] = results;
    resp["result"]["count_total"] = static_cast<double>(targets.size());
    resp["result"]["count_success"] = static_cast<double>(success);
    publish_sd_upload_log("", "CANCEL_DONE",
                          "cancel requests completed success=" + std::to_string(success)
                            + "/" + std::to_string(targets.size()), 0, 0,
                          success != static_cast<int>(targets.size()));
    std::lock_guard<std::mutex> lock(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
  } catch (...) {
    publish_sd_upload_log("", "CANCEL_ERROR", "sd_upload_cancel failed", 0, 0, true);
    resp["status"] = "error";
    resp["error"] = simple_json::object();
    resp["error"]["code"] = "sd_upload_cancel_failed";
    std::lock_guard<std::mutex> lock(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
  }
}

void SplitBackendServer::act_set_options(const std::string& id, const simple_json::Value& params){
  auto read_bool = [](const simple_json::Value& value, bool fallback) {
    if (value.is_bool()) return value.as_bool();
    const std::string text = value.as_string();
    if (text == "true" || text == "1" || text == "on") return true;
    if (text == "false" || text == "0" || text == "off") return false;
    return fallback;
  };
  auto read_int_clamped = [&params](const char* key, int fallback, int minimum, int maximum) {
    if (!params.contains(key)) return fallback;
    try {
      const long long parsed = std::stoll(params[key].as_string());
      return static_cast<int>(std::clamp<long long>(parsed, minimum, maximum));
    } catch (...) {
      return fallback;
    }
  };
  if (params.contains("auto_uuid")) {
    const bool enabled = read_bool(params["auto_uuid"], auto_uuid_on_connect_enabled_.load());
    auto_uuid_on_connect_enabled_.store(enabled);
    if (!enabled) {
      std::lock_guard<std::mutex> lk(tasks_mtx_);
      uuid_tasks_.clear();
    }
  }
  if (params.contains("auto_ntp")) {
    const bool enabled = read_bool(params["auto_ntp"], auto_ntp_after_uuid_enabled_.load());
    auto_ntp_after_uuid_enabled_.store(enabled);
    if (!enabled) {
      {
        std::lock_guard<std::mutex> lk(tasks_mtx_);
        ntp_tasks_.clear();
      }
      std::lock_guard<std::mutex> lk(map_mtx_);
      for (auto& kv : sensors_meta_) kv.second.setNtpRequested(false);
    }
  }
  if (params.contains("auto_sta_status_poll")) {
    auto_sta_status_poll_enabled_.store(
      read_bool(params["auto_sta_status_poll"], auto_sta_status_poll_enabled_.load()));
  }
  if (params.contains("ui_raw_sensor_bytes")) {
    ui_raw_sensor_bytes_enabled_.store(
      read_bool(params["ui_raw_sensor_bytes"], ui_raw_sensor_bytes_enabled_.load()),
      std::memory_order_relaxed);
  }
  if (params.contains("ui_wave_samples")) {
    ui_wave_samples_enabled_.store(
      read_bool(params["ui_wave_samples"], ui_wave_samples_enabled_.load()),
      std::memory_order_relaxed);
  }
  if (params.contains("sensor_dat_frames")) {
    sensor_dat_frame_stream_enabled_.store(
      read_bool(params["sensor_dat_frames"], sensor_dat_frame_stream_enabled_.load()),
      std::memory_order_relaxed);
  }
  ntp_initial_delay_ms_.store(read_int_clamped("ntp_delay_ms", ntp_initial_delay_ms_.load(), 0, 60000));
  // Runtime tuning applies to new connections. Clamp all values before they
  // reach socket APIs so negative input cannot wrap into a huge DWORD timeout.
  keepalive_idle_sec_.store(read_int_clamped("ka_idle", keepalive_idle_sec_.load(), 1, 3600));
  keepalive_interval_sec_.store(read_int_clamped("ka_interval", keepalive_interval_sec_.load(), 1, 3600));
#ifndef _WIN32
  keepalive_probes_.store(read_int_clamped("ka_probes", keepalive_probes_.load(), 1, 20));
#endif
  receive_timeout_ms_.store(read_int_clamped("rcv_timeout_ms", receive_timeout_ms_.load(), 100, 600000));
  aggressive_disconnect_ms_.store(read_int_clamped("aggr_drop_ms", aggressive_disconnect_ms_.load(), 0, 3600000));
  simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="ok";
  std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
}

// ---- OTA UI actions ----
// Caller holds map_mtx_; recheck on every send, including watchdog retries.
bool SplitBackendServer::ota_target_locked(const std::string& ip, const OtaSession& session) {
  if (session.connectionId && current_sensor_session(ip) != session.connectionId) return false;
  if (scope_id_.empty()) return session.targetIdentity.empty() && session.projectEpoch.empty();
  if (session.projectEpoch != scope_epoch_ || session.targetIdentity.empty() || ip.empty()) return false;
  const auto meta = sensors_meta_.find(ip);
  if (meta == sensors_meta_.end() || !meta->second.hasUuid() ||
      uuid_display_text_from_full_hex(meta->second.uuidFull()) != session.targetIdentity) return false;
  const auto suffix = meta->second.uuidSuffix(6);
  return suffix.size() == 6 && scope_member_locked(ip, std::strtoul(suffix.c_str(), nullptr, 16));
}

void SplitBackendServer::act_ota_start(const std::string& id, const simple_json::Value& params){
  // params: ip, firmware_b64, packet_size, slot(1-5), command(optional)
  try{
    const std::string requestedIp = params["ip"].as_string();
    std::string uuidSuffix;
    bool remapped = false;
    OtaSession s;
    const std::string ip = resolve_sensor_target_ip(requestedIp, &uuidSuffix, &remapped, &s.connectionId);
    const std::string b64 = params["firmware_b64"].as_string();
    const size_t chunk = (size_t)std::stoul(params["packet_size"].as_string());
    int slot = 1; try { slot = std::stoi(params["slot"].as_string()); } catch(...){}
    if (slot < 1 || slot > 5) slot = 1;
    s.bin = std::make_shared<const std::vector<uint8_t>>(base64::decode(b64));
    if (s.bin->empty()) throw std::invalid_argument("empty firmware");
    s.chunk = chunk>16? chunk : (5*1024);
    s.sd_slot = (uint8_t)slot;
    s.step1_code_base = 0x01;
    if (params.contains("command")){
      try { s.command = (uint32_t)std::stoul(params["command"].as_string()); } catch(...){}
    }
    const size_t overhead = 4 + 4 + 3; // OTA\0 + idx + EOO
    const size_t dataCap = s.chunk > overhead ? (s.chunk - overhead) : 1;
    s.totalPackets = 1 + static_cast<uint32_t>((s.bin->size() - 1) / dataCap);
    {
      std::lock_guard<std::mutex> guard(map_mtx_);
      if (!scope_id_.empty()) {
        if (remapped || ip != requestedIp) throw std::invalid_argument("OTA target changed");
        s.projectEpoch = scope_epoch_;
        s.targetIdentity = params["target_identity"].as_string();
        if (!ota_target_locked(ip, s)) throw std::invalid_argument("OTA identity changed");
      }
    }
    const bool step1Sent = ota_send_step1(ip, s, true);
    // respond ok
    simple_json::Value resp = simple_json::object();
    resp["kind"]="response"; resp["id"]=id; resp["status"]=step1Sent ? "ok" : "error";
    simple_json::Value r = simple_json::object(); r["ip"]=ip; r["requested_ip"]=requestedIp; r["packets"]=(double)s.totalPackets; r["remapped"]=remapped; if (!uuidSuffix.empty()) r["uuid_suffix"]=uuidSuffix; resp["result"]=r;
    if (!step1Sent) { resp["error"] = simple_json::object(); resp["error"]["code"] = "ota_step1_send_failed"; }
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
  }catch(...){
    simple_json::Value resp = simple_json::object();
    resp["kind"]="response"; resp["id"]=id; resp["status"]="error";
    simple_json::Value err = simple_json::object(); err["code"]="ota_start_failed"; resp["error"]=err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
  }
}

void SplitBackendServer::act_ota_start_broadcast(const std::string& id, const simple_json::Value& params){
  try{
    const std::string b64 = params["firmware_b64"].as_string();
    const size_t chunk = (size_t)std::stoul(params["packet_size"].as_string());
    int slot = 1; try { slot = std::stoi(params["slot"].as_string()); } catch(...){ }
    if (slot < 1 || slot > 5) slot = 1;
    int retry_attempts = 2; int retry_delay_ms = 15;
    if (params.contains("retry_attempts")) { try{ retry_attempts = std::stoi(params["retry_attempts"].as_string()); }catch(...){ } }
    if (params.contains("retry_delay_ms")) { try{ retry_delay_ms = std::stoi(params["retry_delay_ms"].as_string()); }catch(...){ } }
    OtaSession upload;
    upload.bin = std::make_shared<const std::vector<uint8_t>>(base64::decode(b64));
    if (upload.bin->empty()) throw std::invalid_argument("empty firmware");
    upload.chunk = chunk > 16 ? chunk : 5*1024;
    upload.sd_slot = static_cast<uint8_t>(slot);
    upload.totalPackets = 1 + static_cast<uint32_t>((upload.bin->size() - 1) / (upload.chunk - 11));
    // collect targets: either explicit list or all online sensors
    std::vector<std::string> ips;
    if (params.contains("targets")){
      try{
        std::set<std::string> uniqueResolved;
        for (const auto &v : params["targets"].as_array()){
          std::string uuidSuffix;
          bool remapped = false;
          const std::string resolved = resolve_sensor_target_ip(v.as_string(), &uuidSuffix, &remapped);
          if (!resolved.empty() && uniqueResolved.insert(resolved).second) ips.push_back(resolved);
        }
      }catch(...){ }
    } else {
      std::lock_guard<std::mutex> lk(map_mtx_);
      for (auto &kv : sensors_conns_) ips.push_back(kv.first);
    }
    auto results = ota_broadcast(ips, upload, retry_attempts, retry_delay_ms);
    // summary counts
    int total=0, success=0, failed=0; try{ for (const auto &e : results.as_array()){ ++total; bool ok=false; try{ ok = e.as_object().at("success").as_bool(); }catch(...){ } if (ok) ++success; else ++failed; } }catch(...){ }
    simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="ok";
    simple_json::Value r = simple_json::object(); r["results"] = results; r["count_total"] = (double)total; r["count_success"] = (double)success; r["count_failed"] = (double)failed; resp["result"] = r;
    std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
  }catch(...){ simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="error"; simple_json::Value err = simple_json::object(); err["code"]="ota_start_broadcast_failed"; resp["error"]=err; std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp); }
}

void SplitBackendServer::act_ota_sd_flash(const std::string& id, const simple_json::Value& params){
  try{
    const std::string requestedIp = params["ip"].as_string();
    std::string uuidSuffix;
    bool remapped = false;
    OtaSession s;
    const std::string ip = resolve_sensor_target_ip(requestedIp, &uuidSuffix, &remapped, &s.connectionId);
    int slot = 1; try { slot = std::stoi(params["slot"].as_string()); } catch(...){}
    if (slot < 1 || slot > 5) slot = 1;
    s.sd_slot = static_cast<uint8_t>(slot);
    s.step1_code_base = 0x06;
    {
      std::lock_guard<std::mutex> guard(map_mtx_);
      if (!scope_id_.empty()) {
        if (remapped || ip != requestedIp) throw std::invalid_argument("OTA target changed");
        s.projectEpoch = scope_epoch_;
        s.targetIdentity = params["target_identity"].as_string();
        if (!ota_target_locked(ip, s)) throw std::invalid_argument("OTA identity changed");
      }
    }
    const bool sent = ota_send_step1(ip, s, true);
    simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]=sent ? "ok" : "error";
    if (!sent) { resp["error"] = simple_json::object(); resp["error"]["code"] = "ota_step1_send_failed"; }
    simple_json::Value r = simple_json::object(); r["ip"]=ip; r["requested_ip"]=requestedIp; r["remapped"]=remapped; if (!uuidSuffix.empty()) r["uuid_suffix"]=uuidSuffix; resp["result"]=r;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
  }catch(...){
    simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="error";
    simple_json::Value err=simple_json::object(); err["code"]="ota_sd_failed"; resp["error"]=err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
  }
}

void SplitBackendServer::act_ota_sd_flash_broadcast(const std::string& id, const simple_json::Value& params){
  try{
    int slot = 1; try { slot = std::stoi(params["slot"].as_string()); } catch(...){ }
    if (slot < 1 || slot > 5) slot = 1;
    int retry_attempts = 2; int retry_delay_ms = 15;
    if (params.contains("retry_attempts")) { try{ retry_attempts = std::stoi(params["retry_attempts"].as_string()); }catch(...){ } }
    if (params.contains("retry_delay_ms")) { try{ retry_delay_ms = std::stoi(params["retry_delay_ms"].as_string()); }catch(...){ } }
    // collect targets
    std::vector<std::string> ips;
    if (params.contains("targets")){
      try{
        std::set<std::string> uniqueResolved;
        for (const auto &v : params["targets"].as_array()){
          std::string uuidSuffix;
          bool remapped = false;
          const std::string resolved = resolve_sensor_target_ip(v.as_string(), &uuidSuffix, &remapped);
          if (!resolved.empty() && uniqueResolved.insert(resolved).second) ips.push_back(resolved);
        }
      }catch(...){ }
    } else {
      std::lock_guard<std::mutex> lk(map_mtx_); for (auto &kv : sensors_conns_) ips.push_back(kv.first);
    }
    OtaSession flash;
    flash.sd_slot = static_cast<uint8_t>(slot);
    flash.step1_code_base = 0x06;
    auto results = ota_broadcast(ips, flash, retry_attempts, retry_delay_ms);
    int total=0, success=0, failed=0; try{ for (const auto &e : results.as_array()){ ++total; bool ok=false; try{ ok = e.as_object().at("success").as_bool(); }catch(...){ } if (ok) ++success; else ++failed; } }catch(...){ }
    simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="ok";
    simple_json::Value r = simple_json::object(); r["results"] = results; r["count_total"] = (double)total; r["count_success"] = (double)success; r["count_failed"] = (double)failed; resp["result"] = r;
    std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
  }catch(...){ simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="error"; simple_json::Value err = simple_json::object(); err["code"]="ota_sd_broadcast_failed"; resp["error"]=err; std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp); }
}

bool SplitBackendServer::send_all(SOCKET s, const void* data, size_t len){
  std::lock_guard<std::mutex> sendLock(socket_send_mutex(s));
  const char* p = (const char*)data; size_t sent=0; while (sent<len){
#ifdef _WIN32
    int n = ::send(s, p+sent, static_cast<int>(std::min<size_t>(len-sent, 64u * 1024u)), 0);
#else
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    int n = static_cast<int>(::send(s, p+sent,
        std::min<size_t>(len-sent, 64u * 1024u), flags));
    if (n < 0 && errno == EINTR) continue;
#endif
    if (n<=0) return false; sent += (size_t)n; }
  return true;
}

bool SplitBackendServer::recv_all(SOCKET s, void* data, size_t len){
  char* p = (char*)data; size_t rec=0; while (rec<len){
#ifdef _WIN32
    int n = ::recv(s, p+rec, (int)(len-rec), 0);
#else
    int n = (int)::recv(s, p+rec, (int)(len-rec), 0);
    if (n < 0 && errno == EINTR) continue;
#endif
    if (n<=0) return false; rec += (size_t)n; }
  return true;
}

void SplitBackendServer::flush_event_cache(SOCKET s){
  std::deque<simple_json::Value> snapshot;
  {
    std::lock_guard<std::mutex> lk(event_cache_mtx_);
    snapshot.swap(event_cache_);
  }
  for (auto &ev : snapshot){
    try { send_json(s, ev); } catch(...) { /* best-effort */ }
  }
}

void SplitBackendServer::send_initial_snapshot(SOCKET s){
  size_t cnt = current_sensors_count();
  std::vector<simple_json::Value> snapshot;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    snapshot.reserve(sensors_conns_.size() + sensors_meta_.size());
    for (auto &kv : sensors_conns_){
      const std::string &ip = kv.first;
      std::string label = ip;
      auto metaIt = sensors_meta_.find(ip);
      if (metaIt != sensors_meta_.end()) {
        const std::string metaLabel = metaIt->second.label();
        if (!metaLabel.empty()) label = metaLabel;
      }
      simple_json::Value evt = simple_json::object(); evt["kind"]="event"; evt["event"]="sensors_count_changed"; evt["data"]=simple_json::object();
      evt["data"]["ip"] = ip; evt["data"]["uuid"] = label; evt["data"]["state"]="connected"; evt["data"]["count"]=(int)cnt;
      tag_sensor_session(evt["data"], current_sensor_session(ip));
      snapshot.push_back(std::move(evt));
    }
    for (auto &kv : sensors_meta_){
      const std::string &ip = kv.first; const SensorInfo &m = kv.second; if (!m.hasUuid()) continue;
      simple_json::Value ev2 = simple_json::object(); ev2["kind"]="event"; ev2["event"]="sensor_uuid"; ev2["data"]=simple_json::object();
      ev2["data"]["ip"] = ip; ev2["data"]["uuid_full"] = m.uuidFull(); ev2["data"]["uuid_suffix"] = m.uuidSuffix(6);
      const std::string uuidDisplay = uuid_display_text_from_full_hex(m.uuidFull());
      if (!uuidDisplay.empty()) ev2["data"]["uuid_display"] = uuidDisplay;
      tag_sensor_session(ev2["data"], current_sensor_session(ip));
      snapshot.push_back(std::move(ev2));
    }
  }
  // Network I/O must not hold map_mtx_: a slow UI/cloud connection would
  // otherwise block sensor registration, disconnect cleanup and broadcasts.
  for (const auto& event : snapshot) {
    if (!send_json(s, event)) break;
  }
}

std::string SplitBackendServer::sock_peer_ip(SOCKET s){
  sockaddr_in sa{}; 
#ifdef _WIN32
  int len = sizeof(sa);
#else
  socklen_t len = sizeof(sa);
#endif
  if (getpeername(s, (sockaddr*)&sa, &len)!=0) return std::string("unknown");
  char buf[64]{}; inet_ntop(AF_INET, &sa.sin_addr, buf, sizeof(buf)); return std::string(buf);
}

size_t SplitBackendServer::current_sensors_count(){
  std::lock_guard<std::mutex> lk(map_mtx_);
  return sensors_conns_.size();
}

void SplitBackendServer::validate_dat_timestamp(const std::string& ip,
                                                const std::string& uuid_suffix,
                                                uint64_t timestamp_us,
                                                const char* frame_format){
  if (timestamp_us == 0) return;

  const auto now_system = clock_sys::now();
  const auto now_steady = std::chrono::steady_clock::now();
  const int64_t computer_us = std::chrono::duration_cast<std::chrono::microseconds>(
      now_system.time_since_epoch()).count();
  const long double computer_delta = static_cast<long double>(timestamp_us)
      - static_cast<long double>(computer_us);
  const int64_t computer_abs_us = static_cast<int64_t>(std::min<long double>(
      std::fabs(computer_delta), static_cast<long double>(INT64_MAX)));

  int64_t peer_abs_us = 0;
  std::string peer_ip;
  bool emit = false;
  std::string emit_key;
  {
    std::lock_guard<std::mutex> lk(dat_timestamp_mtx_);
    for (const auto& entry : dat_timestamp_observations_) {
      if (entry.first == ip) continue;
      const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
          now_steady - entry.second.received_at).count();
      if (age_ms < 0 || age_ms > dat_timestamp_peer_freshness_ms_) continue;
      const long double peer_delta = static_cast<long double>(timestamp_us)
          - static_cast<long double>(entry.second.timestamp_us);
      const int64_t candidate_abs_us = static_cast<int64_t>(std::min<long double>(
          std::fabs(peer_delta), static_cast<long double>(INT64_MAX)));
      if (candidate_abs_us > peer_abs_us) {
        peer_abs_us = candidate_abs_us;
        peer_ip = entry.first;
      }
    }

    dat_timestamp_observations_[ip] = DatTimestampObservation{timestamp_us, now_steady};
    const bool computer_bad = computer_abs_us > dat_timestamp_computer_threshold_us_;
    const bool peer_bad = peer_abs_us > dat_timestamp_peer_threshold_us_;
    if (computer_bad || peer_bad) {
      emit_key = ip + "|" + (computer_bad ? "computer" : "peer");
      auto it = dat_timestamp_alarm_cooldown_.find(emit_key);
      if (it == dat_timestamp_alarm_cooldown_.end() ||
          now_steady - it->second >= std::chrono::seconds(dat_timestamp_alarm_cooldown_sec_)) {
        dat_timestamp_alarm_cooldown_[emit_key] = now_steady;
        emit = true;
      }
    }
    if (dat_timestamp_observations_.size() > 256) {
      for (auto it = dat_timestamp_observations_.begin();
           it != dat_timestamp_observations_.end();) {
        const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now_steady - it->second.received_at).count();
        if (age_ms > dat_timestamp_peer_freshness_ms_ * 2) it = dat_timestamp_observations_.erase(it);
        else ++it;
      }
    }
  }

  if (!emit) return;
  const std::string display = uuid_suffix.empty() ? device_label(ip) : uuid_suffix;
  std::ostringstream message;
  message << "DAT timestamp anomaly: " << display;
  if (computer_abs_us > dat_timestamp_computer_threshold_us_) {
    message << "; device vs computer=" << computer_abs_us << " us"
            << " (threshold=" << dat_timestamp_computer_threshold_us_ << " us)";
  }
  if (peer_abs_us > dat_timestamp_peer_threshold_us_) {
    message << "; device vs peer=" << peer_abs_us << " us"
            << " [" << (peer_ip.empty() ? "unknown" : device_label(peer_ip)) << "]"
            << " (threshold=" << dat_timestamp_peer_threshold_us_ << " us)";
  }

  simple_json::Value event = simple_json::object();
  event["kind"] = "event";
  event["event"] = "dat_timestamp_anomaly";
  event["data"] = simple_json::object();
  event["data"]["ip"] = ip;
  event["data"]["uuid_suffix"] = uuid_suffix;
  event["data"]["frame_format"] = frame_format ? frame_format : "DAT";
  event["data"]["time"] = iso_time(now_system);
  event["data"]["timestamp_us"] = static_cast<double>(timestamp_us);
  event["data"]["computer_time_us"] = static_cast<double>(computer_us);
  event["data"]["computer_delta_us"] = static_cast<double>(computer_delta);
  event["data"]["computer_abs_delta_us"] = static_cast<double>(computer_abs_us);
  event["data"]["peer_abs_delta_us"] = static_cast<double>(peer_abs_us);
  event["data"]["peer_ip"] = peer_ip;
  event["data"]["computer_threshold_us"] = static_cast<double>(dat_timestamp_computer_threshold_us_);
  event["data"]["peer_threshold_us"] = static_cast<double>(dat_timestamp_peer_threshold_us_);
  event["data"]["message"] = message.str();
  push_event(event);
}

std::string SplitBackendServer::device_label(const std::string& ip){
  std::lock_guard<std::mutex> lk(map_mtx_);
  auto it = sensors_meta_.find(ip);
  if (it!=sensors_meta_.end()) {
    const std::string lab = it->second.label();
    if (!lab.empty()) return lab;
  }
  return ip;
}

std::string SplitBackendServer::resolve_sensor_target_ip(const std::string& token,
                                                         std::string* matched_uuid_suffix,
                                                         bool* remapped, uint64_t* session_id){
  if (session_id) *session_id = 0;
  if (matched_uuid_suffix) matched_uuid_suffix->clear();
  if (remapped) *remapped = false;
  if (token.empty()) return token;

  std::lock_guard<std::mutex> lk(map_mtx_);

  auto itConn = sensors_conns_.find(token);
  if (itConn != sensors_conns_.end()) {
    if (session_id) *session_id = current_sensor_session(token);
    auto itMeta = sensors_meta_.find(token);
    if (matched_uuid_suffix && itMeta != sensors_meta_.end() && itMeta->second.hasUuid()) {
      *matched_uuid_suffix = itMeta->second.uuidSuffix(6);
    }
    return token;
  }

  std::string candidateFull;
  std::string candidateSuffix;
  std::string candidateSerial4;

  auto itMeta = sensors_meta_.find(token);
  if (itMeta != sensors_meta_.end() && itMeta->second.hasUuid()) {
    candidateFull = normalize_uuid_hex(itMeta->second.uuidFull());
    candidateSuffix = normalize_uuid_hex(itMeta->second.uuidSuffix(6));
    candidateSerial4 = uuid_display_serial4(uuid_display_text_from_full_hex(itMeta->second.uuidFull()));
  }

  const std::string candidateDisplay = trim_ascii_space(token);
  const std::string normalizedToken = normalize_uuid_hex(token);
  if (candidateFull.empty() && normalizedToken.size() > 6) candidateFull = normalizedToken;
  if (candidateSuffix.empty() && normalizedToken.size() >= 6) candidateSuffix = normalizedToken.substr(normalizedToken.size() - 6);
  if (candidateSerial4.empty()) candidateSerial4 = uuid_display_serial4(candidateDisplay);

  auto accept_ip = [&](const std::string& ip)->std::string {
    if (ip.empty()) return std::string();
    if (sensors_conns_.find(ip) == sensors_conns_.end()) return std::string();
    auto foundMeta = sensors_meta_.find(ip);
    if (matched_uuid_suffix && foundMeta != sensors_meta_.end() && foundMeta->second.hasUuid()) {
      *matched_uuid_suffix = foundMeta->second.uuidSuffix(6);
    } else if (matched_uuid_suffix && !candidateSuffix.empty()) {
      *matched_uuid_suffix = candidateSuffix;
    }
    if (remapped && ip != token) *remapped = true;
    if (session_id) *session_id = current_sensor_session(ip);
    return ip;
  };

  std::string exactLiveIp;
  int exactLiveMatches = 0;
  if (!candidateFull.empty() || !candidateSuffix.empty() || !candidateSerial4.empty() || !candidateDisplay.empty()) {
    for (const auto& kv : sensors_conns_) {
      auto liveMeta = sensors_meta_.find(kv.first);
      if (liveMeta == sensors_meta_.end() || !liveMeta->second.hasUuid()) continue;
      const std::string liveFull = normalize_uuid_hex(liveMeta->second.uuidFull());
      const std::string liveSuffix = normalize_uuid_hex(liveMeta->second.uuidSuffix(6));
      const std::string liveDisplay = uuid_display_text_from_full_hex(liveMeta->second.uuidFull());
      const std::string liveSerial4 = uuid_display_serial4(liveDisplay);
      const bool fullMatch = !candidateFull.empty() && liveFull == candidateFull;
      const bool suffixMatch = !candidateSuffix.empty() && liveSuffix == candidateSuffix;
      const bool displayMatch = !candidateDisplay.empty() && !liveDisplay.empty() && lowercase_ascii(liveDisplay) == lowercase_ascii(candidateDisplay);
      const bool serial4Match = !candidateSerial4.empty() && !liveSerial4.empty() && liveSerial4 == candidateSerial4;
      if (!fullMatch && !suffixMatch && !displayMatch && !serial4Match) continue;
      exactLiveIp = kv.first;
      ++exactLiveMatches;
      if (fullMatch) break;
    }
    if (exactLiveMatches == 1 && !exactLiveIp.empty()) {
      const std::string resolved = accept_ip(exactLiveIp);
      if (!resolved.empty()) return resolved;
    }
  }

  if (!candidateFull.empty()) {
    auto itLatest = uuid_to_sensor_ip_.find(candidateFull);
    if (itLatest != uuid_to_sensor_ip_.end()) {
      const std::string resolved = accept_ip(itLatest->second);
      if (!resolved.empty()) return resolved;
    }
  }

  if (!candidateSuffix.empty()) {
    for (const auto& kv : uuid_to_sensor_ip_) {
      if (kv.first.size() >= candidateSuffix.size() &&
          kv.first.compare(kv.first.size() - candidateSuffix.size(), candidateSuffix.size(), candidateSuffix) == 0) {
        const std::string resolved = accept_ip(kv.second);
        if (!resolved.empty()) return resolved;
      }
    }
  }

  return token;
}

simple_json::Value SplitBackendServer::describe_sensor_target(const std::string& token,
                                                              const std::string& resolved_ip,
                                                              const std::string& matched_uuid_suffix,
                                                              bool remapped,
                                                              bool* sendable) {
  if (sendable) *sendable = false;

  simple_json::Value info = simple_json::object();
  info["requested"] = token;
  info["requestedKind"] = target_kind_from_token(token);
  info["remapped"] = remapped;
  if (!matched_uuid_suffix.empty()) info["uuid6"] = matched_uuid_suffix;

  const std::string trimmed = trim_ascii_space(token);
  if (trimmed.empty()) {
    info["found"] = false;
    info["connected"] = false;
    info["error_code"] = "invalid_target";
    info["error_message"] = "目标为空，未提供设备 IP 或 UUID";
    return info;
  }

  const std::string candidateDisplay = trimmed;
  const std::string candidateDisplayLower = lowercase_ascii(candidateDisplay);
  const std::string candidateSerial4 = uuid_display_serial4(candidateDisplay);
  const std::string normalizedToken = normalize_uuid_hex(trimmed);
  const std::string candidateFull = normalizedToken.size() > 6 ? normalizedToken : std::string();
  const std::string candidateSuffix = normalizedToken.size() >= 6
    ? normalizedToken.substr(normalizedToken.size() - 6)
    : std::string();

  struct TargetMatch {
    std::string ip;
    std::string uuid6;
    std::string uuidDisplay;
    std::string matchedBy;
    bool connected{false};
  };

  std::vector<TargetMatch> matches;
  bool resolvedConnected = false;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    resolvedConnected = !resolved_ip.empty() && sensors_conns_.find(resolved_ip) != sensors_conns_.end();

    std::set<std::string> seenIps;
    for (const auto& kv : sensors_meta_) {
      const std::string& ip = kv.first;
      const SensorInfo& meta = kv.second;
      const bool hasUuid = meta.hasUuid();
      const std::string liveFull = hasUuid ? normalize_uuid_hex(meta.uuidFull()) : std::string();
      const std::string liveSuffix = hasUuid ? normalize_uuid_hex(meta.uuidSuffix(6)) : std::string();
      const std::string liveDisplay = hasUuid ? uuid_display_text_from_full_hex(meta.uuidFull()) : std::string();
      const std::string liveDisplayLower = lowercase_ascii(liveDisplay);
      const std::string liveSerial4 = uuid_display_serial4(liveDisplay);

      std::string matchedBy;
      if (ip == trimmed) matchedBy = "ip";
      else if (!candidateDisplay.empty() && !liveDisplay.empty() && liveDisplayLower == candidateDisplayLower) matchedBy = "uuid_display";
      else if (!candidateSerial4.empty() && !liveSerial4.empty() && liveSerial4 == candidateSerial4) matchedBy = "uuid_serial4";
      else if (!candidateFull.empty() && !liveFull.empty() && liveFull == candidateFull) matchedBy = "uuid_full";
      else if (!candidateSuffix.empty() && !liveSuffix.empty() && liveSuffix == candidateSuffix) matchedBy = "uuid6";

      if (matchedBy.empty()) continue;
      if (!seenIps.insert(ip).second) continue;

      TargetMatch match;
      match.ip = ip;
      match.uuid6 = liveSuffix;
      match.uuidDisplay = liveDisplay;
      match.matchedBy = matchedBy;
      match.connected = sensors_conns_.find(ip) != sensors_conns_.end();
      matches.push_back(match);
    }
  }

  if (resolvedConnected) {
    TargetMatch resolvedMatch;
    bool haveResolvedMatch = false;
    for (const auto& match : matches) {
      if (match.ip != resolved_ip) continue;
      resolvedMatch = match;
      haveResolvedMatch = true;
      break;
    }
    info["found"] = true;
    info["connected"] = true;
    info["target"] = resolved_ip;
    info["matchedBy"] = haveResolvedMatch ? resolvedMatch.matchedBy : (trimmed == resolved_ip ? "ip" : "resolved_ip");
    if (!matched_uuid_suffix.empty()) info["uuid6"] = matched_uuid_suffix;
    else if (haveResolvedMatch && !resolvedMatch.uuid6.empty()) info["uuid6"] = resolvedMatch.uuid6;
    if (haveResolvedMatch && !resolvedMatch.uuidDisplay.empty()) info["uuid_display"] = resolvedMatch.uuidDisplay;
    if (sendable) *sendable = true;
    return info;
  }

  if (matches.empty()) {
    info["found"] = false;
    info["connected"] = false;
    info["error_code"] = "target_not_found";
    info["error_message"] = std::string("未找到匹配的设备标识: ") + trimmed;
    return info;
  }

  if (matches.size() > 1) {
    info["found"] = true;
    info["connected"] = false;
    info["error_code"] = "target_ambiguous";
    info["error_message"] = std::string("目标标识匹配到多台设备，请改用 IP、旧 6 位 UUID 或完整 UUID: ") + trimmed;
    simple_json::Value candidates = simple_json::array();
    for (const auto& match : matches) {
      simple_json::Value candidate = simple_json::object();
      candidate["ip"] = match.ip;
      candidate["connected"] = match.connected;
      candidate["matchedBy"] = match.matchedBy;
      if (!match.uuid6.empty()) candidate["uuid6"] = match.uuid6;
      if (!match.uuidDisplay.empty()) candidate["uuid_display"] = match.uuidDisplay;
      candidates.as_array().push_back(candidate);
    }
    info["candidates"] = candidates;
    return info;
  }

  const TargetMatch& only = matches.front();
  info["found"] = true;
  info["connected"] = false;
  info["target"] = only.ip;
  info["matchedBy"] = only.matchedBy;
  if (!only.uuid6.empty()) info["uuid6"] = only.uuid6;
  if (!only.uuidDisplay.empty()) info["uuid_display"] = only.uuidDisplay;
  info["error_code"] = "target_offline";
  info["error_message"] = std::string("设备标识已匹配到 ") + only.ip + "，但该设备当前不在线";
  return info;
}

bool SplitBackendServer::record_sensor_uuid(const std::string& ip, const std::string& uuid_full_hex, uint64_t session_id){
  std::string oldIp;
  std::string suffix6;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    if (current_sensor_session(ip) != session_id || !sensors_conns_.count(ip)) return false;
    const std::string normalizedFull = normalize_uuid_hex(uuid_full_hex);
    auto itKnown = uuid_to_sensor_ip_.find(normalizedFull);
    if (itKnown != uuid_to_sensor_ip_.end() && itKnown->second != ip) oldIp = itKnown->second;
    uuid_to_sensor_ip_[normalizedFull] = ip;

    auto &m = sensors_meta_[ip];
    m.setIp(ip);
    m.setUuidHex(normalizedFull);
    suffix6 = m.uuidSuffix(6);
  }

  if (!oldIp.empty() && oldIp != ip) {
    try {
      std::ostringstream oss;
      oss << "[sensors] device " << (suffix6.empty() ? normalize_uuid_hex(uuid_full_hex) : suffix6)
          << " ip changed: " << oldIp << " -> " << ip;
      sb::Logger::info(oss.str());

      simple_json::Value ev = simple_json::object();
      ev["kind"] = "event";
      ev["event"] = "status_line";
      ev["data"] = simple_json::object();
      ev["data"]["text"] = oss.str();
      push_event(ev);
    } catch(...){ }
  }
  return true;
}

void SplitBackendServer::act_udp_brod(const std::string& id){
  // Refer to wave: send UDP "TCPCONNECT" to port 12345.
  // Use global broadcast, every active NIC subnet broadcast, configured subnet broadcast,
  // and unicast to known devices so discovery still works on tablets with multiple adapters.
  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response"; resp["id"] = id; resp["status"] = "ok";
  simple_json::Value r = simple_json::object();
  simple_json::Value arr = simple_json::array();
  int success = 0;

#ifdef _WIN32
  SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#else
  SOCKET s = ::socket(AF_INET, SOCK_DGRAM, 0);
#endif
  if (s==INVALID_SOCKET){
    resp["status"] = "error"; simple_json::Value err=simple_json::object(); err["code"]="sock_create_failed"; resp["error"]=err;
    std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp); return;
  }
  int on = 1; setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&on, sizeof(on));

  // Bind to the configured sensors NIC when it is a concrete local address. If the
  // backend listens on 0.0.0.0, keep the UDP socket unbound so Windows can route
  // each broadcast through the matching interface.
  sockaddr_in local{}; local.sin_family = AF_INET; local.sin_port = htons(0);
  uint32_t configuredBind = 0;
  if (parse_ipv4_addr(cfg_.sensors_bind_ip, &configuredBind) && configuredBind != 0u) {
    inet_pton(AF_INET, cfg_.sensors_bind_ip.c_str(), &local.sin_addr);
    if (::bind(s, (sockaddr*)&local, sizeof(local))==SOCKET_ERROR){
      local.sin_addr.s_addr = INADDR_ANY;
      (void)::bind(s, (sockaddr*)&local, sizeof(local));
    }
  }

  std::vector<std::string> targets;
  std::set<std::string> seenTargets;
  std::map<std::string, std::string> broadcastBindIps;
  auto add_target = [&](const std::string& ip) {
    if (!is_useful_udp_broadcast_target(ip) && ip != "255.255.255.255") return;
    if (seenTargets.insert(ip).second) targets.push_back(ip);
  };

  add_target("255.255.255.255");

#ifdef _WIN32
  for (const auto& route : collect_adapter_broadcast_routes()) {
    add_target(route.second);
    broadcastBindIps[route.second] = route.first;
  }
#endif

  const std::string configuredBroadcast = subnet_broadcast_from_ip_prefix(cfg_.sensors_bind_ip, 24);
  if (!configuredBroadcast.empty()) add_target(configuredBroadcast);

  {
    std::vector<std::string> knownIps;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      knownIps.reserve(sensors_conns_.size() + uwb_conns_.size());
      for (auto &kv : sensors_conns_) knownIps.push_back(kv.first);
      for (auto &kv : uwb_conns_) knownIps.push_back(kv.first);
    }
    for (const auto& ip : knownIps) add_target(ip);
  }

  auto send_to = [&](const std::string& ip){
    sockaddr_in dst{}; dst.sin_family=AF_INET; dst.sin_port=htons(12345);
    if (inet_pton(AF_INET, ip.c_str(), &dst.sin_addr) != 1) {
      simple_json::Value e = simple_json::object();
      e["ip"]=ip; e["ok"] = false; e["success"] = false; e["error"] = "invalid_ipv4";
      arr.as_array().push_back(e);
      return;
    }
    // Device parser requires the ASCII command with an exact length of 10;
    // do not send the C-string terminator over UDP.
    static constexpr char payload[] = "TCPCONNECT";
    SOCKET sendSocket = s;
    SOCKET interfaceSocket = INVALID_SOCKET;
#ifdef _WIN32
    const auto bindIt = broadcastBindIps.find(ip);
    if (bindIt != broadcastBindIps.end()) {
      // 对定向广播显式绑定对应网卡，避免 Windows 在多地址热点网卡上
      // 选择错误的源地址/出口。全局广播和已知设备单播仍使用主 socket。
      interfaceSocket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      if (interfaceSocket != INVALID_SOCKET) {
        int broadcastOn = 1;
        setsockopt(interfaceSocket, SOL_SOCKET, SO_BROADCAST,
                   (const char*)&broadcastOn, sizeof(broadcastOn));
        sockaddr_in interfaceAddr{};
        interfaceAddr.sin_family = AF_INET;
        interfaceAddr.sin_port = htons(0);
        inet_pton(AF_INET, bindIt->second.c_str(), &interfaceAddr.sin_addr);
        if (::bind(interfaceSocket, (sockaddr*)&interfaceAddr, sizeof(interfaceAddr)) == 0) {
          sendSocket = interfaceSocket;
        }
      }
    }
#endif
    int n = -1;
    int lastError = 0;
    int attempts = 0;
    // UDP 广播在热点/Wi-Fi 环境下可能偶发丢包；同一目标短间隔重发，
    // 设备端协议本身是幂等的，不会因为重复 TCPCONNECT 产生副作用。
    for (attempts = 1; attempts <= 3; ++attempts) {
      n = ::sendto(sendSocket, payload, sizeof(payload) - 1u, 0, (sockaddr*)&dst, sizeof(dst));
      if (n >= 0) break;
#ifdef _WIN32
      lastError = WSAGetLastError();
#endif
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    simple_json::Value e = simple_json::object();
    e["ip"]=ip; e["ok"] = (n>=0); e["success"] = (n>=0); e["bytes"] = n >= 0 ? n : 0;
    e["attempts"] = attempts;
#ifdef _WIN32
    if (n < 0) e["wsa_error"] = lastError != 0 ? lastError : WSAGetLastError();
#endif
    arr.as_array().push_back(e); if (n>=0) ++success;
#ifdef _WIN32
    if (interfaceSocket != INVALID_SOCKET) closesocket(interfaceSocket);
#endif
  };

  for (const auto& target : targets) send_to(target);

#ifdef _WIN32
  closesocket(s);
#else
  ::close(s);
#endif

  r["sent"] = success;
  r["payload"] = "TCPCONNECT";
  r["payload_bytes"] = 10;
  r["targetCount"] = static_cast<double>(targets.size());
  r["targets"] = arr;
  resp["result"] = r;
  std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_send_uwb_host_config(const std::string& id, const simple_json::Value& params){
  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response";
  resp["id"] = id;

  const std::string host = cfg_.uwb_bind_ip;
  const uint16_t port = cfg_.uwb_port;

  std::vector<uwb_host_config::StationConfig> configs;
  try {
    const auto& stations = params["stations"].as_array();
    configs.reserve(stations.size());
    for (const auto& station : stations) {
      const auto& o = station.as_object();
      uwb_host_config::StationConfig item;
      item.station_id = static_cast<uint8_t>(std::stoi(o.at("station_id").as_string()));
      item.uuid6 = o.at("uuid6").as_string();
      item.x = static_cast<float>(o.at("x").as_number());
      item.y = static_cast<float>(o.at("y").as_number());
      configs.push_back(item);
    }
  } catch (...) {
    resp["status"] = "error";
    simple_json::Value err = simple_json::object();
    err["code"] = "invalid_params";
    err["message"] = "stations format invalid";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }

  // Keep a complete, append-only configuration snapshot in the UWB2 log.
  uwb_range_logger_.write_line(u8"\u5df2\u81ea\u52a8\u8bc6\u522b\u57fa\u7ad9\u6570\u91cf\u4e3a " + std::to_string(configs.size()));
  for (const auto& station : configs) {
    const std::string uuid6 = uwb_host_config::normalize_uuid6(station.uuid6);
    uwb_range_logger_.write_line(u8"\u5df2\u6309\u6807\u5b9a\u5e27\u7ed1\u5b9a\u5730\u5740\u89d2\u8272: 0x" + uuid6 +
                                 u8" -> \u57fa\u7ad9\u8282\u70b9" + std::to_string(station.station_id));
    std::ostringstream coordinateLine;
    coordinateLine << u8"\u5df2\u7528\u6807\u5b9a\u5e27\u66f4\u65b0\u57fa\u7ad9" << static_cast<unsigned int>(station.station_id)
                   << u8"\u5750\u6807\u8f93\u5165: (" << std::fixed << std::setprecision(6)
                   << station.x << ", " << station.y << ", 0.000000)";
    uwb_range_logger_.write_line(coordinateLine.str());
  }

  std::vector<uwb_host_config::CommandSendResult> results;
  std::string error;
  const bool built = uwb_host_config::build_station_commands(configs, &results, &error);
  bool ok = built;
  simple_json::Value commandArr = simple_json::array();
  if (built) {
    for (size_t i = 0; i < results.size(); ++i) {
      const auto& r = results[i];
      simple_json::Value sendResults = tx_broadcast_collect("uwb", r.command, 0);
      int totalTargets = 0;
      int successTargets = 0;
      bool anySuccess = false;
      for (const auto& e : sendResults.as_array()) {
        ++totalTargets;
        bool success = false;
        try { success = e.as_object().at("success").as_bool(); } catch (...) {}
        if (success) {
          ++successTargets;
          anySuccess = true;
        }
      }
      if (totalTargets == 0) {
        ok = false;
      }
      simple_json::Value item = simple_json::object();
      item["station_id"] = static_cast<int>(r.config.station_id);
      item["uuid6"] = uwb_host_config::normalize_uuid6(r.config.uuid6);
      item["x"] = static_cast<double>(r.config.x);
      item["y"] = static_cast<double>(r.config.y);
      item["hex"] = uwb_host_config::commands_to_json(std::vector<uwb_host_config::CommandSendResult>{r}).as_array().front().as_object().at("hex");
      item["success"] = anySuccess;
      item["target_count"] = totalTargets;
      item["success_targets"] = successTargets;
      item["send_results"] = sendResults;
      if (totalTargets == 0) item["error"] = "no connected uwb tcp clients";
      commandArr.as_array().push_back(item);
    }
  } else {
    ok = false;
  }

  resp["status"] = ok ? "ok" : "error";
  simple_json::Value result = simple_json::object();
  result["host"] = host;
  result["port"] = static_cast<int>(port);
  result["command_count"] = static_cast<int>(results.size());
  result["commands"] = commandArr;
  resp["result"] = result;
  for (size_t i = 0; i < results.size(); ++i) {
    try {
      simple_json::Value ev = simple_json::object();
      ev["kind"] = "event";
      ev["event"] = "status_line";
      ev["data"] = simple_json::object();
      const auto& r = commandArr.as_array()[i].as_object();
      const std::string line = std::string("[UWB_CFG] backend command ") + std::to_string(i + 1)
        + " -> tcp_clients@" + host + ":" + std::to_string(port)
        + " station=" + std::to_string(static_cast<int>(r.at("station_id").as_number()))
        + " uuid=" + r.at("uuid6").as_string()
        + " success=" + (r.at("success").as_bool() ? "true" : "false")
        + " success_targets=" + std::to_string(static_cast<int>(r.at("success_targets").as_number()))
        + "/" + std::to_string(static_cast<int>(r.at("target_count").as_number()))
        + (r.find("error") != r.end() ? (" error=" + r.at("error").as_string()) : std::string());
      ev["data"]["text"] = line;
      push_event(ev);
    } catch (...) {
    }
  }
  if (!ok) {
    simple_json::Value err = simple_json::object();
    err["code"] = "send_failed";
    err["message"] = error.empty() ? std::string("uwb tcp forward failed") : error;
    resp["error"] = err;
  }

  std::lock_guard<std::mutex> lk2(ctrl_mtx_);
  if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
}

static double calibration_meters(double meters) {
  if (!std::isfinite(meters) || meters < 0 || meters > 1000 ||
      std::abs(meters * 1000 - std::round(meters * 1000)) > 1e-7)
    throw std::invalid_argument("coord_meters must be 0..1000 with millimeter precision");
  return std::round(meters * 1000) / 1000.0;
}

std::string SplitBackendServer::make_uwb_calibration_key(int channel, double coord_meters){
  return std::to_string(channel) + ":" + std::to_string(std::llround(coord_meters * 1000));
}

#include "project_scope.inc"
#include "resident.inc"
#include "distance_profile.inc"
void SplitBackendServer::load_uwb_calibration_cache(){
  const std::filesystem::path path = uwb_calibration_cache_path();
  std::map<std::string, UwbCalibrationEntry> loaded;

  auto read_entry = [](const simple_json::Value& value, UwbCalibrationEntry* out)->bool {
    if (!out || !value.is_object()) return false;
    try {
      UwbCalibrationEntry entry;
      entry.channel = static_cast<int>(value["channel"].as_number());
      entry.coord_meters = calibration_meters(value["coord_meters"].as_number());
      if (value.contains("uuid6")) entry.uuid6 = value["uuid6"].as_string();
      if (value.contains("sample_count")) entry.sample_count = static_cast<size_t>(value["sample_count"].as_number());
      entry.received_sample_count = value.contains("received_sample_count")
        ? static_cast<size_t>(value["received_sample_count"].as_number())
        : entry.sample_count;
      entry.average_meters = value["average_meters"].as_number();
      if(value.contains("range_model")){
        entry.range_model=value["range_model"].as_string();
        distance_profile::Model::decode(entry.range_model);
      }
      if (value.contains("query_meters")) entry.query_meters = value["query_meters"].as_number();
      entry.actual_meters = value.contains("actual_meters") ? value["actual_meters"].as_number() : static_cast<double>(entry.coord_meters);
      entry.offset_meters = value["offset_meters"].as_number();
      if (value.contains("min_meters")) entry.min_meters = value["min_meters"].as_number();
      if (value.contains("max_meters")) entry.max_meters = value["max_meters"].as_number();
      if (value.contains("updated_at")) entry.updated_at = value["updated_at"].as_string();
      *out = std::move(entry);
      return true;
    } catch (...) {
      return false;
    }
  };

  std::string message;
  try {
    if (!std::filesystem::exists(path)) {
      message = std::string("[UWB_CAL] 未发现标定缓存，后续测距先使用原始距离: ") + path.string();
    } else {
      std::ifstream in(path, std::ios::binary);
      std::stringstream ss;
      ss << in.rdbuf();
      simple_json::Value root = simple_json::parse(ss.str());

      auto accept_entry = [&](const simple_json::Value& value) {
        UwbCalibrationEntry entry;
        if (!read_entry(value, &entry)) return;
        loaded[make_uwb_calibration_key(entry.channel, entry.coord_meters)] = std::move(entry);
      };

      if (root.contains("entries") && root["entries"].is_array()) {
        for (const auto& value : root["entries"].as_array()) accept_entry(value);
      }
      if (loaded.empty() && root.contains("history") && root["history"].is_array()) {
        for (const auto& value : root["history"].as_array()) accept_entry(value);
      }
      if (loaded.empty() && root.contains("latest")) {
        accept_entry(root["latest"]);
      }

      {
        std::lock_guard<std::mutex> lk(uwb_calibration_mtx_);
        uwb_calibration_by_key_ = loaded;
      }

      std::ostringstream oss;
      oss << "[UWB_CAL] 已加载标定缓存 " << loaded.size() << " 组: " << path.string();
      message = oss.str();
    }
  } catch (const std::exception& ex) {
    std::ostringstream oss;
    oss << "[UWB_CAL] 标定缓存加载失败，后续测距先使用原始距离: " << path.string() << " error=" << ex.what();
    message = oss.str();
  } catch (...) {
    message = std::string("[UWB_CAL] 标定缓存加载失败，后续测距先使用原始距离: ") + path.string();
  }

  sb::Logger::info(message);
  simple_json::Value ev = simple_json::object();
  ev["kind"] = "event";
  ev["event"] = "status_line";
  ev["data"] = simple_json::object();
  ev["data"]["text"] = message;
  push_event(ev);
}

void SplitBackendServer::save_uwb_calibration_cache(const simple_json::Value* append_history_item,
    const std::map<std::string,UwbCalibrationEntry>* staged){
  const std::filesystem::path path = uwb_calibration_cache_path();
  std::vector<UwbCalibrationEntry> entries;
  if (staged) {
    for (const auto& item : *staged) entries.push_back(item.second);
  } else {
    std::lock_guard<std::mutex> lk(uwb_calibration_mtx_);
    entries.reserve(uwb_calibration_by_key_.size());
    for (const auto& item : uwb_calibration_by_key_) entries.push_back(item.second);
  }

  simple_json::Value history = simple_json::array();
  try {
    std::ifstream in(path, std::ios::binary);
    if (in) {
      std::stringstream ss;
      ss << in.rdbuf();
      simple_json::Value existing = simple_json::parse(ss.str());
      if (existing.contains("history") && existing["history"].is_array()) {
        history = existing["history"];
      }
    }
  } catch (...) {
    history = simple_json::array();
  }
  if (append_history_item) history.as_array().push_back(*append_history_item);

  simple_json::Value entryArray = simple_json::array();
  for (const auto& entry : entries) {
    simple_json::Value value = simple_json::object();
    value["channel"] = entry.channel;
    value["coord_meters"] = entry.coord_meters;
    value["uuid6"] = entry.uuid6;
    value["sample_count"] = static_cast<int>(entry.sample_count);
    value["received_sample_count"] = static_cast<int>(entry.received_sample_count);
    value["average_meters"] = entry.average_meters;
    if(!entry.range_model.empty()) value["range_model"]=entry.range_model;
    if (entry.query_meters > 0) value["query_meters"] = entry.query_meters;
    value["actual_meters"] = entry.actual_meters;
    value["offset_meters"] = entry.offset_meters;
    value["min_meters"] = entry.min_meters;
    value["max_meters"] = entry.max_meters;
    value["updated_at"] = entry.updated_at;
    entryArray.as_array().push_back(value);
  }

  simple_json::Value root = simple_json::object();
  root["kind"] = "uwb_calibration";
  root["updated_at"] = iso_time(clock_sys::now());
  root["entries"] = entryArray;
  root["history"] = history;
  if (append_history_item) root["latest"] = *append_history_item;

  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  auto tmp = path;
  tmp += ".tmp";
  std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
  out << simple_json::dump(root, 2);
  out.close();
  if (!out) throw std::runtime_error("write calibration cache failed");
  std::filesystem::rename(tmp, path);
}

bool SplitBackendServer::apply_uwb_calibration(uint8_t channel,
                                               double raw_distance_meters,
                                               double* corrected_distance_meters,
                                               double* offset_meters,
                                               std::string* source) const {
  BackendUwbBiasTable table;
  std::map<uint32_t,std::string> profiles;
  {
    std::lock_guard<std::mutex> lk(uwb_calibration_mtx_);
    for (const auto& item : uwb_calibration_by_key_) {
      const auto& entry = item.second;
      const auto ch = static_cast<uint32_t>(entry.channel);
      const double x = entry.query_meters > 0 ? entry.query_meters : entry.actual_meters;
      table[ch][x] = entry.offset_meters;
      if(!entry.range_model.empty()) profiles[ch]=entry.range_model;
      // Only legacy profiles participate in the historical cross-channel fallback.
      if (entry.query_meters < 0 && ch != 0 && !table[0].count(x)) table[0][x] = entry.offset_meters;
    }
  }
  const uint32_t ch = static_cast<uint32_t>(channel);
  const bool hasChannelTable = table.find(ch) != table.end() && !table[ch].empty();
  const bool hasFallbackTable = table.find(0) != table.end() && !table[0].empty();
  if (!hasChannelTable && !hasFallbackTable) return false;
  const auto key=hasChannelTable?ch:0;
  double offset=backend_resolve_uwb_bias(table,raw_distance_meters,ch);
  if(profiles.count(key)){
    auto model=distance_profile::Model::decode(profiles.at(key));
    offset=model.correction(table.at(key),raw_distance_meters);
    if(!std::isfinite(offset) || !(raw_distance_meters+offset>0 && raw_distance_meters+offset<=1000)){
      if(corrected_distance_meters) *corrected_distance_meters=0;
      return false;
    }
  }

  if (corrected_distance_meters) *corrected_distance_meters = raw_distance_meters + offset;
  if (offset_meters) *offset_meters = offset;
  if (source) *source = "backend_uwb_bias";
  return true;
}

void SplitBackendServer::clear_uwb_calibration_mode(const std::string& reason){
  const bool wasActive = uwb_calibration_mode_active_.exchange(false);
  uwb_calibration_mode_deadline_ms_.store(0);
  if (!wasActive) return;
  uwb_range_logger_.write_line(u8"[\u81ea\u52a8\u6807\u5b9a] \u6536\u5230END2\u6307\u4ee4，\u6807\u5b9a\u6d41\u7a0b\u5f7b\u5e95\u7ed3\u675f\u3002");

  const std::string text = reason.empty()
    ? std::string("[UWB_CAL] backend exited calibration sampling mode")
    : reason;
  sb::Logger::warn(text);
  try {
    simple_json::Value ev = simple_json::object();
    ev["kind"] = "event";
    ev["event"] = "status_line";
    ev["data"] = simple_json::object();
    ev["data"]["text"] = text;
    push_event(ev);
  } catch (...) {
  }
}

bool SplitBackendServer::uwb_calibration_mode_active_now(){
  if (!uwb_calibration_mode_active_.load()) return false;
  const int64_t deadlineMs = uwb_calibration_mode_deadline_ms_.load();
  if (deadlineMs > 0 && epoch_ms_now() > deadlineMs) {
    clear_uwb_calibration_mode("[UWB_CAL] calibration sampling mode timeout; backend auto exited");
    return false;
  }
  return true;
}

void SplitBackendServer::act_set_uwb_calibration_mode(const std::string& id, const simple_json::Value& params){
  bool active = false;
  try {
    if (params.contains("active")) active = params["active"].as_bool();
  } catch (...) {
    active = false;
  }
  int64_t ttlMs = 10ll * 60ll * 1000ll;
  try {
    if (params.contains("ttl_ms")) {
      ttlMs = static_cast<int64_t>(params["ttl_ms"].as_number());
    } else if (params.contains("timeout_ms")) {
      ttlMs = static_cast<int64_t>(params["timeout_ms"].as_number());
    }
  } catch (...) {
    ttlMs = 10ll * 60ll * 1000ll;
  }
  ttlMs = std::max<int64_t>(30000, std::min<int64_t>(ttlMs, 60ll * 60ll * 1000ll));

  // Persist the exact base-station snapshot used by this calibration session.
  // The UI sends this together with MODE because calibration can start without
  // a separate host-configuration request.
  try {
    if (params.contains("stations") && params["stations"].is_array()) {
      const auto& stations = params["stations"].as_array();
      uwb_range_logger_.write_line(u8"已自动识别基站数量为 " + std::to_string(stations.size()));
      for (size_t index = 0; index < stations.size(); ++index) {
        const auto& station = stations[index].as_object();
        const std::string uuid6 = station.find("uuid6") != station.end()
          ? uwb_host_config::normalize_uuid6(station.at("uuid6").as_string()) : std::string();
        const double x = station.find("x") != station.end() ? station.at("x").as_number() : 0.0;
        const double y = station.find("y") != station.end() ? station.at("y").as_number() : 0.0;
        uwb_range_logger_.write_line(u8"已按标定帧绑定地址角色: 0x" + uuid6 +
                                     u8" -> 基站节点" + std::to_string(index));
        std::ostringstream coordinateLine;
        coordinateLine << u8"已用标定帧更新基站" << index << u8"坐标输入: ("
                       << std::fixed << std::setprecision(6)
                       << x << ", " << y << ", 0.000000)";
        uwb_range_logger_.write_line(coordinateLine.str());
      }
    }
  } catch (...) {
    uwb_range_logger_.write_line(u8"[自动标定] 基站配置快照解析失败");
  }
  {
    std::lock_guard<std::mutex> lock(map_mtx_);
    if(uwb_calibration_mode_active_.load()!=active)resident_pending_={};
    uwb_calibration_mode_deadline_ms_.store(active ? epoch_ms_now()+ttlMs : 0);
    uwb_calibration_mode_active_.store(active);
  }
  const int64_t deadlineMs = uwb_calibration_mode_deadline_ms_.load();
  uwb_range_logger_.write_line(active
    ? u8"[\u81ea\u52a8\u6807\u5b9a] \u6536\u5230 MODE \u6307\u4ee4，\u8fdb\u5165\u6807\u5b9a\u6a21\u5f0f，\u7b49\u5f85\u6863\u4f4d\u7ed1\u5b9a..."
    : u8"[\u81ea\u52a8\u6807\u5b9a] \u6536\u5230END2\u6307\u4ee4，\u6807\u5b9a\u6d41\u7a0b\u5f7b\u5e95\u7ed3\u675f\u3002");

  const std::string text = active
    ? "[UWB_CAL] backend 已进入标定采样模式：测距事件保持原始距离，不套用标定缓存修正"
    : "[UWB_CAL] backend 已退出标定采样模式：后续测距恢复使用标定缓存修正";
  sb::Logger::info(text);
  simple_json::Value ev = simple_json::object();
  ev["kind"] = "event";
  ev["event"] = "status_line";
  ev["data"] = simple_json::object();
  ev["data"]["text"] = text;
  push_event(ev);

  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response";
  resp["id"] = id;
  resp["status"] = "ok";
  resp["result"] = simple_json::object();
  resp["result"]["active"] = active;
  resp["result"]["ttl_ms"] = (double)(active ? ttlMs : 0);
  resp["result"]["coord_meters_decimals"] = 3;
  resp["result"]["deadline_ms"] = (double)deadlineMs;
  std::lock_guard<std::mutex> lk(ctrl_mtx_);
  if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_set_uwb_range_logging(const std::string& id, const simple_json::Value& params){
  bool enabled = uwb_range_logger_.enabled();
  bool hasValue = false;
  try {
    if (params.contains("enabled")) {
      enabled = params["enabled"].as_bool();
      hasValue = true;
    } else if (params.contains("active")) {
      enabled = params["active"].as_bool();
      hasValue = true;
    }
  } catch (...) {
    hasValue = false;
  }

  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response";
  resp["id"] = id;
  if (!hasValue) {
    resp["status"] = "error";
    resp["error"] = simple_json::object();
    resp["error"]["code"] = "invalid_uwb_range_logging_params";
    resp["error"]["message"] = "params.enabled must be a boolean";
  } else {
    uwb_range_logger_.set_enabled(enabled);
    const std::string text = enabled
      ? "[UWB_RANGE] per-measurement range logging enabled"
      : "[UWB_RANGE] per-measurement range logging disabled";
    sb::Logger::info(text);
    uwb_range_logger_.write_line(text);

    resp["status"] = "ok";
    resp["result"] = simple_json::object();
    resp["result"]["enabled"] = enabled;

    simple_json::Value ev = simple_json::object();
    ev["kind"] = "event";
    ev["event"] = "uwb_range_logging_changed";
    ev["data"] = simple_json::object();
    ev["data"]["enabled"] = enabled;
    push_event(ev);
  }
  std::lock_guard<std::mutex> lk(ctrl_mtx_);
  if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_get_uwb_range_logging(const std::string& id, const simple_json::Value& /*params*/){
  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response";
  resp["id"] = id;
  resp["status"] = "ok";
  resp["result"] = simple_json::object();
  resp["result"]["enabled"] = uwb_range_logger_.enabled();
  std::lock_guard<std::mutex> lk(ctrl_mtx_);
  if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

void SplitBackendServer::act_uwb_calibration_update(const std::string& id, const simple_json::Value& params){
  simple_json::Value resp = simple_json::object();
  resp["kind"] = "response";
  resp["id"] = id;

  int channel = 0;
  double coordMeters = 0;
  std::string uuid6;
  std::vector<double> samples;
  try {
    channel = static_cast<int>(params["channel"].as_number());
    coordMeters = calibration_meters(params["coord_meters"].as_number());
    if (params.contains("uuid6")) uuid6 = params["uuid6"].as_string();
    const auto& arr = params["samples"].as_array();
    samples.reserve(arr.size());
    for (const auto& value : arr) {
      samples.push_back(value.as_number());
    }
  } catch (...) {
    resp["status"] = "error";
    simple_json::Value err = simple_json::object();
    err["code"] = "invalid_params";
    err["message"] = "channel, coord_meters and samples are required";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }

  if (samples.size() < 3 || samples.size() > 5) {
    resp["status"] = "error";
    simple_json::Value err = simple_json::object();
    err["code"] = "invalid_sample_count";
    err["message"] = "UWB calibration requires 3 to 5 samples";
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }

  double minValue = samples.front();
  double maxValue = samples.front();
  simple_json::Value sampleArray = simple_json::array();
  for (double sample : samples) {
    minValue = std::min(minValue, sample);
    maxValue = std::max(maxValue, sample);
    sampleArray.as_array().push_back(sample);
  }
  std::vector<BackendUwbRangeSample> biasSamples;
  biasSamples.reserve(samples.size());
  const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    clock_sys::now().time_since_epoch()).count();
  for (double sample : samples) {
    biasSamples.push_back(BackendUwbRangeSample{sample, nowMs});
  }
  const double actualMeters = static_cast<double>(coordMeters);
  if (!uuid6.empty()) {
    for (char& ch : uuid6) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    std::ostringstream bindingLine;
    bindingLine << u8"[\u81ea\u52a8\u6807\u5b9a] \u7ed1\u5b9a: UUID=0x" << uuid6 << " -> "
                << std::fixed << std::setprecision(3) << actualMeters << "m";
    uwb_range_logger_.write_line(bindingLine.str());
  }
  const BackendUwbBiasResult biasResult = backend_compute_uwb_bias(biasSamples, actualMeters, nowMs);
  if (!biasResult.ok) {
    resp["status"] = "error";
    simple_json::Value err = simple_json::object();
    err["code"] = "calibration_compute_failed";
    err["message"] = biasResult.error.empty() ? std::string("UWB calibration compute failed") : biasResult.error;
    resp["error"] = err;
    std::lock_guard<std::mutex> lk(ctrl_mtx_);
    if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
    return;
  }
  const double averageMeters = biasResult.measured_dist;
  const double offsetMeters = biasResult.bias;

  simple_json::Value result = simple_json::object();
  result["channel"] = channel;
  result["coord_meters"] = coordMeters;
  result["uuid6"] = uuid6;
  result["sample_count"] = biasResult.sample_count;
  result["received_sample_count"] = static_cast<int>(samples.size());
  result["samples"] = sampleArray;
  result["average_meters"] = averageMeters;
  result["actual_meters"] = actualMeters;
  result["offset_meters"] = offsetMeters;
  result["final_dis"] = averageMeters + offsetMeters;
  result["min_meters"] = minValue;
  result["max_meters"] = maxValue;
  result["updated_at"] = iso_time(clock_sys::now());

  try {
    UwbCalibrationEntry entry;
    entry.channel = channel;
    entry.coord_meters = coordMeters;
    entry.uuid6 = uuid6;
    entry.sample_count = biasResult.sample_count;
    entry.received_sample_count = samples.size();
    entry.average_meters = averageMeters;
    entry.actual_meters = actualMeters;
    entry.offset_meters = offsetMeters;
    entry.min_meters = minValue;
    entry.max_meters = maxValue;
    entry.updated_at = result["updated_at"].as_string();
    {
      std::lock_guard<std::mutex> lk(uwb_calibration_mtx_);
      uwb_calibration_by_key_[make_uwb_calibration_key(channel, coordMeters)] = entry;
    }
    bool global=false;
    {std::scoped_lock lk(map_mtx_,uwb_calibration_mtx_);global=scope_id_.empty();result["scope_epoch"]=scope_epoch_;if(!global)result["snapshot"]=scope_snapshot_locked();}
    if(global){save_uwb_calibration_cache(&result);result["path"]=uwb_calibration_cache_path().string();}
  } catch (...) {
    // Calculation result is still useful even if persistence fails.
  }

  resp["status"] = "ok";
  resp["result"] = result;

  simple_json::Value ev = simple_json::object();
  ev["kind"] = "event";
  ev["event"] = "uwb_calibration_result";
  ev["data"] = result;
  push_event(ev);

  std::lock_guard<std::mutex> lk(ctrl_mtx_);
  if (ctrl_client_ != INVALID_SOCKET) send_json(ctrl_client_, resp);
}

// ---- One-shot save of previously received DAT data (per device single .dat) ----
void SplitBackendServer::act_save_data(const std::string& id, const simple_json::Value& params){
  (void)params;
  const std::filesystem::path baseDir = save_data_base_dir();
  std::error_code ec; std::filesystem::create_directories(baseDir, ec);
  int success = 0, fail = 0;
  simple_json::Value results = simple_json::array();
  std::map<std::string, RawDeviceFrameBuffer> snapshot;
  {
    std::lock_guard<std::mutex> g(raw_data_mtx_);
    // 原地交换：将当前累计数据整体转移到 snapshot，并立即清空内存占用
    snapshot.swap(raw_device_data_);
  }
  const auto now_t = clock_sys::to_time_t(clock_sys::now());
  for (auto &kv : snapshot){
    const std::string ip = kv.first;
    auto &buffer = kv.second;
    if (buffer.frames.empty() || buffer.bytes == 0u) { ++fail; continue; }
    std::vector<uint8_t> bytes;
    bytes.reserve(buffer.bytes);
    for (auto& frame : buffer.frames) {
      bytes.insert(bytes.end(), frame.begin(), frame.end());
    }
    // 文件统一保存在 data 目录；不再按 UUID 建子目录
    std::string suffix;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      auto it = sensors_meta_.find(ip);
      if (it!=sensors_meta_.end()) suffix = it->second.uuidSuffix(6);
    }
#ifdef _WIN32
    std::tm tm_buf{}; localtime_s(&tm_buf, &now_t);
#else
    std::tm tm_buf{}; localtime_r(&now_t, &tm_buf);
#endif
    char ts[32]{}; std::strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tm_buf);
    const std::string fileName = !suffix.empty()
      ? (std::string("data_") + suffix + "_" + ts + "_" + std::to_string(bytes.size()) + ".dat")
      : (std::string("data_") + ip + "_" + ts + "_" + std::to_string(bytes.size()) + ".dat");
    std::filesystem::path path = baseDir / fileName;
    std::ofstream f(path, std::ios::binary);
    if (!f.is_open()) { ++fail; continue; }
    f.write(reinterpret_cast<const char*>(bytes.data()), (std::streamsize)bytes.size()); f.close();
    ++success;
    // notify UI status line for each saved device
    try{
      simple_json::Value evt = simple_json::object(); evt["kind"]="event"; evt["event"]="status_line";
      simple_json::Value d = simple_json::object(); d["text"] = std::string("[保存数据] ") + device_label(ip) + " -> " + path.string(); evt["data"]=d; push_event(evt);
    }catch(...){ }
    // result item
    simple_json::Value e = simple_json::object(); e["ip"]=ip; e["path"]=path.string(); e["bytes"]=(double)bytes.size(); results.as_array().push_back(e);
  }
  // response
  simple_json::Value resp = simple_json::object();
  resp["kind"]="response"; resp["id"]=id; resp["status"]="ok";
  simple_json::Value r = simple_json::object(); r["saved"] = success; r["skipped"] = fail; r["results"] = results; resp["result"] = r;
  std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
}

// ---- Auto Adjust (GAIN) UI actions ----
void SplitBackendServer::act_adjust_mode_start(const std::string& id, const simple_json::Value& params){
  try{
    AdjustParams ap; // defaults
    std::vector<std::string> targets;
    bool all=false;
    if (params.contains("ips")){
      if (params["ips"].is_string() && params["ips"].as_string()=="all") all=true;
      else if (params["ips"].is_array()){
        for (auto &v : params["ips"].as_array()){ targets.push_back(v.as_string()); }
      }
    }
    if (params.contains("cooldown_ms")) {
      try {
        const unsigned long requested = std::stoul(params["cooldown_ms"].as_string());
        ap.cooldown_ms = static_cast<uint32_t>(std::clamp<unsigned long>(requested, 0ul, 60000ul));
      } catch (...) {
        // Keep the safe default when the UI sends malformed input.
      }
    }
    if (params.contains("dry_run")) {
      auto s = params["dry_run"].as_string(); ap.dry_run = (s=="1"||s=="true");
    }
    std::vector<std::string> applyIps;
    if (all){
      std::lock_guard<std::mutex> lk(map_mtx_);
      for (auto &kv : sensors_conns_) applyIps.push_back(kv.first);
    }else{
      applyIps = targets;
    }

    const auto queueMinimumGain = [this, &ap](const std::string& targetIp) {
      std::vector<uint8_t> pkt(19, 0);
      pkt[0]='A'; pkt[1]='T'; pkt[2]='+'; pkt[3]=0x00;
      pkt[4]='G'; pkt[5]='A'; pkt[6]='I'; pkt[7]='N';
      // TPL1401 mode 3 follows A(N)=A0*N0/N: the largest non-zero
      // position is the minimum-sensitivity starting point for calibration.
      const uint64_t para = (static_cast<uint64_t>(ap.model3_max) << 32) | 3u;
      for (int index = 0; index < 8; ++index) {
        pkt[8 + index] = static_cast<uint8_t>((para >> (8 * index)) & 0xFFu);
      }
      pkt[16]='E'; pkt[17]='A'; pkt[18]='T';
      AutoGainCommand command;
      command.type = AutoGainCommand::Type::Set;
      command.ip = targetIp;
      command.packet = std::move(pkt);
      command.current_gain = ap.model3_default;
      command.target_gain = ap.model3_max;
      command.success_status = std::string("[ADJ] ") + device_label(targetIp)
        + " 已设为最低灵敏度，等待有效波形测量";
      command.failure_status = std::string("[ADJ] ") + device_label(targetIp)
        + " 设置最低灵敏度失败";
      return enqueue_auto_gain_command(std::move(command));
    };

    const auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> lk(adjust_mtx_);
      for (auto &ip: applyIps){
        adjust_on_[ip] = true;
        adjust_cfg_[ip] = ap;
        if (!last_set_model3_.count(ip)) last_set_model3_[ip] = ap.model3_default;
        if (!last_set_model4_.count(ip)) last_set_model4_[ip] = ap.model4_default;
        adjust_start_model3_[ip] = last_set_model3_.count(ip) ? last_set_model3_[ip] : ap.model3_default;
        adjust_start_model3_pending_[ip] = true;
        adjust_impact_sequence_[ip] = 0;
        adjust_missing_streak_[ip] = 0;
        pending_model3_target_.erase(ip);
        auto_last_commanded_model3_.erase(ip);
        AdjustRuntimeState runtime;
        runtime.model3_low_bound = ap.model3_min;
        runtime.model3_high_bound = ap.model3_max;
        adjust_runtime_[ip] = runtime;
        // 开启自动调节后首个有效波形立即参与调节，不再额外等待一轮。
        adjust_cooldown_until_[ip] = now;
      }
    }
    begin_auto_gain_session();
    int minimumGainSentCount = 0;
    for (const auto& ip : applyIps) {
      if (queueMinimumGain(ip)) ++minimumGainSentCount;
    }
    // response ok
    simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="ok";
    {
      std::lock_guard<std::mutex> lk2(ctrl_mtx_);
      if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
    }
    // Release ctrl_mtx_ before push_event(), which also acquires it.
    // status line to UI
    try{
      simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object();
      if (all) ev["data"]["text"] = std::string("[ADJ] 已开启自动调节 (全设备) 自动计算VREF档位")
        + ", 目标峰值=66.7%FS"
        + ", 无震动不调"
        + ", 先设最低灵敏度后测量"
        + ", 已排队=" + std::to_string(minimumGainSentCount) + " 台";
      else {
        std::ostringstream oss; oss << "[ADJ] 已开启自动调节 目标数=" << applyIps.size()
          << " 自动计算VREF档位"
          << " 目标峰值=66.7%FS"
          << " 无震动不调"
          << " 先设最低灵敏度后测量"
          << " 已排队=" << minimumGainSentCount << " 台";
        ev["data"]["text"] = oss.str();
      }
      push_event(ev);
    }catch(...){ }
  }catch(...){
    simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="error"; simple_json::Value err=simple_json::object(); err["code"]="adjust_start_failed"; resp["error"]=err; std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
  }
}

void SplitBackendServer::act_adjust_mode_stop(const std::string& id, const simple_json::Value& params){
  try{
    std::vector<std::string> targets; bool all=false;
    if (params.contains("ips")){
      if (params["ips"].is_string() && params["ips"].as_string()=="all") all=true;
      else if (params["ips"].is_array()) for (auto &v : params["ips"].as_array()) targets.push_back(v.as_string());
    }
    std::vector<std::string> applyIps;
    if (all){
      // 关闭时不能重新以当前 TCP 在线列表为准：设备可能在自动调节期间
      // 短暂掉线，但软件仍应反馈本轮已经记录的前后增益值。
      std::lock_guard<std::mutex> lk(adjust_mtx_);
      std::set<std::string> recordedIps;
      for (const auto& kv : adjust_start_model3_) recordedIps.insert(kv.first);
      for (const auto& kv : auto_last_commanded_model3_) recordedIps.insert(kv.first);
      for (const auto& kv : adjust_on_) if (kv.second) recordedIps.insert(kv.first);
      applyIps.assign(recordedIps.begin(), recordedIps.end());
    } else applyIps = targets;
    simple_json::Value result = simple_json::object();
    simple_json::Value devices = simple_json::array();
    bool anyAdjustmentStillEnabled = false;
    {
      std::lock_guard<std::mutex> lk(adjust_mtx_);
      for (auto &ip: applyIps){
        uint8_t beforeModel3 = 128;
        uint8_t afterModel3 = 128;
        auto itStart = adjust_start_model3_.find(ip);
        if (itStart != adjust_start_model3_.end()) beforeModel3 = itStart->second;
        else {
          auto itCur = last_set_model3_.find(ip);
          if (itCur != last_set_model3_.end()) beforeModel3 = itCur->second;
        }
        auto itCommanded = auto_last_commanded_model3_.find(ip);
        if (itCommanded != auto_last_commanded_model3_.end()) afterModel3 = itCommanded->second;
        else {
          auto itCur = last_set_model3_.find(ip);
          if (itCur != last_set_model3_.end()) afterModel3 = itCur->second;
        }
        simple_json::Value row = simple_json::object();
        row["ip"] = ip;
        row["model3_before"] = static_cast<double>(beforeModel3);
        row["model3_after"] = static_cast<double>(afterModel3);
        devices.as_array().push_back(row);
        adjust_on_[ip] = false;
        adjust_runtime_.erase(ip);
        adjust_start_model3_.erase(ip);
        adjust_start_model3_pending_.erase(ip);
        pending_model3_target_.erase(ip);
        auto_last_commanded_model3_.erase(ip);
        adjust_impact_sequence_.erase(ip);
        adjust_missing_streak_.erase(ip);
      }
      for (const auto& entry : adjust_on_) {
        if (entry.second) {
          anyAdjustmentStillEnabled = true;
          break;
        }
      }
    }
    if (!anyAdjustmentStillEnabled) finish_auto_gain_session();
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      for (auto &row : devices.as_array()) {
        try{
          const std::string ip = row.as_object().at("ip").as_string();
          auto it = sensors_meta_.find(ip);
          if (it != sensors_meta_.end() && it->second.hasUuid()) row.as_object()["uuid_suffix"] = it->second.uuidSuffix(6);
        }catch(...){ }
      }
    }
    result["devices"] = devices;
    result["count"] = static_cast<double>(devices.as_array().size());
    simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="ok"; resp["result"] = result;
    {
      std::lock_guard<std::mutex> lk2(ctrl_mtx_);
      if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp);
    }
    try{ simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object(); ev["data"]["text"]=std::string("[ADJ] 已关闭自动调节"); push_event(ev);}catch(...){ }
  }catch(...){ simple_json::Value resp = simple_json::object(); resp["kind"]="response"; resp["id"]=id; resp["status"]="error"; simple_json::Value err=simple_json::object(); err["code"]="adjust_stop_failed"; resp["error"]=err; std::lock_guard<std::mutex> lk2(ctrl_mtx_); if (ctrl_client_!=INVALID_SOCKET) send_json(ctrl_client_, resp); }
}

void SplitBackendServer::maybe_adjust_gain(const std::string& ip,
                         const AutoAdjustWaveMetrics& metrics,
                         uint8_t bit_depth,
                         uint64_t event_timestamp_us){
  AdjustParams ap;
  bool enabled=false;
  bool adjustmentEligible=true;
  uint8_t curModel3=128;
  uint64_t impactSequence=0;
  std::string uuid;
  auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    auto it = adjust_on_.find(ip); enabled = (it!=adjust_on_.end() && it->second);
    if (!enabled) return;
    auto itc = adjust_cfg_.find(ip); if (itc!=adjust_cfg_.end()) ap = itc->second;
    // 以软件最近一次成功下发的 GAIN 作为当前值；尚未下发时回退到
    // 最近已知值，避免等待/重复的设备回包覆盖软件状态。
    auto itCommanded = auto_last_commanded_model3_.find(ip);
    if (itCommanded != auto_last_commanded_model3_.end()) {
      curModel3 = itCommanded->second;
    } else {
      auto itg3 = last_set_model3_.find(ip);
      curModel3 = (itg3 != last_set_model3_.end()) ? itg3->second : ap.model3_default;
    }
    // 每个独立黄点都必须独立触发一次调节；不能因为上一条 GAIN 指令
    // 尚未收到设备回包，就跳过当前黄点。当前增益以最近一次成功下发值为准。
    auto itDue = adjust_cooldown_until_.find(ip);
    if (itDue!=adjust_cooldown_until_.end() && now < itDue->second) adjustmentEligible = false;
    auto itSequence = adjust_impact_sequence_.find(ip);
    impactSequence = (itSequence == adjust_impact_sequence_.end()) ? 1 : ++itSequence->second;
    adjust_impact_sequence_[ip] = impactSequence;
  }
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto it = sensors_meta_.find(ip);
    uuid = it != sensors_meta_.end() ? it->second.uuidSuffix(6) : std::string();
  }
  if (uuid.empty()) uuid = ip;

  if (event_timestamp_us == 0) {
    event_timestamp_us = static_cast<uint64_t>(epoch_ms_now()) * 1000u;
  }
#if !SB_USE_LEGACY_AUTO_GAIN
  {
  // Meeting-defined calibration is a bounded, per-device operation.  It does
  // not use peer-miss compensation and never keeps changing gain after pass.
  if (!metrics.vibration_detected || metrics.event_sample_count == 0 || !adjustmentEligible) return;
  constexpr double kTargetFs = 2.0 / 3.0;
  constexpr double kVerifyToleranceFs = 0.05;
  uint32_t attempts = 0;
  AdjustRuntimeState::Phase phase = AdjustRuntimeState::Phase::MeasureAtMinimumGain;
  {
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    auto& runtime = adjust_runtime_[ip];
    phase = runtime.phase;
    attempts = runtime.verification_attempts;
    if (phase == AdjustRuntimeState::Phase::Complete) return;
    if (phase == AdjustRuntimeState::Phase::VerifyTargetGain
        && std::fabs(metrics.event_peak_ratio - kTargetFs) <= kVerifyToleranceFs) {
      runtime.phase = AdjustRuntimeState::Phase::Complete;
      adjust_on_[ip] = false;
      enqueue_auto_gain_record(uuid, event_timestamp_us, impactSequence, curModel3,
                               20.0 * std::log10(std::max(metrics.event_peak_ratio, 1.0e-12)), false, curModel3);
      return;
    }
    if (phase == AdjustRuntimeState::Phase::VerifyTargetGain && attempts >= 2) {
      runtime.phase = AdjustRuntimeState::Phase::Complete;
      adjust_on_[ip] = false;
      return;
    }
    runtime.phase = AdjustRuntimeState::Phase::VerifyTargetGain;
    runtime.verification_attempts = attempts + (phase == AdjustRuntimeState::Phase::VerifyTargetGain ? 1u : 0u);
  }
  const int candidate = static_cast<int>(std::lround(
    static_cast<double>(curModel3) * std::max(0.02, metrics.event_peak_ratio) / kTargetFs));
  const uint8_t next = static_cast<uint8_t>(std::clamp(candidate,
    static_cast<int>(ap.model3_min), static_cast<int>(ap.model3_max)));
  if (next == curModel3) return;
  const uint64_t para = (static_cast<uint64_t>(next) << 32) | 3u;
  std::vector<uint8_t> packet(19, 0);
  packet[0]='A'; packet[1]='T'; packet[2]='+'; packet[3]=0; packet[4]='G'; packet[5]='A'; packet[6]='I'; packet[7]='N';
  for (int index = 0; index < 8; ++index) packet[8 + index] = static_cast<uint8_t>((para >> (8 * index)) & 0xFFu);
  packet[16]='E'; packet[17]='A'; packet[18]='T';
  AutoGainCommand command;
  command.type = AutoGainCommand::Type::Set; command.ip = ip; command.packet = std::move(packet);
  command.current_gain = curModel3; command.target_gain = next; command.impact_time_us = event_timestamp_us;
  command.impact_sequence = impactSequence; command.uuid = uuid;
  command.input_dbfs = 20.0 * std::log10(std::max(metrics.event_peak_ratio, 1.0e-12));
  command.success_status = std::string("[ADJ] ") + device_label(ip) + " mode3 " + std::to_string(curModel3)
    + " -> " + std::to_string(next) + "，目标=2/3FS，等待复测";
  command.failure_status = std::string("[ADJ] ") + device_label(ip) + " mode3 调平下发失败";
  enqueue_auto_gain_command(std::move(command));
  return;
  }
#endif
  // Device clocks are not guaranteed to be aligned to 50 ms.  Group peer
  // observations by host arrival time instead, so ordinary per-channel clock
  // skew cannot be mistaken for a missing waveform and trigger a GAIN write.
  constexpr uint64_t kPeerObservationWindowMs = 2000u;
  const uint64_t groupKey = static_cast<uint64_t>(epoch_ms_now()) / kPeerObservationWindowMs;
  struct MissingGainEvent {
    std::string ip;
    uint64_t time_us{0};
    uint64_t sequence{0};
  };
  std::vector<MissingGainEvent> missingGainEvents;
  {
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    auto& group = adjust_impact_groups_[groupKey];
    group.seen_devices.insert(ip);
    if (metrics.vibration_detected && metrics.event_sample_count > 0) {
      group.detected_devices.insert(ip);
      adjust_missing_streak_[ip] = 0;
    }
    auto itGroup = adjust_impact_group_sequence_.find(groupKey);
    if (itGroup == adjust_impact_group_sequence_.end()) {
      const uint64_t sequence = ++adjust_next_group_sequence_;
      adjust_impact_group_sequence_[groupKey] = sequence;
      adjust_impact_group_time_us_[groupKey] = event_timestamp_us;
      impactSequence = sequence;
    } else {
      impactSequence = itGroup->second;
      event_timestamp_us = adjust_impact_group_time_us_[groupKey];
    }
    std::set<std::string> enabledDevices;
    for (const auto& item : adjust_on_) {
      if (item.second) enabledDevices.insert(item.first);
    }
    bool allSeen = !enabledDevices.empty();
    for (const auto& device : enabledDevices) {
      if (group.seen_devices.find(device) == group.seen_devices.end()) {
        allSeen = false;
        break;
      }
    }
    if (allSeen && !group.missing_gain_applied) {
      for (const auto& device : enabledDevices) {
        if (group.detected_devices.find(device) == group.detected_devices.end()) {
          missingGainEvents.push_back(MissingGainEvent{device, event_timestamp_us, impactSequence});
        }
      }
      group.missing_gain_applied = true;
    }
    // Do not infer a missing peer from an older incomplete bucket.  A normal
    // packet can cross a bucket boundary, or be delayed by TCP scheduling;
    // treating that as a miss repeatedly writes GAIN during acquisition.
    while (adjust_impact_groups_.size() > 4096) adjust_impact_groups_.erase(adjust_impact_groups_.begin());
  }
  for (const auto& missing : missingGainEvents) {
    boost_missing_device_gain(missing.ip, missing.time_us, missing.sequence);
  }
  if (!metrics.vibration_detected || metrics.event_sample_count == 0) return;
  {
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    auto& devices = adjust_impact_group_devices_[groupKey];
    if (devices.find(ip) != devices.end()) return;
    devices.insert(ip);
    auto itGroup = adjust_impact_group_sequence_.find(groupKey);
    if (itGroup == adjust_impact_group_sequence_.end()) {
      impactSequence = ++adjust_next_group_sequence_;
      adjust_impact_group_sequence_[groupKey] = impactSequence;
      adjust_impact_group_time_us_[groupKey] = event_timestamp_us;
    } else {
      impactSequence = itGroup->second;
      event_timestamp_us = adjust_impact_group_time_us_[groupKey];
    }
    while (adjust_impact_group_devices_.size() > 4096) {
      adjust_impact_group_devices_.erase(adjust_impact_group_devices_.begin());
    }
    while (adjust_impact_group_sequence_.size() > 4096) {
      adjust_impact_group_sequence_.erase(adjust_impact_group_sequence_.begin());
    }
    while (adjust_impact_group_time_us_.size() > 4096) {
      adjust_impact_group_time_us_.erase(adjust_impact_group_time_us_.begin());
    }
  }
  {
    std::lock_guard<std::mutex> lok(ota_mtx_);
    if (ota_sessions_.count(ip)) adjustmentEligible = false;
  }

  const auto clampU8 = [](int value, int minValue, int maxValue) {
    if (value < minValue) value = minValue;
    if (value > maxValue) value = maxValue;
    return static_cast<uint8_t>(value);
  };
  const double inputDbfs = 20.0 * std::log10(std::max(metrics.event_peak_ratio, 1.0e-12));
  const auto recordImpact = [&](bool adjusted, uint8_t afterGain) {
    enqueue_auto_gain_record(uuid, event_timestamp_us, impactSequence, curModel3, inputDbfs, adjusted, afterGain);
  };
  if (!adjustmentEligible) {
    recordImpact(false, curModel3);
    return;
  }

  uint8_t nextModel3 = curModel3;
  std::string decisionText;
#if SB_USE_LEGACY_AUTO_GAIN
  // LEGACY_AUTO_GAIN_BEGIN: retained verbatim for immediate rollback.
  const double targetMid = (ap.target_low_ratio + ap.target_high_ratio) * 0.5;
  const double eventPeak = metrics.event_peak_ratio;
  const double lowAdjustThreshold = std::max(0.0, ap.target_low_ratio - 0.06);
  const double highAdjustThreshold = std::min(0.98, ap.target_high_ratio + 0.04);
  const size_t eventSamples = std::max<size_t>(metrics.event_sample_count, 1u);
  const double overshootRatio = static_cast<double>(metrics.overshoot_count) / static_cast<double>(eventSamples);
  const size_t effectiveOvershootThreshold = std::max<size_t>(3u, eventSamples / 48u);
  const bool sparseExplosive = (metrics.overshoot_count >= 2u && overshootRatio >= 0.03)
    || (metrics.overshoot_count >= 3u && overshootRatio >= 0.015);
  const bool clipping = (metrics.overshoot_count >= effectiveOvershootThreshold)
    || sparseExplosive
    || (metrics.event_peak_ratio >= 0.98)
    || (metrics.event_max_ratio >= 0.98)
    || (metrics.event_min_ratio <= -0.98);
  const bool tooLarge = clipping || (eventPeak > highAdjustThreshold);
  const bool tooSmall = !tooLarge && (eventPeak < lowAdjustThreshold);
  if (!tooLarge && !tooSmall) {
    recordImpact(false, curModel3);
    return;
  }

  const double safePeak = std::max(0.02, eventPeak);
  const double desiredPosition = static_cast<double>(curModel3) * (safePeak / targetMid);
  int candidateModel3 = static_cast<int>(std::lround(desiredPosition));
  if (tooLarge) candidateModel3 = std::max(candidateModel3, static_cast<int>(curModel3) + 1);
  else candidateModel3 = std::min(candidateModel3, static_cast<int>(curModel3) - 1);
  // 不再限制单次相对当前增益最多调整 30 步；仍由设备允许的
  // model3_min/model3_max（通常为 0~255）做最终范围限制。
  nextModel3 = clampU8(candidateModel3, ap.model3_min, ap.model3_max);

  const bool adjustGain = (nextModel3 != curModel3);
  if (!adjustGain) {
    recordImpact(false, curModel3);
    return;
  }

  {
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    auto itPending = adjust_start_model3_pending_.find(ip);
    if (itPending != adjust_start_model3_pending_.end() && itPending->second) itPending->second = false;
  }

  std::ostringstream oss;
  oss << "[ADJ] " << device_label(ip)
    << " 震动调VREF bit=" << static_cast<int>(bit_depth)
    << " fs_mean=" << std::fixed << std::setprecision(3) << metrics.frame_mean_ratio
    << " fs_noise=" << metrics.noise_floor_ratio
    << " fs_peak=" << metrics.event_peak_ratio
    << " fs_window=[" << metrics.event_min_ratio << ", " << metrics.event_max_ratio << "]"
    << " hold_band=[" << lowAdjustThreshold << ", " << highAdjustThreshold << "]"
      << " samples=" << metrics.event_sample_count << "/" << metrics.considered_samples
      << " overshoot=" << metrics.overshoot_count
      << " ratio=" << std::setprecision(4) << overshootRatio
      << " eff_n=" << effectiveOvershootThreshold
      << " target_fs=" << std::setprecision(3) << targetMid
      << " desired_model3=" << std::lround(desiredPosition)
      << " -> model3=" << static_cast<int>(nextModel3)
    << (tooSmall ? " (减小VREF以放大波形)" : " (增大VREF以压低波形)")
      << (ap.dry_run ? " (dry)" : "");
  decisionText = oss.str();
  // LEGACY_AUTO_GAIN_END
#else
  const double eventPeak = std::clamp(metrics.event_peak_ratio, 0.0, 1.5);
  const size_t eventSamples = std::max<size_t>(metrics.event_sample_count, 1u);
  const double overshootRatio = static_cast<double>(metrics.overshoot_count)
    / static_cast<double>(eventSamples);
  const size_t effectiveOvershootThreshold = std::max<size_t>(3u, eventSamples / 48u);
  const bool sparseExplosive = (metrics.overshoot_count >= 2u && overshootRatio >= 0.03)
    || (metrics.overshoot_count >= 3u && overshootRatio >= 0.015);
  const bool clipping = (metrics.overshoot_count >= effectiveOvershootThreshold)
    || sparseExplosive
    || (metrics.event_peak_ratio >= ap.clipping_ratio)
    || (metrics.event_max_ratio >= ap.clipping_ratio)
    || (metrics.event_min_ratio <= -ap.clipping_ratio);
  const bool tooLarge = clipping || eventPeak > ap.target_high_ratio;
  const bool tooSmall = !tooLarge && eventPeak < ap.target_low_ratio;
  if (!tooLarge && !tooSmall) {
    recordImpact(false, curModel3);
    return;
  }

  const double targetFs = clipping
    ? ap.clipping_target_ratio
    : (ap.target_low_ratio + ap.target_high_ratio) * 0.5;
  const double safePeak = std::max(0.02, eventPeak);
  const double desiredPosition = static_cast<double>(curModel3) * (safePeak / targetFs);
  int candidateModel3 = static_cast<int>(std::lround(desiredPosition));

  // TPL1401 position is inversely related to the observed waveform on this
  // board: lower code increases sensitivity, higher code attenuates it.
  // Limit by an observable amplitude change in dB, not by an arbitrary number
  // of DAC codes, because the same code delta has a different effect at 30 and 180.
  const double maxAdjustDb = clipping ? ap.clipping_max_adjust_db : ap.normal_max_adjust_db;
  const double maxFactor = std::pow(10.0, maxAdjustDb / 20.0);
  if (tooSmall) {
    const int maxSensitivityPosition = static_cast<int>(
      std::ceil(static_cast<double>(curModel3) / maxFactor));
    candidateModel3 = std::max(candidateModel3, maxSensitivityPosition);
    candidateModel3 = std::min(candidateModel3, static_cast<int>(curModel3) - 1);
  } else {
    const int maxAttenuationPosition = static_cast<int>(
      std::floor(static_cast<double>(curModel3) * maxFactor));
    candidateModel3 = std::min(candidateModel3, maxAttenuationPosition);
    candidateModel3 = std::max(candidateModel3, static_cast<int>(curModel3) + 1);
  }
  nextModel3 = clampU8(candidateModel3, ap.model3_min, ap.model3_max);

  const double safeCurrentPosition = std::max(1.0, static_cast<double>(curModel3));
  const double safeNextPosition = std::max(1.0, static_cast<double>(nextModel3));
  const double expectedChangeDb = std::fabs(20.0 * std::log10(safeCurrentPosition / safeNextPosition));
  const bool adjustGain = nextModel3 != curModel3
    && expectedChangeDb + 1.0e-9 >= ap.minimum_adjust_db;
  if (!adjustGain) {
    recordImpact(false, curModel3);
    return;
  }

  {
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    auto itPending = adjust_start_model3_pending_.find(ip);
    if (itPending != adjust_start_model3_pending_.end() && itPending->second) itPending->second = false;
  }

  std::ostringstream oss;
  oss << "[ADJ] " << device_label(ip)
      << " ADC-FS controller bit=" << static_cast<int>(bit_depth)
      << " peak_fs=" << std::fixed << std::setprecision(3) << eventPeak
      << " hold=[" << ap.target_low_ratio << ',' << ap.target_high_ratio << ']'
      << " target_fs=" << targetFs
      << " clipping=" << (clipping ? 1 : 0)
      << " expected_change_db=" << std::setprecision(2) << expectedChangeDb
      << " desired_model3=" << std::lround(desiredPosition)
      << " model3=" << static_cast<int>(curModel3)
      << "->" << static_cast<int>(nextModel3)
      << (tooSmall ? " (increase sensitivity)" : " (attenuate)")
      << (ap.dry_run ? " (dry)" : "");
  decisionText = oss.str();
#endif

  try {
    simple_json::Value ev = simple_json::object();
    ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object();
    ev["data"]["text"] = decisionText;
    push_event(ev);
  } catch (...) {
  }

  if (ap.dry_run) {
    recordImpact(true, nextModel3);
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    adjust_cooldown_until_[ip] = std::chrono::steady_clock::now()
      + std::chrono::milliseconds(ap.cooldown_ms);
    return;
  }

  const uint64_t para = (static_cast<uint64_t>(nextModel3) << 32) | 3u;
  std::vector<uint8_t> packet(19, 0);
  packet[0]='A'; packet[1]='T'; packet[2]='+'; packet[3]=0x00;
  packet[4]='G'; packet[5]='A'; packet[6]='I'; packet[7]='N';
  for (int index = 0; index < 8; ++index) {
    packet[8 + index] = static_cast<uint8_t>((para >> (8 * index)) & 0xFFu);
  }
  packet[16]='E'; packet[17]='A'; packet[18]='T';

  AutoGainCommand command;
  command.type = AutoGainCommand::Type::Set;
  command.ip = ip;
  command.packet = std::move(packet);
  command.current_gain = curModel3;
  command.target_gain = nextModel3;
  command.impact_time_us = event_timestamp_us;
  command.impact_sequence = impactSequence;
  command.input_dbfs = inputDbfs;
  command.uuid = uuid;
  command.failure_status = decisionText + " (GAIN命令未排队，波形接收未受阻)";
  if (!enqueue_auto_gain_command(std::move(command))) {
    recordImpact(false, curModel3);
    try {
      simple_json::Value ev = simple_json::object();
      ev["kind"] = "event";
      ev["event"] = "status_line";
      ev["data"] = simple_json::object();
      ev["data"]["text"] = decisionText + " (GAIN命令未排队，波形接收未受阻)";
      push_event(ev);
    } catch (...) {
    }
  }
}
