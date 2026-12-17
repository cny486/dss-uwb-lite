#include "../include/backend.h"
#include "logger.h"
#include "battery_runtime_estimator.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <iomanip>
#include <ctime>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <stdexcept>
#ifdef _WIN32
#  include <windows.h>
#endif

using namespace std::chrono;

namespace {

std::string gps_state_name(uint8_t state) {
  static const char* names[] = {"DISABLED", "INITIALIZING", "WAIT_VALID", "VALID", "FAULT"};
  return state < 5u ? names[state] : "UNKNOWN";
}

std::string gps_reason_name(uint8_t reason) {
  static const char* names[] = {"NONE", "WAIT_NMEA", "FIX_INVALID", "PPS_MISSING",
    "WAIT_PAIR", "MODULE_NO_RESPONSE", "NMEA_TIMEOUT", "INIT_FAILED"};
  return reason < 8u ? names[reason] : "UNKNOWN";
}

bool convert_battery_raw_to_mv(uint64_t raw, uint32_t* millivolts) {
  if (!millivolts || raw > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) / 6ULL) {
    return false;
  }
  *millivolts = static_cast<uint32_t>(raw * 6ULL);
  return true;
}

std::string enum_name(uint32_t value, std::initializer_list<const char*> names) {
  if (value < names.size()) {
    auto it = names.begin();
    std::advance(it, static_cast<std::ptrdiff_t>(value));
    if (*it) return *it;
  }
  return std::string("UNKNOWN(") + std::to_string(value) + ')';
}

std::string phase_name(uint32_t value) { return enum_name(value, {"BOOT", "SELF_TEST", "READY", "RUNNING", "TRANSITIONING", "DEGRADED", "SLEEP_PREPARE", "OTA_APPLY", "FAULT"}); }
std::string acquisition_name(uint32_t value) { return enum_name(value, {"STOPPED", "STARTING", "RUNNING", "CALIBRATING", "TRIGGER_ARMED", "TRIGGERED_RECORDING", "STOPPING", "ERROR"}); }
std::string network_name(uint32_t value) { return enum_name(value, {"OFF", "WIFI_CONNECTING", "IP_READY", "TCP_CONNECTING", "TCP_ONLINE", "RETRY_BACKOFF", "ERROR"}); }
std::string time_name(uint32_t value) { return enum_name(value, {"UNSYNCED", "SYNCING_NTP", "NTP_VALID", "SYNCING_PPS", "PPS_VALID", "HOLDOVER", "LOST"}); }
std::string storage_name(uint32_t value) { return enum_name(value, {"UNAVAILABLE", "MOUNTING", "READY", "WRITING", "FILE_TRANSFER", "MAINTENANCE", "ERROR"}); }
std::string ota_name(uint32_t value) { return enum_name(value, {"IDLE", "DOWNLOADING", "DOWNLOADED", "VERIFYING", "READY_TO_APPLY", "APPLYING", "ROLLBACK_CHECK", "FAILED"}); }
std::string power_name(uint32_t value) { return enum_name(value, {"ACTIVE", "SLEEP_PENDING", "QUIESCING", "DEEP_SLEEP", "WAKE_RECOVERY"}); }
std::string uwb_name(uint32_t value) { return enum_name(value, {"DISABLED", "INITIALIZING", "IDLE", "SWITCHING", "TIME_MASTER", "TIME_SLAVE", "RANGING_MASTER", "RANGING_SLAVE", "RECOVERING", "ERROR"}); }

std::string status_time_now() {
  char timeBuf[32]{};
  const std::time_t now = std::time(nullptr);
  std::tm tmBuf{};
#ifdef _WIN32
  localtime_s(&tmBuf, &now);
#else
  localtime_r(&now, &tmBuf);
#endif
  std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", &tmBuf);
  return std::string(timeBuf);
}

std::string sts3_bytes_to_hex(const uint8_t* data, size_t length) {
  if (!data || length == 0) return {};
  std::ostringstream oss;
  oss << std::uppercase << std::hex << std::setfill('0');
  for (size_t i = 0; i < length; ++i) oss << std::setw(2) << static_cast<unsigned int>(data[i]);
  return oss.str();
}

bool sts3_decode_padded_ascii(const uint8_t* data, size_t length, std::string* text) {
  if (!data || !text || length == 0) return false;
  size_t end = 0;
  while (end < length && data[end] != 0) {
    if (data[end] < 0x20u || data[end] > 0x7Eu) return false;
    ++end;
  }
  if (end == 0) return false;
  if (end < length) {
    for (size_t i = end; i < length; ++i) if (data[i] != 0) return false;
  } else {
    // A full 32-byte printable string is also accepted by the protocol.
  }
  *text = std::string(reinterpret_cast<const char*>(data), end);
  return true;
}

const char* sts3_sync_source_name(uint8_t source) {
  switch (source) {
    case 0: return "NONE";
    case 1: return "UWB";
    case 2: return "GPS";
    case 3: return "RMT";
    case 4: return "NTP";
    default: return "UNKNOWN";
  }
}

const char* sts3_sleep_phase_name(uint8_t phase) {
  switch (phase) {
    case 0: return "IDLE";
    case 1: return "ARMED";
    case 2: return "TRIGGERED";
    case 3: return "ENTERING";
    case 4: return "ERROR";
    default: return "UNKNOWN";
  }
}

uint32_t read_be32(const std::vector<uint8_t>& frame, size_t offset) {
  return (static_cast<uint32_t>(frame[offset]) << 24)
    | (static_cast<uint32_t>(frame[offset + 1]) << 16)
    | (static_cast<uint32_t>(frame[offset + 2]) << 8)
    | static_cast<uint32_t>(frame[offset + 3]);
}

uint64_t read_be64(const std::vector<uint8_t>& frame, size_t offset) {
  uint64_t value = 0;
  for (size_t index = 0; index < 8; ++index) value = (value << 8) | static_cast<uint64_t>(frame[offset + index]);
  return value;
}

}  // namespace

void SplitBackendServer::publish_battery_alarm_if_needed(const std::string& ip,
                                                         uint32_t battery_mv,
                                                         int battery_percent) {
  bool shouldPublish = false;
  {
    std::lock_guard<std::mutex> lk(battery_alarm_mtx_);
    const bool wasLow = battery_low_alarm_active_[ip];
    const bool isLow = battery_percent < 20;
    battery_low_alarm_active_[ip] = isLow;
    shouldPublish = isLow && !wasLow;
  }
  if (!shouldPublish) return;
  char timeBuf[32]{};
  const std::time_t now = std::time(nullptr);
  std::tm tmBuf{};
#ifdef _WIN32
  localtime_s(&tmBuf, &now);
#else
  localtime_r(&now, &tmBuf);
#endif
  std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", &tmBuf);
  const std::string label = device_label(ip);
  std::ostringstream message;
  message << "设备电量低于20%--电压 " << std::fixed << std::setprecision(3)
          << (static_cast<double>(battery_mv) / 1000.0) << "V，电量 "
          << battery_percent << "%";
  try {
    simple_json::Value ev = simple_json::object();
    ev["kind"] = "event"; ev["event"] = "battery_low"; ev["data"] = simple_json::object();
    ev["data"]["ip"] = ip; ev["data"]["uuid_suffix"] = label;
    ev["data"]["time"] = std::string(timeBuf);
    ev["data"]["battery_mv"] = static_cast<double>(battery_mv);
    ev["data"]["battery_percent"] = battery_percent;
    ev["data"]["threshold_percent"] = 20;
    ev["data"]["message"] = message.str();
    push_event(ev);
    sb::Logger::warn(std::string("[BAT_LOW] ") + label + " " + message.str());
  } catch (...) {
  }
}

namespace {

std::filesystem::path status_log_base_dir(){
#ifdef _WIN32
  char pathBuf[MAX_PATH]{};
  DWORD len = GetModuleFileNameA(nullptr, pathBuf, MAX_PATH);
  std::filesystem::path exeDir = (len == 0 || len >= MAX_PATH)
    ? std::filesystem::current_path()
    : std::filesystem::path(std::string(pathBuf, len)).parent_path();
#else
  std::filesystem::path exeDir = std::filesystem::current_path();
#endif
  return exeDir / "xls";
}

std::string sanitize_status_file_token(std::string value){
  if (value.empty()) return std::string("unknown");
  for (char& ch : value) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (!(std::isalnum(u) || ch == '_' || ch == '-')) ch = '_';
  }
  return value;
}

std::string status_date_token(const std::string& timeText){
  if (timeText.size() >= 10) {
    std::string ymd = timeText.substr(0, 10);
    ymd.erase(std::remove(ymd.begin(), ymd.end(), '-'), ymd.end());
    if (ymd.size() == 8 && std::all_of(ymd.begin(), ymd.end(), [](unsigned char c){ return std::isdigit(c) != 0; })) {
      return ymd;
    }
  }
  const auto now = std::chrono::system_clock::now();
  std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm_buf{};
#ifdef _WIN32
  localtime_s(&tm_buf, &t);
#else
  localtime_r(&t, &tm_buf);
#endif
  char buf[16]{};
  std::strftime(buf, sizeof(buf), "%Y%m%d", &tm_buf);
  return std::string(buf);
}

std::string status_file_stem(const std::string& uuid6, const std::string& ip, const std::string& timeText){
  const std::string idPart = sanitize_status_file_token(uuid6.empty() ? ip : uuid6);
  const std::string datePart = status_date_token(timeText);
  return idPart + "_" + datePart;
}

std::string strip_utf8_bom(std::string text){
  if (text.size() >= 3 &&
      static_cast<unsigned char>(text[0]) == 0xEF &&
      static_cast<unsigned char>(text[1]) == 0xBB &&
      static_cast<unsigned char>(text[2]) == 0xBF) {
    return text.substr(3);
  }
  return text;
}

std::string csv_escape_cell(std::string value){
  size_t pos = 0;
  while ((pos = value.find('"', pos)) != std::string::npos) {
    value.insert(pos, 1, '"');
    pos += 2;
  }
  if (value.find(',') != std::string::npos || value.find('"') != std::string::npos || value.find('\n') != std::string::npos || value.find('\r') != std::string::npos) {
    return std::string("\"") + value + std::string("\"");
  }
  return value;
}

bool parse_uuid_suffix24(std::string uuid6, uint32_t* addrOut){
  uuid6.erase(std::remove_if(uuid6.begin(), uuid6.end(), [](unsigned char ch){ return !std::isxdigit(ch); }), uuid6.end());
  std::transform(uuid6.begin(), uuid6.end(), uuid6.begin(), [](unsigned char ch){ return static_cast<char>(std::toupper(ch)); });
  if (uuid6.size() != 6) return false;
  char* end = nullptr;
  const unsigned long value = std::strtoul(uuid6.c_str(), &end, 16);
  if (end != uuid6.c_str() + uuid6.size() || value > 0xFFFFFFul) return false;
  if (addrOut) *addrOut = static_cast<uint32_t>(value);
  return true;
}

std::string build_status_csv_row(const std::vector<std::string>& cells){
  std::ostringstream oss;
  for (size_t index = 0; index < cells.size(); ++index) {
    if (index > 0) oss << ',';
    oss << csv_escape_cell(cells[index]);
  }
  oss << "\n";
  return oss.str();
}

bool append_status_csv_text(const std::filesystem::path& path,
                            const std::string& header,
                            const std::string& text){
  std::error_code ec;
  const bool needHeader = !std::filesystem::exists(path) || std::filesystem::file_size(path, ec) == 0;
  std::ofstream out(path, std::ios::binary | std::ios::app);
  if (!out.is_open()) return false;
  if (needHeader) {
    out.write("\xEF\xBB\xBF", 3);
    out << header << "\n";
  }
  out << text;
  out.close();
  return out.good();
}

void append_pending_status_rows(std::ofstream& out,
                                const std::filesystem::path& pendingPath,
                                const std::string& header){
  std::ifstream pending(pendingPath, std::ios::binary);
  if (!pending.is_open()) return;

  std::string line;
  bool firstLine = true;
  while (std::getline(pending, line)) {
    if (firstLine) {
      firstLine = false;
      if (strip_utf8_bom(line) == header) continue;
    }
    if (!line.empty() && line.back() == '\r') line.pop_back();
    out << line << "\n";
  }
  pending.close();
  out.flush();
  std::error_code ec;
  std::filesystem::remove(pendingPath, ec);
}

std::string format_battery_voltage_from_status_raw(uint32_t rawBatteryValue){
  std::ostringstream oss;
  // STA_STATE_WORD_V1 already reports battery voltage in millivolts.  The
  // older BAT response uses a raw value and is converted separately above;
  // applying the x6 factor here makes the status export six times too high.
  oss << std::fixed << std::setprecision(3) << (static_cast<double>(rawBatteryValue) / 1000.0) << 'V';
  return oss.str();
}

std::string format_sdcard_free_kb(uint64_t bytesValue){
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(1) << (static_cast<double>(bytesValue) / 1024.0) << "KB";
  return oss.str();
}

std::string format_startup_beijing_time(int64_t startupTimeUs){
  if (startupTimeUs <= 0) return std::string();
  const auto now = std::chrono::system_clock::now();
  const auto bootTp = now - std::chrono::microseconds(startupTimeUs) + std::chrono::hours(8);
  std::time_t t = std::chrono::system_clock::to_time_t(bootTp);
  std::tm tm_buf{};
#ifdef _WIN32
  gmtime_s(&tm_buf, &t);
#else
  gmtime_r(&t, &tm_buf);
#endif
  char buf[32]{};
  std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_buf);
  return std::string(buf);
}

void persist_sensor_status_record(const std::string& uuid6,
                                  const std::string& timeText,
                                  const std::string& ip,
                                  uint8_t isSampling,
                                  uint8_t isNtp,
                                  uint8_t isPps,
                                  uint8_t isUploading,
                                  uint8_t isWritingSdcard,
                                  uint32_t batteryMv,
                                  uint64_t sdcardFreeBytes,
                                  uint8_t gain,
                                  int64_t startupTimeUs,
                                  int64_t lastPpsTimeUs,
                                  const std::vector<std::string>& extraCells = {}){
  static std::mutex fileMtx;
  std::lock_guard<std::mutex> lk(fileMtx);

  const std::string desiredHeader = "UUID,记录时间,IP,是否在采样,是否NTP,是否PPS,是否正在上传,是否正在写SD卡,电池电压,SD卡剩余容量(KB),增益,开机时间(北京时间),上次授时时间,协议,帧长度,电池原始值,电池百分比,预计剩余运行时间,ADS1220 PGA,TPL0401增益,TPL1401增益,TPL0401偏置,TPL1401偏置,状态字,生命周期,采集状态,网络状态,时间同步,存储状态,OTA状态,电源状态,UWB状态,SD输出,TCP输出,ADC故障,SD故障,UWB故障,OTA故障";
  const std::filesystem::path baseDir = status_log_base_dir();
  const std::filesystem::path csvDir = baseDir / "CSV";
  std::error_code ec;
  std::filesystem::create_directories(csvDir, ec);
  const std::string stem = status_file_stem(uuid6, ip, timeText);
  const std::filesystem::path csvPath = csvDir / (stem + ".csv");
  const std::filesystem::path pendingPath = csvDir / (stem + ".pending.csv");

  if (std::filesystem::exists(csvPath)) {
    std::ifstream in(csvPath, std::ios::binary);
    std::string firstLine;
    std::getline(in, firstLine);
    in.close();
    if (!firstLine.empty() && strip_utf8_bom(firstLine) != desiredHeader) {
      const auto now = std::chrono::system_clock::now();
      std::time_t t = std::chrono::system_clock::to_time_t(now);
      std::tm tm_buf{};
#ifdef _WIN32
      localtime_s(&tm_buf, &t);
#else
      localtime_r(&t, &tm_buf);
#endif
      char ts[32]{};
      std::strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tm_buf);
  std::filesystem::rename(csvPath, csvDir / (stem + std::string("_legacy_") + ts + ".csv"), ec);
    }
  }

  std::vector<std::string> cells = {
    uuid6,
    timeText,
    ip,
    std::to_string(static_cast<int>(isSampling)),
    std::to_string(static_cast<int>(isNtp)),
    std::to_string(static_cast<int>(isPps)),
    std::to_string(static_cast<int>(isUploading)),
    std::to_string(static_cast<int>(isWritingSdcard)),
    format_battery_voltage_from_status_raw(batteryMv),
    format_sdcard_free_kb(sdcardFreeBytes),
    std::to_string(static_cast<int>(gain)),
    format_startup_beijing_time(startupTimeUs),
    std::to_string(lastPpsTimeUs)
  };
  if (extraCells.empty()) {
    cells.insert(cells.end(), 25, std::string());
  } else {
    cells.insert(cells.end(), extraCells.begin(), extraCells.end());
  }
  const std::string rowText = build_status_csv_row(cells);

  const bool needHeader = !std::filesystem::exists(csvPath) || std::filesystem::file_size(csvPath, ec) == 0;
  std::ofstream out(csvPath, std::ios::binary | std::ios::app);
  if (!out.is_open()) {
    (void)append_status_csv_text(pendingPath, desiredHeader, rowText);
    return;
  }

  if (needHeader) {
    out.write("\xEF\xBB\xBF", 3);
    out << desiredHeader << "\n";
  }
  append_pending_status_rows(out, pendingPath, desiredHeader);
  out << rowText;
  out.close();
}

uint16_t read_be16(const std::vector<uint8_t>& frame, size_t offset) {
  return static_cast<uint16_t>((static_cast<uint16_t>(frame[offset]) << 8)
      | static_cast<uint16_t>(frame[offset + 1]));
}

}

void SplitBackendServer::maybe_notify_first_dat_format(const std::string& ip, bool is_flag2){
  std::string format = is_flag2 ? "flag2" : "flag1";
  std::string label;
  bool should_notify = false;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto &meta = sensors_meta_[ip];
    if (!meta.datFormatNotified()){
      meta.setDatFormatName(format);
      label = meta.label();
      should_notify = true;
    }
  }
  if (!should_notify) return;

  if (label.empty()) label = ip;
  std::ostringstream oss;
  oss << "[DATFMT] " << label << " 首次收到数据包格式: " << format;
  sb::Logger::info(oss.str());

  simple_json::Value ev = simple_json::object();
  ev["kind"] = "event";
  ev["event"] = "status_line";
  ev["data"] = simple_json::object();
  ev["data"]["text"] = oss.str();
  push_event(ev);
}

bool SplitBackendServer::try_handle_ntp(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 10) return false;
  if (data[0]!=0xAA || data[1]!=0x55) return false;
  // feedback received -> stop auto-retry for NTP
  clear_ntp_task(ip);
  uint64_t t1=0; for (int i=0;i<8;++i) t1=(t1<<8)|data[2+i];
  uint64_t t2 = (uint64_t)duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
  uint64_t t3 = (uint64_t)duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
  uint8_t resp[31]; resp[0]='T'; resp[1]='I'; resp[2]='M'; resp[3]='E';
  for (int i=0;i<8;++i) resp[4+i]  = (uint8_t)((t1>>(56-i*8))&0xFF);
  for (int i=0;i<8;++i) resp[12+i] = (uint8_t)((t2>>(56-i*8))&0xFF);
  for (int i=0;i<8;++i) resp[20+i] = (uint8_t)((t3>>(56-i*8))&0xFF);
  resp[28]='E'; resp[29]='O'; resp[30]='F';
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto it = sensors_conns_.find(ip); if (it!=sensors_conns_.end()) send_all(it->second, resp, sizeof(resp));
  }
    // 记录 NTP 成功（当前会话）
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      sensors_meta_[ip].setNtpOk(true);
    }
  std::ostringstream oss; oss<<"[NTP] "<<device_label(ip)<<" T1="<<t1<<" T2="<<t2<<" T3="<<t3;
  sb::Logger::info(oss.str());
  simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object(); ev["data"]["text"]=oss.str(); push_event(ev);
  return true;
}

bool SplitBackendServer::try_handle_sync_result(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 19) return false;
  if (data[0]!=0xDD || data[1]!=0x44) return false;
  uint64_t t4 = 0; for (int i=0;i<8;++i) t4=(t4<<8)|data[2+i];
  int32_t delay = (int32_t)((data[10]<<24)|(data[11]<<16)|(data[12]<<8)|data[13]);
  int32_t offset= (int32_t)((data[14]<<24)|(data[15]<<16)|(data[16]<<8)|data[17]);
  uint8_t status = data[18];
  std::ostringstream oss; oss<<"[SYNC_RESULT] "<<device_label(ip)
                             <<" T4="<<t4<<" delay="<<delay<<"ms offset="<<offset<<"ms status="<<(int)status;
  sb::Logger::info(oss.str());
  simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object(); ev["data"]["text"]=oss.str(); push_event(ev);
  return true;
}

bool SplitBackendServer::try_handle_bat(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 12) return false;
  if (len > static_cast<size_t>(std::numeric_limits<int>::max())) return false;
  const char* b = (const char*)data; int n=(int)len;
  auto publishBatteryStatus = [&](uint64_t mv, int batteryPercent) {
    std::string uuidFull;
    std::string uuidSuffix;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      auto it = sensors_meta_.find(ip);
      if (it != sensors_meta_.end()) {
        uuidFull = it->second.uuidFull();
        uuidSuffix = it->second.uuidSuffix(6);
      }
    }
    const double volts = static_cast<double>(mv) / 1000.0;
    const double remainingHours = battery_runtime::estimate_remaining_hours(volts);
    char timeBuf[32]{};
    const std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
#ifdef _WIN32
    localtime_s(&tmBuf, &now);
#else
    localtime_r(&now, &tmBuf);
#endif
    std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", &tmBuf);
    simple_json::Value ev = simple_json::object();
    ev["kind"] = "event";
    ev["event"] = "sensor_battery";
    ev["data"] = simple_json::object();
    ev["data"]["ip"] = ip;
    ev["data"]["uuid_full"] = uuidFull;
    ev["data"]["uuid_suffix"] = uuidSuffix;
    const std::string uuidDisplay = uuidproto::decode_display_text(uuidFull);
    if (!uuidDisplay.empty()) ev["data"]["uuid_display"] = uuidDisplay;
    ev["data"]["time"] = std::string(timeBuf);
    ev["data"]["battery_mv"] = static_cast<double>(mv);
    ev["data"]["battery_voltage"] = volts;
    ev["data"]["battery_percent"] = batteryPercent;
    ev["data"]["estimated_runtime_hours"] = remainingHours;
    ev["data"]["estimated_runtime_text"] = battery_runtime::format_remaining_hours(remainingHours);
    push_event(ev);
  };
  // ASCII pattern
  std::string s(b, b+n);
  auto posSTA=s.find("STA0"); auto posBAT=s.find("BAT0", posSTA==std::string::npos?0:posSTA); auto posEST=s.find("EST", posBAT==std::string::npos?0:posBAT);
  if (posSTA!=std::string::npos && posBAT!=std::string::npos && posEST!=std::string::npos && posEST>posBAT){
    std::string between = s.substr(posBAT+4, posEST-(posBAT+4));
    between.erase(std::remove_if(between.begin(), between.end(), [](unsigned char c){ return c==' '||c=='\t'||c=='\r'||c=='\n'; }), between.end());
    if (!between.empty()){
      try{
        size_t consumed = 0;
        const uint64_t raw = std::stoull(between, &consumed, 10);
        if (consumed != between.size()) throw std::invalid_argument("invalid BAT raw value");
        uint32_t mv32 = 0;
        if (!convert_battery_raw_to_mv(raw, &mv32)) throw std::out_of_range("BAT raw value overflow");
        const uint64_t mv = mv32;
        const int batteryPercent = std::max(0, std::min(100,
            static_cast<int>(std::lround((static_cast<double>(mv) / 1000.0 - 7.0) * 100.0 / 1.4))));
        {
          std::lock_guard<std::mutex> lk(map_mtx_);
          sensors_meta_[ip].setBatteryMv(static_cast<int64_t>(mv));
        }
        publish_battery_alarm_if_needed(ip, static_cast<uint32_t>(mv), batteryPercent);
        publishBatteryStatus(mv, batteryPercent);
        std::ostringstream oss; oss<<"[BAT] 电压: "<<mv<<" mV (raw="<<raw<<") "<<device_label(ip);
        sb::Logger::info(oss.str());
        simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object(); ev["data"]["text"]=oss.str(); push_event(ev);
        return true;
      }catch(...){ }
    }
  }
  // Binary tolerant
  for (int i=0;i+4+4+8+3<=n;++i){
    if (b[i]=='S'&&b[i+1]=='T'&&b[i+2]=='A'&&(b[i+3]=='0'||b[i+3]=='\0')){
      int j=i+4; if (j<n && b[j]==' ') ++j; if (j+4<=n && b[j]=='B'&&b[j+1]=='A'&&b[j+2]=='T'&&(b[j+3]=='0'||b[j+3]=='\0')){
        int base=j+4; if (base+8<=n){ int k=base+8; if (k<n && b[k]==' ') ++k; if (k+3<=n && b[k]=='E'&&b[k+1]=='S'&&b[k+2]=='T'){
          uint64_t raw=0; for (int t=0;t<8;++t) raw |= (uint64_t)(unsigned char)b[base+t] << (8*t);
          uint32_t mv32 = 0;
          if (!convert_battery_raw_to_mv(raw, &mv32)) continue;
          uint64_t mv = mv32;
          {
            std::lock_guard<std::mutex> lk(map_mtx_);
          sensors_meta_[ip].setBatteryMv(static_cast<int64_t>(mv));
        }
          const int batteryPercent = std::max(0, std::min(100,
              static_cast<int>(std::lround((static_cast<double>(mv) / 1000.0 - 7.0) * 100.0 / 1.4))));
          publish_battery_alarm_if_needed(ip, static_cast<uint32_t>(mv), batteryPercent);
          publishBatteryStatus(mv, batteryPercent);
          std::ostringstream oss; oss<<"[BAT] 电压: "<<mv<<" mV (raw="<<raw<<") "<<device_label(ip);
          sb::Logger::info(oss.str());
          simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object(); ev["data"]["text"]=oss.str(); push_event(ev);
          return true; }
        }
      }
    }
  }
  return false;
}

bool SplitBackendServer::try_handle_sts3_status_frame(const std::string& ip, uint64_t session_id,
                                                      const std::vector<uint8_t>& frame) {
  if ((frame.size() != 168u && frame.size() != 172u && frame.size() != 176u && frame.size() != 180u && frame.size() != 184u && frame.size() != 188u)
      || frame[0] != 'S' || frame[1] != 'T' || frame[2] != 'S' || frame[3] != '3'
      || frame[4] != 3u || read_be16(frame, 6) != frame.size()) {
    return false;
  }

  const uint32_t requestId = read_be32(frame, 8);
  const uint32_t rawValidMask = read_be32(frame, 12);
  const size_t crcOffset = frame.size() - 4u;
  const uint32_t declaredCrc = read_be32(frame, crcOffset);
  const uint32_t calculatedCrc = sdproto::crc32(frame.data(), crcOffset);
  if (declaredCrc != calculatedCrc) {
    std::ostringstream oss;
    oss << "[STS3] CRC校验失败 ip=" << ip
        << " request_id=" << requestId
        << " declared=0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << declaredCrc
        << " calculated=0x" << std::setw(8) << calculatedCrc;
    sb::Logger::error(oss.str());
    simple_json::Value ev = simple_json::object();
    ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
    ev["data"]["text"] = oss.str();
    push_event(ev);
    return false;
  }

  uint32_t validMask = rawValidMask & (frame.size() == 188u ? 0x3FFFu : frame.size() == 184u ? 0x1FFFu : frame.size() == 180u ? 0xFFFu : frame.size() == 176u ? 0x3FFu :
      frame.size() == 172u ? 0x1FFu : 0xFFu);
  const auto clear_group_if = [&validMask](uint32_t bit, bool ok) {
    if ((validMask & (1u << bit)) != 0u && !ok) validMask &= ~(1u << bit);
  };
  const auto has_group = [&validMask](uint32_t bit) { return (validMask & (1u << bit)) != 0u; };

  const std::string uuidHex = sts3_bytes_to_hex(frame.data() + 16, 32u);
  std::string uuidDisplay;
  const bool uuidAsciiValid = sts3_decode_padded_ascii(frame.data() + 16, 32u, &uuidDisplay);
  if (!uuidAsciiValid) uuidDisplay = uuidproto::decode_display_text(uuidHex);
  const bool uuidTextValid = !uuidDisplay.empty();
  // UUID bytes are an identity field even when they are not printable text.
  clear_group_if(0u, !uuidHex.empty());

  std::string firmwareVersion;
  const bool firmwareValid = sts3_decode_padded_ascii(frame.data() + 48, 32u, &firmwareVersion);
  clear_group_if(1u, firmwareValid);

  const uint32_t stateWord = read_be32(frame, 80);
  const uint8_t adsGain = frame[84];
  const uint8_t tpl0401Gain = frame[85];
  const uint8_t tpl1401Gain = frame[86];
  const uint8_t tpl0401Offset = frame[87];
  const uint8_t tpl1401Offset = frame[88];
  const bool gainsValid = adsGain <= 7u && tpl0401Gain >= 16u && tpl0401Gain <= 127u
      && tpl1401Gain <= 255u && tpl0401Offset <= 127u && tpl1401Offset <= 255u;
  clear_group_if(7u, gainsValid);

  const uint8_t syncSource = frame[89];
  const uint8_t sleepPhase = frame[90];
  const uint8_t timerActive = frame[91];
  // STS3 reports the ADC input before the 6:1 battery divider correction.
  const uint32_t batteryInputMv = read_be32(frame, 92);
  const uint64_t batteryMv = static_cast<uint64_t>(batteryInputMv) * 6u;
  const int64_t lastSyncTimeUs = static_cast<int64_t>(read_be64(frame, 96));
  const int64_t snapshotMonoUs = static_cast<int64_t>(read_be64(frame, 104));
  const uint32_t sleepAfterS = read_be32(frame, 112);
  const uint32_t wakeupAfterS = read_be32(frame, 116);
  const uint32_t sleepRemainingS = read_be32(frame, 120);
  const int64_t timerTriggerAtUs = static_cast<int64_t>(read_be64(frame, 124));
  const int64_t timerCreatedAtUs = static_cast<int64_t>(read_be64(frame, 132));
  const uint32_t nvsSleepAfterS = read_be32(frame, 140);
  const uint32_t nvsWakeupAfterS = read_be32(frame, 144);
  const uint64_t sdTotalBytes = read_be64(frame, 148);
  const uint64_t sdUsedBytes = read_be64(frame, 156);
  const uint32_t sampleRateHz = frame.size() >= 172u ? read_be32(frame, 164) : 0u;
  const bool sampleRateValid = sampleRateHz == 40u || sampleRateHz == 90u
      || sampleRateHz == 180u || sampleRateHz == 350u || sampleRateHz == 660u
      || sampleRateHz == 1200u || sampleRateHz == 2000u;
  clear_group_if(8u, sampleRateValid);
  const uint8_t gpsState = frame.size() >= 176u ? frame[168] : 0u;
  const uint8_t gpsReason = frame.size() >= 176u ? frame[169] : 0u;
  const uint8_t gpsFlags = frame.size() >= 176u ? frame[170] : 0u;
  clear_group_if(9u, frame.size() >= 176u && gpsState <= 4u && gpsReason <= 7u &&
      (gpsFlags & 0xF0u) == 0u && frame[171] == 0u &&
      ((gpsState == 0u && gpsFlags == 0u && gpsReason == 0u) ||
       (gpsState != 0u && (gpsFlags & 1u) != 0u)) &&
      (gpsState != 3u || (gpsFlags == 0x0Fu && gpsReason == 0u)));
  const uint8_t timeSourceMask = frame.size() >= 180u ? frame[172] : 0u;
  const uint8_t rmtState = frame.size() >= 180u ? frame[173] : 0u;
  const bool timeExtensionValid = frame.size() >= 180u && frame[174] == 0u && frame[175] == 0u;
  clear_group_if(10u, timeExtensionValid && timeSourceMask <= 0x0Fu);
  clear_group_if(11u, timeExtensionValid && rmtState <= 3u);
  const uint8_t broadcastEnabled = frame.size() >= 184u ? frame[176] : 0u;
  const uint8_t broadcastActive = frame.size() >= 184u ? frame[177] : 0u;
  clear_group_if(12u, frame.size() >= 184u && broadcastEnabled <= 1u &&
      broadcastActive <= broadcastEnabled && frame[178] == 0u && frame[179] == 0u);
  const uint8_t irWakeupEnabled = frame.size() >= 188u ? frame[180] : 0u;
  clear_group_if(13u, frame.size() >= 188u && irWakeupEnabled <= 1u &&
      frame[181] == 0u && frame[182] == 0u && frame[183] == 0u);
  const std::string rmtStateName = enum_name(rmtState,
      {"DISABLED", "CMD_ONLY", "CMD_AND_TIME_RX", "CMD_AND_TIME_TX"});

  const bool batteryValid = batteryMv > 0u;
  clear_group_if(2u, batteryValid);
  const bool syncValid = (syncSource == 0u && lastSyncTimeUs == 0)
      || (syncSource >= 1u && syncSource <= 4u && lastSyncTimeUs > 0);
  clear_group_if(3u, syncValid);

  bool timerValid = sleepPhase <= 4u && timerActive <= 1u
      && snapshotMonoUs >= 0 && timerTriggerAtUs >= 0 && timerCreatedAtUs >= 0;
  if (timerValid && timerActive == 1u) {
    timerValid = sleepPhase == 1u && timerTriggerAtUs >= timerCreatedAtUs
      && sleepAfterS <= static_cast<uint32_t>(INT64_MAX / 1000000LL)
      && timerTriggerAtUs - timerCreatedAtUs == static_cast<int64_t>(sleepAfterS) * 1000000LL;
    const uint64_t expectedRemaining = timerTriggerAtUs <= snapshotMonoUs
      ? 0u
      : static_cast<uint64_t>((timerTriggerAtUs - snapshotMonoUs + 999999LL) / 1000000LL);
    timerValid = timerValid && expectedRemaining == sleepRemainingS;
  } else if (timerValid) {
    timerValid = sleepRemainingS == 0u;
  }
  clear_group_if(4u, timerValid);

  const bool nvsValid = nvsSleepAfterS == 0u || nvsSleepAfterS >= 60u;
  clear_group_if(5u, nvsValid);
  const bool sdValid = sdTotalBytes > 0u && sdUsedBytes <= sdTotalBytes;
  clear_group_if(6u, sdValid);

  std::string uuid6;
  std::string previousUuidFull;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    if (current_sensor_session(ip) != session_id) return true;
    const auto it = sensors_meta_.find(ip);
    if (it != sensors_meta_.end()) {
      uuid6 = it->second.uuidSuffix(6);
      previousUuidFull = it->second.uuidFull();
    }
  }
  if (has_group(0u)) {
    uuid6 = sensor_info_detail::extract_uuid_suffix6_from_full_hex(uuidHex);
    try { if (!record_sensor_uuid(ip, uuidHex, session_id)) return true; } catch (...) { sb::Logger::error("[STS3] UUID记录失败"); }
  }
  const std::string effectiveUuidFull = has_group(0u) ? uuidHex : previousUuidFull;
  const uint32_t phaseValue = stateWord & 0x0Fu;
  const uint32_t acquisitionValue = (stateWord >> 4) & 0x07u;
  const uint32_t networkValue = (stateWord >> 7) & 0x07u;
  const uint32_t timeValue = (stateWord >> 10) & 0x07u;
  const uint32_t storageValue = (stateWord >> 13) & 0x07u;
  const uint32_t otaValue = (stateWord >> 16) & 0x07u;
  const uint32_t powerValue = (stateWord >> 19) & 0x07u;
  const uint32_t uwbValue = (stateWord >> 22) & 0x0Fu;
  const bool outputSd = (stateWord & (1u << 26)) != 0;
  const bool outputTcp = (stateWord & (1u << 27)) != 0;
  const bool faultAdc = (stateWord & (1u << 28)) != 0;
  const bool faultSd = (stateWord & (1u << 29)) != 0;
  const bool faultUwb = (stateWord & (1u << 30)) != 0;
  const bool faultOta = (stateWord & (1u << 31)) != 0;
  const std::string nowText = status_time_now();
  const uint64_t sdFreeBytes = sdValid ? (sdTotalBytes - sdUsedBytes) : 0u;

  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    if (current_sensor_session(ip) != session_id) return true;
    SensorInfo::RuntimeStatus status;
    status.hasStatus = true;
    status.timeText = nowText;
    status.protocol = "STS3";
    status.requestId = requestId;
    status.validMask = validMask;
    status.isSampling = acquisitionValue == 2u || acquisitionValue == 5u ? 1 : 0;
    status.isNtp = timeValue == 2u || timeValue == 4u || timeValue == 5u ? 1 : 0;
    status.isPps = timeValue == 4u || timeValue == 5u ? 1 : 0;
    status.isUploading = outputTcp ? 1 : 0;
    status.isWritingSdcard = outputSd ? 1 : 0;
    status.hasStateWord = true;
    status.stateWord = stateWord;
    status.phase = phase_name(phaseValue);
    status.acquisition = acquisition_name(acquisitionValue);
    status.network = network_name(networkValue);
    status.timeSync = time_name(timeValue);
    status.storage = storage_name(storageValue);
    status.ota = ota_name(otaValue);
    status.power = power_name(powerValue);
    status.uwb = uwb_name(uwbValue);
    status.outputSd = outputSd; status.outputTcp = outputTcp;
    status.faultAdc = faultAdc; status.faultSd = faultSd; status.faultUwb = faultUwb; status.faultOta = faultOta;
    if (has_group(1u)) status.firmwareVersion = firmwareVersion;
    if (has_group(2u)) status.batteryMv = static_cast<int64_t>(batteryMv);
    if (has_group(3u)) { status.lastSyncSource = syncSource; status.lastSyncTimeUs = lastSyncTimeUs; }
    if (has_group(4u)) {
      status.sleepPhase = sleepPhase; status.sleepTimerActive = timerActive;
      status.snapshotMonoUs = snapshotMonoUs; status.sleepAfterS = sleepAfterS;
      status.wakeupAfterS = wakeupAfterS; status.sleepRemainingS = sleepRemainingS;
      status.timerTriggerAtUs = timerTriggerAtUs; status.timerCreatedAtUs = timerCreatedAtUs;
    }
    if (has_group(5u)) { status.nvsSleepAfterS = nvsSleepAfterS; status.nvsWakeupAfterS = nvsWakeupAfterS; }
    if (has_group(6u)) { status.sdTotalBytes = sdTotalBytes; status.sdUsedBytes = sdUsedBytes; status.sdcardFreeBytes = sdFreeBytes; }
    if (has_group(8u)) status.sampleRateHz = sampleRateHz;
    if (has_group(9u)) {
      status.gpsState = gpsState; status.gpsReason = gpsReason; status.gpsFlags = gpsFlags;
      status.gpsStateName = gps_state_name(gpsState); status.gpsReasonName = gps_reason_name(gpsReason);
    }
    if (has_group(10u)) status.timeSourceMask = timeSourceMask;
    if (has_group(11u)) { status.rmtState = rmtState; status.rmtStateName = rmtStateName; }
    if (has_group(12u)) {
      status.uwbTimeBroadcastEnabled = broadcastEnabled;
      status.uwbTimeBroadcastActive = broadcastActive;
    }
    if (has_group(13u)) status.irWakeupEnabled = irWakeupEnabled;
    if (has_group(7u)) {
      status.gain = adsGain; status.ads1220PgaGain = adsGain;
      status.tpl0401GainWiper = tpl0401Gain; status.tpl1401GainPosition = tpl1401Gain;
      status.tpl0401OffsetWiper = tpl0401Offset; status.tpl1401OffsetPosition = tpl1401Offset;
    }
    status.updatedAt = std::chrono::system_clock::now();
    sensors_meta_[ip].updateRuntimeStatus(status);
  }

  simple_json::Value data = simple_json::object();
  tag_sensor_session(data, session_id);
  data["ip"] = ip; data["time"] = nowText; data["protocol"] = "STS3"; data["frame_bytes"] = static_cast<double>(frame.size());
  data["request_id"] = static_cast<double>(requestId);
  data["valid_mask"] = static_cast<double>(validMask);
  data["valid_mask_raw"] = static_cast<double>(rawValidMask);
  data["crc32"] = sts3_bytes_to_hex(frame.data() + crcOffset, 4u);
  data["state_word"] = static_cast<double>(stateWord);
  std::ostringstream stateHex; stateHex << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << stateWord;
  data["state_word_hex"] = stateHex.str();
  data["phase"] = phase_name(phaseValue); data["acquisition"] = acquisition_name(acquisitionValue);
  data["network"] = network_name(networkValue); data["time_sync"] = time_name(timeValue);
  data["storage"] = storage_name(storageValue); data["ota"] = ota_name(otaValue);
  data["power"] = power_name(powerValue); data["uwb"] = uwb_name(uwbValue);
  data["output_sd"] = outputSd; data["output_tcp"] = outputTcp;
  data["fault_adc"] = faultAdc; data["fault_sd"] = faultSd; data["fault_uwb"] = faultUwb; data["fault_ota"] = faultOta;
  const int isSampling = acquisitionValue == 2u || acquisitionValue == 5u ? 1 : 0;
  const int isNtp = timeValue == 2u || timeValue == 4u || timeValue == 5u ? 1 : 0;
  const int isPps = timeValue == 4u || timeValue == 5u ? 1 : 0;
  data["is_sampling"] = isSampling; data["is_ntp"] = isNtp; data["is_pps"] = isPps;
  data["is_uploading"] = outputTcp ? 1 : 0; data["is_writing_sdcard"] = outputSd ? 1 : 0;
  data["uuid_valid"] = has_group(0u); data["firmware_valid"] = has_group(1u);
  data["battery_valid"] = has_group(2u); data["sync_valid"] = has_group(3u);
  data["sleep_timer_valid"] = has_group(4u); data["nvs_sleep_valid"] = has_group(5u);
  data["sd_capacity_valid"] = has_group(6u); data["gains_valid"] = has_group(7u);
  data["sample_rate_valid"] = has_group(8u);
  data["gps_status_valid"] = has_group(9u);
  data["time_source_filter_valid"] = has_group(10u);
  if (has_group(10u)) {
    data["time_source_mask"] = static_cast<int>(timeSourceMask);
    data["time_accept_ntp"] = (timeSourceMask & 1u) != 0u;
    data["time_accept_rmt"] = (timeSourceMask & 2u) != 0u;
    data["time_accept_uwb"] = (timeSourceMask & 4u) != 0u;
    data["time_accept_gps"] = (timeSourceMask & 8u) != 0u;
  }
  data["rmt_status_valid"] = has_group(11u);
  data["uwb_time_broadcast_valid"] = has_group(12u);
  data["ir_wakeup_valid"] = has_group(13u);
  if (has_group(13u)) data["ir_wakeup_enabled"] = irWakeupEnabled != 0u;
  if (has_group(12u)) {
    data["uwb_time_broadcast_enabled"] = broadcastEnabled != 0u;
    data["uwb_time_broadcast_active"] = broadcastActive != 0u;
  }
  if (has_group(11u)) {
    data["rmt_state"] = static_cast<int>(rmtState);
    data["rmt_state_name"] = rmtStateName;
  }
  if (has_group(9u)) {
    data["gps_state"] = static_cast<int>(gpsState);
    data["gps_state_name"] = gps_state_name(gpsState);
    data["gps_reason"] = static_cast<int>(gpsReason);
    data["gps_reason_name"] = gps_reason_name(gpsReason);
    data["gps_flags"] = static_cast<int>(gpsFlags);
    data["gps_enabled"] = (gpsFlags & 1u) != 0u;
    data["gps_nmea_alive"] = (gpsFlags & 2u) != 0u;
    data["gps_fix_valid"] = (gpsFlags & 4u) != 0u;
    data["gps_pps_alive"] = (gpsFlags & 8u) != 0u;
  }
  if (has_group(8u)) data["sample_rate_hz"] = static_cast<double>(sampleRateHz);
  if (!effectiveUuidFull.empty()) data["uuid_full"] = effectiveUuidFull;
  if (has_group(0u)) {
    data["uuid_raw_hex"] = uuidHex;
    if (uuidTextValid) data["uuid_display"] = uuidDisplay;
    data["uuid_suffix"] = uuid6;
  }
  if (has_group(1u)) data["firmware_version"] = firmwareVersion;
  if (has_group(2u)) {
    data["battery_input_mv"] = static_cast<double>(batteryInputMv);
    data["battery_mv"] = static_cast<double>(batteryMv);
    data["battery_voltage"] = static_cast<double>(batteryMv) / 1000.0;
    const double volts = static_cast<double>(batteryMv) / 1000.0;
    data["battery_percent"] = std::max(0, std::min(100,
        static_cast<int>(std::lround((volts - 7.0) * 100.0 / 1.4))));
    const double remainingHours = battery_runtime::estimate_remaining_hours(volts);
    data["estimated_runtime_hours"] = remainingHours;
    data["estimated_runtime_text"] = battery_runtime::format_remaining_hours(remainingHours);
  }
  if (has_group(3u)) {
    data["last_sync_source"] = static_cast<int>(syncSource);
    data["last_sync_source_name"] = sts3_sync_source_name(syncSource);
    data["last_sync_time_us"] = std::to_string(lastSyncTimeUs);
  }
  if (has_group(4u)) {
    data["sleep_phase"] = static_cast<int>(sleepPhase); data["sleep_phase_name"] = sts3_sleep_phase_name(sleepPhase);
    data["sleep_timer_active"] = static_cast<int>(timerActive);
    data["snapshot_mono_us"] = std::to_string(snapshotMonoUs);
    data["sleep_after_s"] = static_cast<double>(sleepAfterS); data["wakeup_after_s"] = static_cast<double>(wakeupAfterS);
    data["sleep_remaining_s"] = static_cast<double>(sleepRemainingS);
    data["timer_trigger_at_us"] = std::to_string(timerTriggerAtUs); data["timer_created_at_us"] = std::to_string(timerCreatedAtUs);
  }
  if (has_group(5u)) { data["nvs_sleep_after_s"] = static_cast<double>(nvsSleepAfterS); data["nvs_wakeup_after_s"] = static_cast<double>(nvsWakeupAfterS); }
  if (has_group(6u)) {
    data["sd_total_bytes"] = std::to_string(sdTotalBytes); data["sd_used_bytes"] = std::to_string(sdUsedBytes);
    data["sdcard_free_bytes"] = std::to_string(sdFreeBytes);
  }
  if (has_group(7u)) {
    data["ads1220_pga_gain"] = static_cast<int>(adsGain); data["gain"] = static_cast<int>(adsGain);
    data["tpl0401_gain_wiper"] = static_cast<int>(tpl0401Gain); data["tpl1401_gain_position"] = static_cast<int>(tpl1401Gain);
    data["tpl0401_offset_wiper"] = static_cast<int>(tpl0401Offset); data["tpl1401_offset_position"] = static_cast<int>(tpl1401Offset);
  }
  simple_json::Value event = simple_json::object(); event["kind"] = "event"; event["event"] = "sensor_status"; event["data"] = data;
  push_event(event);

  std::ostringstream log;
  log << "[STS3] status ok ip=" << ip << " request_id=" << requestId
      << " valid_mask=0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << validMask
      << " state=" << stateHex.str();
  if (has_group(0u)) log << " uuid=" << (uuidTextValid ? uuidDisplay : uuidHex);
  if (has_group(1u)) log << " firmware=" << firmwareVersion;
  if (has_group(2u)) log << " battery_mv=" << std::dec << batteryMv;
  if (has_group(3u)) log << " sync=" << sts3_sync_source_name(syncSource) << ':' << lastSyncTimeUs;
  if (has_group(9u)) log << " gps=" << gps_state_name(gpsState) << '/' << gps_reason_name(gpsReason);
  if (has_group(10u)) log << " time_source_mask=" << static_cast<unsigned>(timeSourceMask);
  if (has_group(11u)) log << " rmt=" << rmtStateName;
  if (has_group(4u)) log << " sleep=" << sts3_sleep_phase_name(sleepPhase) << '/' << static_cast<int>(timerActive)
                         << " remaining_s=" << sleepRemainingS;
  if (has_group(5u)) log << " nvs=" << nvsSleepAfterS << '/' << nvsWakeupAfterS;
  if (has_group(6u)) log << " sd=" << sdUsedBytes << '/' << sdTotalBytes;
  sb::Logger::info(log.str());
  return true;
}

bool SplitBackendServer::try_handle_sta_status_frame(const std::string& ip, uint64_t session_id, const std::vector<uint8_t>& frame){
  // STATUS_PACKET v1: STA\0 + 42-byte body + EST = 49 bytes.
  if (frame.size() == 49 &&
      frame[0] == 'S' && frame[1] == 'T' && frame[2] == 'A' && frame[3] == 0x00 &&
      frame[46] == 'E' && frame[47] == 'S' && frame[48] == 'T') {
    const uint8_t isSampling = frame[4] != 0;
    const uint8_t isNtp = frame[5] != 0;
    const uint8_t isPps = frame[6] != 0;
    const uint8_t isUploading = frame[7] != 0;
    const uint8_t isWritingSdcard = frame[8] != 0;
    // The 49-byte packet carries the raw divider reading, matching the
    // legacy STA/BAT path.  Convert it to millivolts once in backend.
    const uint32_t batteryRaw = read_be32(frame, 9);
    const uint32_t batteryMv = batteryRaw > (UINT32_MAX / 6u)
      ? UINT32_MAX
      : batteryRaw * 6u;
    const uint64_t sdcardFreeBytes = read_be64(frame, 13);
    const uint8_t ads1220PgaGain = frame[21];
    const uint8_t tpl0401GainWiper = frame[22];
    const uint8_t tpl1401GainPosition = frame[23];
    const uint8_t tpl0401OffsetWiper = frame[24];
    const uint8_t tpl1401OffsetPosition = frame[25];
    const uint32_t stateWord = read_be32(frame, 26);
    const int64_t startupTimeUs = static_cast<int64_t>(read_be64(frame, 30));
    const int64_t lastPpsTimeUs = static_cast<int64_t>(read_be64(frame, 38));
    const uint32_t phaseValue = stateWord & 0x0Fu;
    const uint32_t acquisitionValue = (stateWord >> 4) & 0x07u;
    const uint32_t networkValue = (stateWord >> 7) & 0x07u;
    const uint32_t timeValue = (stateWord >> 10) & 0x07u;
    const uint32_t storageValue = (stateWord >> 13) & 0x07u;
    const uint32_t otaValue = (stateWord >> 16) & 0x07u;
    const uint32_t powerValue = (stateWord >> 19) & 0x07u;
    const uint32_t uwbValue = (stateWord >> 22) & 0x0Fu;
    const bool outputSd = (stateWord & (1u << 26)) != 0;
    const bool outputTcp = (stateWord & (1u << 27)) != 0;
    const bool faultAdc = (stateWord & (1u << 28)) != 0;
    const bool faultSd = (stateWord & (1u << 29)) != 0;
    const bool faultUwb = (stateWord & (1u << 30)) != 0;
    const bool faultOta = (stateWord & (1u << 31)) != 0;
    const std::string nowText = status_time_now();

    std::string uuid6;
    std::string uuidFull;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      if (current_sensor_session(ip) != session_id) return true;
      auto& meta = sensors_meta_[ip];
      uuid6 = meta.uuidSuffix(6);
      uuidFull = meta.uuidFull();
      SensorInfo::RuntimeStatus status;
      status.timeText = nowText;
      status.isSampling = isSampling;
      status.isNtp = isNtp;
      status.isPps = isPps;
      status.isUploading = isUploading;
      status.isWritingSdcard = isWritingSdcard;
      status.gain = ads1220PgaGain;
      status.ads1220PgaGain = ads1220PgaGain;
      status.tpl0401GainWiper = tpl0401GainWiper;
      status.tpl1401GainPosition = tpl1401GainPosition;
      status.tpl0401OffsetWiper = tpl0401OffsetWiper;
      status.tpl1401OffsetPosition = tpl1401OffsetPosition;
      status.batteryMv = static_cast<int64_t>(batteryMv);
      status.sdcardFreeBytes = sdcardFreeBytes;
      status.startupTimeUs = startupTimeUs;
      status.lastPpsTimeUs = lastPpsTimeUs;
      status.hasStateWord = true;
      status.stateWord = stateWord;
      status.phase = phase_name(phaseValue);
      status.acquisition = acquisition_name(acquisitionValue);
      status.network = network_name(networkValue);
      status.timeSync = time_name(timeValue);
      status.storage = storage_name(storageValue);
      status.ota = ota_name(otaValue);
      status.power = power_name(powerValue);
      status.uwb = uwb_name(uwbValue);
      status.outputSd = outputSd;
      status.outputTcp = outputTcp;
      status.faultAdc = faultAdc;
      status.faultSd = faultSd;
      status.faultUwb = faultUwb;
      status.faultOta = faultOta;
      status.updatedAt = std::chrono::system_clock::now();
      meta.updateRuntimeStatus(status);
    }

    const int batteryPercent = std::max(0, std::min(100,
        static_cast<int>(std::lround((static_cast<double>(batteryMv) / 1000.0 - 7.0) * 100.0 / 1.4))));
    const double remainingHours = battery_runtime::estimate_remaining_hours(static_cast<double>(batteryMv) / 1000.0);
    publish_battery_alarm_if_needed(ip, batteryMv, batteryPercent);
    simple_json::Value data = simple_json::object();
    tag_sensor_session(data, session_id);
    data["ip"] = ip; data["uuid_full"] = uuidFull; data["uuid_suffix"] = uuid6; data["time"] = nowText;
    data["protocol"] = "STATUS_PACKET_V1"; data["frame_bytes"] = 49;
    data["is_sampling"] = isSampling; data["is_ntp"] = isNtp; data["is_pps"] = isPps;
    data["is_uploading"] = isUploading; data["is_writing_sdcard"] = isWritingSdcard;
    data["battery_raw"] = static_cast<double>(batteryRaw);
    data["battery_mv"] = static_cast<double>(batteryMv); data["battery_percent"] = batteryPercent;
    data["battery_voltage"] = static_cast<double>(batteryMv) / 1000.0;
    data["estimated_runtime_hours"] = remainingHours;
    data["estimated_runtime_text"] = battery_runtime::format_remaining_hours(remainingHours);
    data["sdcard_free_bytes"] = std::to_string(sdcardFreeBytes);
    data["ads1220_pga_gain"] = ads1220PgaGain; data["gain"] = ads1220PgaGain;
    data["tpl0401_gain_wiper"] = tpl0401GainWiper; data["tpl1401_gain_position"] = tpl1401GainPosition;
    data["tpl0401_offset_wiper"] = tpl0401OffsetWiper; data["tpl1401_offset_position"] = tpl1401OffsetPosition;
    data["state_word"] = static_cast<double>(stateWord);
    std::ostringstream stateHex; stateHex << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << stateWord;
    data["state_word_hex"] = stateHex.str();
    data["phase"] = phase_name(phaseValue); data["acquisition"] = acquisition_name(acquisitionValue);
    data["network"] = network_name(networkValue); data["time_sync"] = time_name(timeValue);
    data["storage"] = storage_name(storageValue); data["ota"] = ota_name(otaValue);
    data["power"] = power_name(powerValue); data["uwb"] = uwb_name(uwbValue);
    data["output_sd"] = outputSd; data["output_tcp"] = outputTcp;
    data["fault_adc"] = faultAdc; data["fault_sd"] = faultSd; data["fault_uwb"] = faultUwb; data["fault_ota"] = faultOta;
    data["startup_us"] = std::to_string(startupTimeUs); data["last_pps_us"] = std::to_string(lastPpsTimeUs);
    data["startup_time_us"] = std::to_string(startupTimeUs); data["last_pps_time_us"] = std::to_string(lastPpsTimeUs);
    persist_sensor_status_record(uuid6, nowText, ip, isSampling, isNtp, isPps,
                                 isUploading, isWritingSdcard, batteryMv,
                                 sdcardFreeBytes, ads1220PgaGain,
                                 startupTimeUs, lastPpsTimeUs,
                                 {"STATUS_PACKET_V1", "49", std::to_string(batteryRaw),
                                  std::to_string(batteryPercent), battery_runtime::format_remaining_hours(remainingHours),
                                  std::to_string(ads1220PgaGain), std::to_string(tpl0401GainWiper),
                                  std::to_string(tpl1401GainPosition), std::to_string(tpl0401OffsetWiper),
                                  std::to_string(tpl1401OffsetPosition), stateHex.str(),
                                  phase_name(phaseValue), acquisition_name(acquisitionValue), network_name(networkValue),
                                  time_name(timeValue), storage_name(storageValue), ota_name(otaValue),
                                  power_name(powerValue), uwb_name(uwbValue), outputSd ? "1" : "0", outputTcp ? "1" : "0",
                                  faultAdc ? "1" : "0", faultSd ? "1" : "0", faultUwb ? "1" : "0", faultOta ? "1" : "0"});
    simple_json::Value event = simple_json::object(); event["kind"] = "event"; event["event"] = "sensor_status"; event["data"] = data;
    push_event(event);
    return true;
  }
  // 新协议：STA\0 + state_word(BE) + battery_mv(BE) + sd_free(BE) + EST，共23字节。
  if (frame.size() == 23 &&
      frame[0] == 'S' && frame[1] == 'T' && frame[2] == 'A' && frame[3] == 0x00 &&
      frame[20] == 'E' && frame[21] == 'S' && frame[22] == 'T') {
    const uint32_t stateWord = read_be32(frame, 4);
    // STA_STATE_WORD_V1 carries the raw battery code.  The device-side
    // battery divider uses the same x6 conversion as the BAT response.
    const uint32_t batteryRaw = read_be32(frame, 8);
    const uint32_t batteryMv = batteryRaw > (UINT32_MAX / 6u)
      ? UINT32_MAX
      : batteryRaw * 6u;
    const uint64_t sdcardFreeBytes = read_be64(frame, 12);
    const uint32_t phaseValue = stateWord & 0x0Fu;
    const uint32_t acquisitionValue = (stateWord >> 4) & 0x07u;
    const uint32_t networkValue = (stateWord >> 7) & 0x07u;
    const uint32_t timeValue = (stateWord >> 10) & 0x07u;
    const uint32_t storageValue = (stateWord >> 13) & 0x07u;
    const uint32_t otaValue = (stateWord >> 16) & 0x07u;
    const uint32_t powerValue = (stateWord >> 19) & 0x07u;
    const uint32_t uwbValue = (stateWord >> 22) & 0x0Fu;
    const bool outputSd = (stateWord & (1u << 26)) != 0;
    const bool outputTcp = (stateWord & (1u << 27)) != 0;
    const bool faultAdc = (stateWord & (1u << 28)) != 0;
    const bool faultSd = (stateWord & (1u << 29)) != 0;
    const bool faultUwb = (stateWord & (1u << 30)) != 0;
    const bool faultOta = (stateWord & (1u << 31)) != 0;
    const std::string phase = phase_name(phaseValue);
    const std::string acquisition = acquisition_name(acquisitionValue);
    const std::string network = network_name(networkValue);
    const std::string timeSync = time_name(timeValue);
    const std::string storage = storage_name(storageValue);
    const std::string ota = ota_name(otaValue);
    const std::string power = power_name(powerValue);
    const std::string uwb = uwb_name(uwbValue);
    char timeBuf[32]{};
    const std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
#ifdef _WIN32
    localtime_s(&tmBuf, &now);
#else
    localtime_r(&now, &tmBuf);
#endif
    std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", &tmBuf);

    std::string uuid6;
    std::string uuidFull;
    bool changed = false;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      if (current_sensor_session(ip) != session_id) return true;
      auto& meta = sensors_meta_[ip];
      uuid6 = meta.uuidSuffix(6);
      uuidFull = meta.uuidFull();
      const SensorInfo::RuntimeStatus& previous = meta.runtimeStatus();
      changed = previous.hasStateWord && previous.stateWord != stateWord;
      SensorInfo::RuntimeStatus status;
      status.timeText = timeBuf;
      status.isSampling = acquisitionValue == 2u || acquisitionValue == 5u ? 1 : 0;
      status.isNtp = (timeValue == 2u || timeValue == 4u || timeValue == 5u) ? 1 : 0;
      status.isPps = (timeValue == 4u || timeValue == 5u) ? 1 : 0;
      status.isUploading = outputTcp ? 1 : 0;
      status.isWritingSdcard = outputSd ? 1 : 0;
      status.batteryMv = static_cast<int64_t>(batteryMv);
      status.sdcardFreeBytes = sdcardFreeBytes;
      status.hasStateWord = true; status.stateWord = stateWord;
      status.phase = phase; status.acquisition = acquisition; status.network = network;
      status.timeSync = timeSync; status.storage = storage; status.ota = ota;
      status.power = power; status.uwb = uwb;
      status.outputSd = outputSd; status.outputTcp = outputTcp;
      status.faultAdc = faultAdc; status.faultSd = faultSd; status.faultUwb = faultUwb; status.faultOta = faultOta;
      status.updatedAt = std::chrono::system_clock::now();
      meta.updateRuntimeStatus(status);
    }
    const int batteryPercent = std::max(0, std::min(100,
        static_cast<int>(std::lround((static_cast<double>(batteryMv) / 1000.0 - 7.0) * 100.0 / 1.4))));
    const double remainingHours = battery_runtime::estimate_remaining_hours(
        static_cast<double>(batteryMv) / 1000.0);
    const std::string uuidDisplay = uuidproto::decode_display_text(uuidFull);
    publish_battery_alarm_if_needed(ip, batteryMv, batteryPercent);
    simple_json::Value data = simple_json::object();
    tag_sensor_session(data, session_id);
    data["ip"] = ip; data["uuid_full"] = uuidFull; data["uuid_suffix"] = uuid6; data["time"] = std::string(timeBuf);
    if (!uuidDisplay.empty()) data["uuid_display"] = uuidDisplay;
    // 让上位机能明确区分“新状态字帧已被解析”与旧版 STA 状态回包。
    data["protocol"] = "STA_STATE_WORD_V1";
    data["frame_bytes"] = static_cast<double>(frame.size());
    data["state_word"] = static_cast<double>(stateWord);
    std::ostringstream stateHex; stateHex << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << stateWord;
    data["state_word_hex"] = stateHex.str();
    data["phase"] = phase; data["acquisition"] = acquisition; data["network"] = network; data["time_sync"] = timeSync;
    data["storage"] = storage; data["ota"] = ota; data["power"] = power; data["uwb"] = uwb;
    data["output_sd"] = outputSd; data["output_tcp"] = outputTcp;
    data["fault_adc"] = faultAdc; data["fault_sd"] = faultSd; data["fault_uwb"] = faultUwb; data["fault_ota"] = faultOta;
    data["is_sampling"] = acquisitionValue == 2u || acquisitionValue == 5u;
    data["is_ntp"] = timeValue == 2u || timeValue == 4u || timeValue == 5u;
    data["is_pps"] = timeValue == 4u || timeValue == 5u;
    data["is_uploading"] = outputTcp; data["is_writing_sdcard"] = outputSd;
    data["battery_mv"] = static_cast<double>(batteryMv); data["battery_percent"] = batteryPercent;
    data["battery_voltage"] = static_cast<double>(batteryMv) / 1000.0; data["sdcard_free_bytes"] = std::to_string(sdcardFreeBytes);
    data["estimated_runtime_hours"] = remainingHours;
    data["estimated_runtime_text"] = battery_runtime::format_remaining_hours(remainingHours);
    simple_json::Value event = simple_json::object(); event["kind"] = "event"; event["event"] = "sensor_status"; event["data"] = data;
    persist_sensor_status_record(uuid6, std::string(timeBuf), ip,
                                 acquisitionValue == 2u || acquisitionValue == 5u,
                                 timeValue == 2u || timeValue == 4u || timeValue == 5u,
                                 timeValue == 4u || timeValue == 5u,
                                 outputTcp, outputSd, batteryMv, sdcardFreeBytes, 0, 0, 0,
                                 {"STA_STATE_WORD_V1", "23", std::to_string(batteryRaw),
                                  std::to_string(batteryPercent), battery_runtime::format_remaining_hours(remainingHours),
                                  "", "", "", "", "", stateHex.str(), phase, acquisition, network, timeSync,
                                  storage, ota, power, uwb, outputSd ? "1" : "0", outputTcp ? "1" : "0",
                                  faultAdc ? "1" : "0", faultSd ? "1" : "0", faultUwb ? "1" : "0", faultOta ? "1" : "0"});
    push_event(event);
    if (changed) {
      simple_json::Value changedEvent = simple_json::object(); changedEvent["kind"] = "event"; changedEvent["event"] = "sensor_state_changed"; changedEvent["data"] = data;
      push_event(changedEvent);
    }
    return true;
  }

  if (frame.size() != 41) return false;
  if (!(frame[0] == 'S' && frame[1] == 'T' && frame[2] == 'A' && frame[3] == 0x00)) return false;
  if (!(frame[38] == 'E' && frame[39] == 'S' && frame[40] == 'T')) return false;

  const auto be32 = [&](size_t off) -> uint32_t {
    return (static_cast<uint32_t>(frame[off]) << 24)
      | (static_cast<uint32_t>(frame[off + 1]) << 16)
      | (static_cast<uint32_t>(frame[off + 2]) << 8)
      | static_cast<uint32_t>(frame[off + 3]);
  };
  const auto be64 = [&](size_t off) -> uint64_t {
    uint64_t value = 0;
    for (size_t index = 0; index < 8; ++index) value = (value << 8) | static_cast<uint64_t>(frame[off + index]);
    return value;
  };

  std::string uuid6;
  std::string uuidFull;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    if (current_sensor_session(ip) != session_id) return true;
    auto it = sensors_meta_.find(ip);
    if (it != sensors_meta_.end() && it->second.hasUuid()) {
      uuid6 = it->second.uuidSuffix(6);
      uuidFull = it->second.uuidFull();
    }
  }

  const uint8_t isSampling = frame[4];
  const uint8_t isNtp = frame[5];
  const uint8_t isPps = frame[6];
  const uint8_t isUploading = frame[7];
  const uint8_t isWritingSdcard = frame[8];
  const uint32_t batteryMv = be32(9);
  const int batteryPercent = std::max(0, std::min(100,
      static_cast<int>(std::lround((static_cast<double>(batteryMv) / 1000.0 - 7.0) * 100.0 / 1.4))));
  const double remainingHours = battery_runtime::estimate_remaining_hours(static_cast<double>(batteryMv) / 1000.0);
  publish_battery_alarm_if_needed(ip, batteryMv, batteryPercent);
  const uint64_t sdcardFreeBytes = be64(13);
  const uint8_t gain = frame[21];
  const int64_t startupTimeUs = static_cast<int64_t>(be64(22));
  const int64_t lastPpsTimeUs = static_cast<int64_t>(be64(30));
  char timeBuf[32]{};
  {
#ifdef _WIN32
    std::time_t now_t = std::time(nullptr);
    std::tm tm_buf{};
    localtime_s(&tm_buf, &now_t);
#else
    std::time_t now_t = std::time(nullptr);
    std::tm tm_buf{};
    localtime_r(&now_t, &tm_buf);
#endif
    std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", &tm_buf);
  }

  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    if (current_sensor_session(ip) != session_id) return true;
    SensorInfo::RuntimeStatus status;
    status.hasStatus = true;
    status.timeText = std::string(timeBuf);
    status.isSampling = static_cast<int>(isSampling);
    status.isNtp = static_cast<int>(isNtp);
    status.isPps = static_cast<int>(isPps);
    status.isUploading = static_cast<int>(isUploading);
    status.isWritingSdcard = static_cast<int>(isWritingSdcard);
    status.gain = static_cast<int>(gain);
    status.batteryMv = static_cast<int64_t>(batteryMv);
    status.sdcardFreeBytes = sdcardFreeBytes;
    status.startupTimeUs = startupTimeUs;
    status.lastPpsTimeUs = lastPpsTimeUs;
    status.updatedAt = std::chrono::system_clock::now();
    sensors_meta_[ip].updateRuntimeStatus(status);
  }

  // The legacy 41-byte STA response carries the actual model3 gain. Feed it
  // through the same confirmation path used by GAIN replies so auto-adjust
  // reports the device-confirmed value instead of the default 128.
  (void)push_gain_filtered(ip, static_cast<uint64_t>(gain), true, "sta_status");

  persist_sensor_status_record(uuid6,
                               std::string(timeBuf),
                               ip,
                               isSampling,
                               isNtp,
                               isPps,
                               isUploading,
                               isWritingSdcard,
                               batteryMv,
                               sdcardFreeBytes,
                               gain,
                               startupTimeUs,
                               lastPpsTimeUs);

  try {
    simple_json::Value ev = simple_json::object();
    ev["kind"] = "event";
    ev["event"] = "sensor_status";
    ev["data"] = simple_json::object();
    tag_sensor_session(ev["data"], session_id);
    ev["data"]["ip"] = ip;
    ev["data"]["uuid_full"] = uuidFull;
    ev["data"]["uuid_suffix"] = uuid6;
    const std::string uuidDisplay = uuidproto::decode_display_text(uuidFull);
    if (!uuidDisplay.empty()) ev["data"]["uuid_display"] = uuidDisplay;
    ev["data"]["time"] = std::string(timeBuf);
    ev["data"]["is_sampling"] = static_cast<int>(isSampling);
    ev["data"]["is_ntp"] = static_cast<int>(isNtp);
    ev["data"]["is_pps"] = static_cast<int>(isPps);
    ev["data"]["is_uploading"] = static_cast<int>(isUploading);
    ev["data"]["is_writing_sdcard"] = static_cast<int>(isWritingSdcard);
    ev["data"]["battery_mv"] = static_cast<double>(batteryMv);
    ev["data"]["battery_percent"] = batteryPercent;
    ev["data"]["battery_voltage"] = static_cast<double>(batteryMv) / 1000.0;
    ev["data"]["estimated_runtime_hours"] = remainingHours;
    ev["data"]["estimated_runtime_text"] = battery_runtime::format_remaining_hours(remainingHours);
    ev["data"]["sdcard_free_bytes"] = std::to_string(sdcardFreeBytes);
    ev["data"]["gain"] = static_cast<int>(gain);
    ev["data"]["startup_us"] = std::to_string(startupTimeUs);
    ev["data"]["last_pps_us"] = std::to_string(lastPpsTimeUs);
    push_event(ev);
  } catch (...) {
  }

  try {
    std::ostringstream oss;
    oss << "[STA] " << device_label(ip)
        << " sampling=" << static_cast<int>(isSampling)
        << " ntp=" << static_cast<int>(isNtp)
        << " pps=" << static_cast<int>(isPps)
        << " uploading=" << static_cast<int>(isUploading)
        << " writing_sd=" << static_cast<int>(isWritingSdcard)
        << " battery_mv=" << batteryMv << " battery_percent=" << batteryPercent
        << " gain=" << static_cast<int>(gain)
        << " sd_free=" << sdcardFreeBytes
        << " startup_us=" << startupTimeUs
        << " last_pps_us=" << lastPpsTimeUs;
    sb::Logger::info(oss.str());
  } catch (...) {
  }

  return true;
}

bool SplitBackendServer::try_handle_slpc_reply(const std::string& ip,
                                               const std::vector<uint8_t>& frame) {
  if (frame.size() != 19u) return false;
  const bool successFrame = frame[0] == 'S' && frame[1] == 'T' && frame[2] == 'A' && frame[3] == 0x00
    && frame[4] == 'S' && frame[5] == 'L' && frame[6] == 'P' && frame[7] == 'C'
    && frame[16] == 'E' && frame[17] == 'S' && frame[18] == 'T';
  const bool errorFrame = frame[0] == 'E' && frame[1] == 'R' && frame[2] == 'R' && frame[3] == 0x00
    && frame[4] == 'S' && frame[5] == 'L' && frame[6] == 'P' && frame[7] == 'C'
    && frame[16] == 'E' && frame[17] == 'O' && frame[18] == 'E';
  if (!successFrame && !errorFrame) return false;

  const auto readLe32 = [&frame](size_t offset) -> uint32_t {
    return static_cast<uint32_t>(frame[offset])
      | (static_cast<uint32_t>(frame[offset + 1u]) << 8)
      | (static_cast<uint32_t>(frame[offset + 2u]) << 16)
      | (static_cast<uint32_t>(frame[offset + 3u]) << 24);
  };
  const auto readLe64 = [&frame](size_t offset) -> uint64_t {
    uint64_t value = 0;
    for (size_t index = 0; index < 8u; ++index) {
      value |= static_cast<uint64_t>(frame[offset + index]) << (8u * index);
    }
    return value;
  };

  const uint32_t wakeupAfterSleep = successFrame ? readLe32(8u) : 0u;
  const uint32_t sleepAfterBoot = successFrame ? readLe32(12u) : 0u;
  const uint64_t errorCode = errorFrame ? readLe64(8u) : 0u;
  bool paired = false;
  bool echoMismatch = false;
  bool confirmed = false;
  {
    std::lock_guard<std::mutex> lk(slpc_mtx_);
    auto it = slpc_pending_.find(ip);
    if (it != slpc_pending_.end() && it->second.active) {
      paired = true;
      if (successFrame) {
        const bool echoMatches = wakeupAfterSleep == it->second.expected_wakeup_s
          && sleepAfterBoot == it->second.expected_sleep_s;
        if (echoMatches) {
          it->second.received_wakeup_s = wakeupAfterSleep;
          it->second.received_sleep_s = sleepAfterBoot;
          it->second.success = true;
          it->second.done = true;
          it->second.reply_state = "confirmed";
          confirmed = true;
        } else {
          // A success-looking frame with a different echo is not a valid
          // confirmation. Keep waiting for a matching reply.
          echoMismatch = true;
          it->second.reply_state = "echo_mismatch";
        }
      } else {
        it->second.error_code = errorCode;
        it->second.success = false;
        it->second.done = true;
        it->second.reply_state = "device_error";
      }
    }
  }
  if (confirmed || (paired && !echoMismatch && errorFrame)) slpc_cv_.notify_all();

  std::string uuid6;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    const auto it = sensors_meta_.find(ip);
    if (it != sensors_meta_.end() && it->second.hasUuid()) uuid6 = it->second.uuidSuffix(6);
  }
  const std::string state = successFrame
    ? (echoMismatch ? "echo_mismatch" : (paired ? "confirmed" : "unsolicited"))
    : (paired ? "device_error" : "unsolicited");
  std::ostringstream log;
  log << "[SLPC] reply ip=" << ip << " uuid=" << (uuid6.empty() ? "unknown" : uuid6)
      << " state=" << state;
  if (successFrame) {
    log << " wakeup_after_sleep_s=" << wakeupAfterSleep
        << " sleep_after_boot_s=" << sleepAfterBoot;
  } else {
    log << " error_code=" << errorCode;
  }
  sb::Logger::info(log.str());

  try {
    simple_json::Value event = simple_json::object();
    event["kind"] = "event";
    event["event"] = "slpc_result";
    event["data"] = simple_json::object();
    event["data"]["ip"] = ip;
    event["data"]["uuid_suffix"] = uuid6;
    event["data"]["state"] = state;
    event["data"]["paired"] = paired;
    event["data"]["confirmed"] = confirmed;
    event["data"]["frame_bytes"] = 19;
    if (successFrame) {
      event["data"]["wakeup_after_sleep_s"] = static_cast<double>(wakeupAfterSleep);
      event["data"]["sleep_after_boot_s"] = static_cast<double>(sleepAfterBoot);
    } else {
      event["data"]["error_code"] = static_cast<double>(errorCode);
    }
    event["data"]["message"] = log.str();
    push_event(event);
  } catch (...) {
    sb::Logger::error("[SLPC] failed to publish reply event");
  }
  return true;
}

bool SplitBackendServer::try_handle_cpu_drift_status_frame(const std::string& ip,
                                                           const std::vector<uint8_t>& frame){
  constexpr size_t kFrameBytes = 1684;
  constexpr size_t kChainBytes = 828;
  constexpr size_t kSampleBytes = 36;
  constexpr size_t kHistoryBytes = 132;
  if (frame.size() != kFrameBytes ||
      frame[0] != 'C' || frame[1] != 'D' || frame[2] != 'R' || frame[3] != 'F') {
    return false;
  }

  const auto le16 = [&frame](size_t off) -> uint16_t {
    return static_cast<uint16_t>(frame[off]) |
      (static_cast<uint16_t>(frame[off + 1]) << 8);
  };
  const auto le32 = [&frame](size_t off) -> uint32_t {
    return static_cast<uint32_t>(frame[off]) |
      (static_cast<uint32_t>(frame[off + 1]) << 8) |
      (static_cast<uint32_t>(frame[off + 2]) << 16) |
      (static_cast<uint32_t>(frame[off + 3]) << 24);
  };
  const auto le64 = [&frame](size_t off) -> uint64_t {
    uint64_t value = 0;
    for (size_t index = 0; index < 8; ++index) {
      value |= static_cast<uint64_t>(frame[off + index]) << (8 * index);
    }
    return value;
  };
  const auto leI64 = [&le64](size_t off) -> int64_t {
    const uint64_t bits = le64(off);
    int64_t value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  };
  const auto leDouble = [&le64](size_t off) -> double {
    const uint64_t bits = le64(off);
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  };

  const uint16_t version = le16(4);
  const uint16_t totalLength = le16(6);
  if (version != 1 || totalLength != kFrameBytes) return false;

  const auto parseSample = [&](size_t off) -> simple_json::Value {
    simple_json::Value sample = simple_json::object();
    sample["master_time_us"] = std::to_string(leI64(off));
    sample["local_rx_time_us"] = std::to_string(leI64(off + 8));
    sample["sample_time_us"] = std::to_string(leI64(off + 16));
    sample["offset_us"] = std::to_string(leI64(off + 24));
    sample["sequence"] = static_cast<double>(le32(off + 32));
    return sample;
  };

  const auto parseHistory = [&](size_t off) -> simple_json::Value {
    simple_json::Value history = simple_json::object();
    history["valid"] = frame[off] != 0;
    history["epoch"] = static_cast<double>(le32(off + 4));
    history["calculation_index"] = static_cast<double>(le32(off + 8));
    history["calculated_at_us"] = std::to_string(leI64(off + 12));
    history["previous_sample"] = parseSample(off + 20);
    history["current_sample"] = parseSample(off + 20 + kSampleBytes);
    history["master_delta_us"] = std::to_string(leI64(off + 92));
    history["local_delta_us"] = std::to_string(leI64(off + 100));
    history["offset_delta_us"] = std::to_string(leI64(off + 108));
    history["raw_drift_ppm"] = leDouble(off + 116);
    history["filtered_drift_ppm"] = leDouble(off + 124);
    return history;
  };

  const auto parseChain = [&](size_t off) -> simple_json::Value {
    simple_json::Value chain = simple_json::object();
    const uint8_t windowCount = std::min<uint8_t>(frame[off + 2], 5);
    const uint8_t historyCount = std::min<uint8_t>(frame[off + 3], 5);
    const uint8_t windowIndex = static_cast<uint8_t>(frame[off + 4] % 5);
    const uint8_t historyIndex = static_cast<uint8_t>(frame[off + 5] % 5);
    chain["valid"] = frame[off] != 0;
    chain["stale"] = frame[off + 1] != 0;
    chain["window_count"] = static_cast<double>(windowCount);
    chain["history_count"] = static_cast<double>(historyCount);
    chain["window_index"] = static_cast<double>(windowIndex);
    chain["history_index"] = static_cast<double>(historyIndex);
    chain["has_previous_calc_sample"] = frame[off + 6] != 0;
    chain["epoch"] = static_cast<double>(le32(off + 8));
    chain["received_sample_count"] = static_cast<double>(le32(off + 12));
    chain["calculated_count"] = static_cast<double>(le32(off + 16));
    chain["samples_since_calculation"] = static_cast<double>(le32(off + 20));
    chain["last_sample_time_us"] = std::to_string(leI64(off + 24));
    chain["last_calculated_time_us"] = std::to_string(leI64(off + 32));
    chain["latest_raw_drift_ppm"] = leDouble(off + 40);
    chain["latest_filtered_drift_ppm"] = leDouble(off + 48);
    chain["latest_sample"] = parseSample(off + 56);
    chain["previous_calc_sample"] = parseSample(off + 92);

    simple_json::Value windowRaw = simple_json::array();
    for (size_t index = 0; index < 5; ++index) {
      windowRaw.as_array().push_back(leDouble(off + 128 + index * 8));
    }
    chain["drift_window_ppm"] = windowRaw;

    simple_json::Value windowChronological = simple_json::array();
    const size_t windowStart = (static_cast<size_t>(windowIndex) + 5u - windowCount) % 5u;
    for (size_t index = 0; index < windowCount; ++index) {
      const size_t slot = (windowStart + index) % 5u;
      windowChronological.as_array().push_back(leDouble(off + 128 + slot * 8));
    }
    chain["drift_window_chronological_ppm"] = windowChronological;

    simple_json::Value historyRaw = simple_json::array();
    for (size_t index = 0; index < 5; ++index) {
      historyRaw.as_array().push_back(parseHistory(off + 168 + index * kHistoryBytes));
    }
    chain["history_slots"] = historyRaw;

    simple_json::Value historyChronological = simple_json::array();
    const size_t historyStart = (static_cast<size_t>(historyIndex) + 5u - historyCount) % 5u;
    for (size_t index = 0; index < historyCount; ++index) {
      const size_t slot = (historyStart + index) % 5u;
      historyChronological.as_array().push_back(parseHistory(off + 168 + slot * kHistoryBytes));
    }
    chain["history"] = historyChronological;
    return chain;
  };

  std::string uuid6;
  std::string uuidFull;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto it = sensors_meta_.find(ip);
    if (it != sensors_meta_.end()) {
      uuid6 = it->second.uuidSuffix(6);
      uuidFull = it->second.uuidFull();
    }
  }

  const uint8_t mode = frame[16];
  const uint8_t preferredSource = frame[17];
  const auto modeName = [](uint8_t value) -> std::string {
    switch (value) {
      case 0: return "DISABLED";
      case 1: return "UWB";
      case 2: return "RMT";
      case 3: return "UWB_RMT";
      default: return std::string("UNKNOWN(") + std::to_string(value) + ')';
    }
  };
  const auto sourceName = [](uint8_t value) -> std::string {
    if (value == 0) return "UWB";
    if (value == 1) return "RMT";
    if (value == 255) return "NONE";
    return std::string("UNKNOWN(") + std::to_string(value) + ')';
  };

  simple_json::Value data = simple_json::object();
  data["protocol"] = "CDRF_STATUS_V1";
  data["frame_bytes"] = static_cast<double>(frame.size());
  data["version"] = static_cast<double>(version);
  data["total_length"] = static_cast<double>(totalLength);
  data["ip"] = ip; data["uuid_suffix"] = uuid6; data["uuid_full"] = uuidFull;
  const std::string uuidDisplay = uuidproto::decode_display_text(uuidFull);
  if (!uuidDisplay.empty()) data["uuid_display"] = uuidDisplay;
  data["captured_at_us"] = std::to_string(leI64(8));
  data["mode"] = static_cast<double>(mode); data["mode_name"] = modeName(mode);
  data["preferred_source"] = static_cast<double>(preferredSource);
  data["preferred_source_name"] = sourceName(preferredSource);
  data["uwb_minus_rmt_ppm"] = leDouble(20);
  data["uwb"] = parseChain(28);
  data["rmt"] = parseChain(28 + kChainBytes);

  simple_json::Value event = simple_json::object();
  event["kind"] = "event"; event["event"] = "cpu_drift_status"; event["data"] = data;
  push_event(event);
  return true;
}

bool SplitBackendServer::try_handle_cfg(const std::string& ip, const uint8_t* data, size_t len){
  // Strict framing: 'C''F''G' 0x00 + 105B payload + 'E''O''C'
  const size_t kHdr = 4, kPay = 105, kTail = 3;
  if (!data || len < kHdr + kPay + kTail) return false;
  const char* p = reinterpret_cast<const char*>(data);
  if (!(p[0]=='C' && p[1]=='F' && p[2]=='G')) return false;
  if (p[3] != '\0') return false;
  if (!(p[kHdr + kPay]   =='E' && p[kHdr + kPay + 1]=='O' && p[kHdr + kPay + 2]=='C')) return false;

  const char* q = p + kHdr; // payload base
  auto be32=[&](const char* x)->uint32_t{ return ((uint32_t)(unsigned char)x[0]<<24)|((uint32_t)(unsigned char)x[1]<<16)|((uint32_t)(unsigned char)x[2]<<8)|((uint32_t)(unsigned char)x[3]); };
  auto be64=[&](const char* x)->uint64_t{ uint64_t v=0; for(int i=0;i<8;++i){ v=(v<<8)|(uint64_t)(unsigned char)x[i]; } return v; };
  auto read_str=[&](const char* x,size_t n)->std::string{ size_t u=0; while(u<n && x[u]!='\0') ++u; std::string s(x,x+u); while(!s.empty() && (unsigned char)s.back()<0x20) s.pop_back(); return s; };
  auto looks_printable=[&](const std::string& s){ if(s.empty()) return false; for(char c:s){ unsigned char u=(unsigned char)c; if(u<32||u>126) return false;} return true; };
  auto looks_ip_or_host=[&](const std::string& s){ if(s.empty()) return false; bool hasDot=false; for(char c:s){ if(!(std::isalnum((unsigned char)c)||c=='.'||c=='-')) return false; if(c=='.') hasDot=true;} return hasDot; };
  auto looks_time=[&](const std::string& s){ if(s.size()<8||s.size()>19) return false; for(char c:s){ if(!(std::isdigit((unsigned char)c)||c=='-'||c==':'||c==' ')) return false;} return true; };

  size_t off_time=0, off_ssid=off_time+9, off_pass=off_ssid+17, off_ip=off_pass+9, off_port=off_ip+46, off_mode=off_port+4, off_trin=off_mode+4, off_rec=off_trin+8, off_sr=off_rec+4;
  std::string time = read_str(q+off_time,9);
  std::string ssid = read_str(q+off_ssid,17);
  std::string pass = read_str(q+off_pass,9);
  std::string hostip = read_str(q+off_ip,46);
  uint32_t hostport = be32(q+off_port);
  uint32_t trimode  = be32(q+off_mode);
  uint64_t trinum   = be64(q+off_trin);
  uint32_t recordnum = be32(q+off_rec);
  uint32_t samplerate_code = be32(q+off_sr);

  int sane=0;
  if(looks_time(time))++sane; if(looks_printable(ssid))++sane; if(looks_printable(pass))++sane; if(looks_ip_or_host(hostip))++sane;
  if(hostport>0&&hostport<=65535)++sane; if(trimode<=10)++sane; if(recordnum<100000000U)++sane; if(samplerate_code<=1000000U)++sane;
  if (sane < 5) return false; // require stronger sanity to avoid false positives

  std::ostringstream oss; oss<<"[CFG] "<<device_label(ip)<<"\n";
  oss<<"time:"<<time<<"\nssid:"<<ssid<<"\npassword:"<<pass<<"\nhostip:"<<hostip<<"\nhostport:"<<hostport
     <<"\ntrimode:"<<trimode<<"\ntrinum:"<<trinum<<"\nrecordnum:"<<recordnum;
  {
    std::string hint; switch(samplerate_code){ case 0:hint=" (20000 Hz)";break; case 1:hint=" (10000 Hz)";break; case 2:hint=" (5000 Hz)";break; case 3:hint=" (1000 Hz)";break; default: break;}
    oss<<"\nsamplerate:"<<samplerate_code<<hint;
  }
  std::string txt = oss.str(); sb::Logger::info(txt);
  simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object(); ev["data"]["text"]=txt; push_event(ev);
  return true;
}

bool SplitBackendServer::try_handle_version(const std::string& ip, uint64_t session_id, const uint8_t* data, size_t len){
  // Detect ASCII version frame: starts with "VER" and ends with "EOV"
  if (!data || len < 6) return false;
  const char* b = reinterpret_cast<const char*>(data);
  const int n = static_cast<int>(len);

  int start = -1;
  for (int i = 0; i + 2 < n; ++i){
    if (b[i]=='V' && b[i+1]=='E' && b[i+2]=='R'){ start = i; break; }
  }
  if (start < 0) return false;
  int end = -1;
  for (int j = start + 3; j + 2 < n; ++j){
    if (b[j]=='E' && b[j+1]=='O' && b[j+2]=='V'){ end = j; break; }
  }
  if (end <= start + 3) return false;

  std::string full(b + start, b + end + 3);   // include head & tail
  std::string core(b + start + 3, b + end);   // version body
  std::string version; version.reserve(core.size());
  for (unsigned char c : core){ if (c >= 32 && c <= 126) version.push_back(static_cast<char>(c)); }

  std::ostringstream oss;
  // Line1: raw frame for diagnostics
  oss << "[VER] 收到设备版本帧（含头尾）: " << full << "\n";
  // Line2: parsed version with device label (UUID6/IP)
  oss << "[VER] 解析版本: " << (version.empty() ? std::string("<空>") : version)
      << " " << device_label(ip);

  std::string txt = oss.str();
  sb::Logger::info(txt);
  simple_json::Value ev = simple_json::object();
  ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
  ev["data"]["text"] = txt;
  ev["data"]["ip"] = ip;
  ev["data"]["firmware_version"] = version;
  tag_sensor_session(ev["data"], session_id);
  push_event(ev);
  return true;
}

// 解析设备时间："STA0 TIME <8B> EST"，其中 8 字节为小端序微秒级时间戳或时间偏移
// 将其转换为本地时间字符串并推送到 UI
bool SplitBackendServer::try_handle_timeoffset(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 19) return false;
  const char* b = reinterpret_cast<const char*>(data);
  const int n = static_cast<int>(len);

  for (int i=0; i + 4 < n; ++i){
    if (b[i]=='S' && b[i+1]=='T' && b[i+2]=='A' && (b[i+3]=='0' || b[i+3]=='\0')){
      int j = i + 4;
      // 可选空格
      if (j < n && b[j]==' ') ++j;
      // 查找 TIME 关键字
      if (j + 4 <= n && b[j]=='T' && b[j+1]=='I' && b[j+2]=='M' && b[j+3]=='E'){
        int base = j + 4; // 紧随 TIME 之后的 8B 小端参数
        // 可选空格
        if (base < n && b[base]==' ') ++base;
        int tail = base + 8;
        if (tail + 3 <= n && b[tail]=='E' && b[tail+1]=='S' && b[tail+2]=='T'){
          // 读取 64 位小端微秒值
          uint64_t us = 0ULL; for (int t=0; t<8; ++t) us |= (uint64_t)(unsigned char)b[base+t] << (8*t);
          // 将微秒转换为本地时间字符串（若值合理），否则以时长显示
          std::string disp;
          try{
            // 合理范围：1970-01-01 到 2100-01-01 的 Unix 微秒时间戳
            const uint64_t min_us = 0ULL;
            const uint64_t max_us = 4102444800ULL * 1000000ULL; // 2100-01-01
            if (us >= min_us && us <= max_us){
              time_t sec = (time_t)(us / 1000000ULL);
              uint32_t rem_us = (uint32_t)(us % 1000000ULL);
#ifdef _WIN32
              std::tm tm_buf{}; localtime_s(&tm_buf, &sec);
#else
              std::tm tm_buf{}; localtime_r(&sec, &tm_buf);
#endif
              char ts[64]{};
              std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
              std::ostringstream oss;
              oss << ts << "." << std::setw(6) << std::setfill('0') << rem_us;
              disp = oss.str();
            } else {
              // 作为时长显示（天-时-分-秒.毫秒）
              uint64_t total_ms = us / 1000ULL;
              uint64_t days = total_ms / (24ULL*3600ULL*1000ULL);
              uint64_t rem = total_ms % (24ULL*3600ULL*1000ULL);
              uint64_t hh = rem / (3600ULL*1000ULL);
              rem %= (3600ULL*1000ULL);
              uint64_t mm = rem / (60ULL*1000ULL);
              rem %= (60ULL*1000ULL);
              uint64_t ss = rem / 1000ULL;
              uint64_t ms = rem % 1000ULL;
              std::ostringstream oss;
              oss << days << "d "
                  << std::setw(2) << std::setfill('0') << hh << ":"
                  << std::setw(2) << std::setfill('0') << mm << ":"
                  << std::setw(2) << std::setfill('0') << ss << "."
                  << std::setw(3) << std::setfill('0') << ms;
              disp = oss.str();
            }
          }catch(...){ disp = "<解析失败>"; }

          std::ostringstream oss;
          oss << "[TIME] 时间/偏移: " << disp
              << " (raw_us=" << us << ") "
              << device_label(ip);
          std::string txt = oss.str();
          sb::Logger::info(txt);
          try{
            simple_json::Value ev = simple_json::object();
            ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
            ev["data"]["text"] = txt; push_event(ev);
          }catch(...){ }
          return true;
        }
      }
    }
  }
  return false;
}

// 解析测距结果："STA\x00 UWB\x00 para EST"
// 新格式 para(11B)：
// [0..3]  = distance_float_bits(IEEE754, little-endian)
// [4..6]  = target_addr(24-bit, little-endian)
// [7..9]  = self_addr(24-bit, little-endian)
// [10]    = measure_channel(uint8)
// 兼容上一版 para(10B)：
// [0..3]  = distance_float_bits(IEEE754, little-endian)
// [4..6]  = target_addr(24-bit, little-endian)
// [7..9]  = self_addr(24-bit, little-endian)
// 兼容旧格式 para(8B)：
// [63:48] = self_addr(16-bit)
// [47:32] = target_addr(16-bit)
// [31:0]  = distance_float_bits(IEEE754)
bool SplitBackendServer::try_handle_sta_uwb(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 19) return false;
  const char* b = reinterpret_cast<const char*>(data);
  const int n = static_cast<int>(len);

  auto expand_addr24 = [this](uint32_t addr, const std::string& preferredIp)->uint32_t {
    if (addr > 0xFFFFu) return addr;

    uint32_t preferredAddr = 0;
    bool preferredMatched = false;
    uint32_t uniqueAddr = 0;
    bool found = false;
    bool ambiguous = false;

    std::lock_guard<std::mutex> lk(map_mtx_);
    if (!preferredIp.empty()) {
      auto it = sensors_meta_.find(preferredIp);
      if (it != sensors_meta_.end() && it->second.hasUuid()) {
        const std::string uuid6 = it->second.uuidSuffix(6);
        if (parse_uuid_suffix24(uuid6, &preferredAddr) && (preferredAddr & 0xFFFFu) == addr) {
          preferredMatched = true;
        }
      }
    }

    for (const auto& entry : sensors_meta_) {
      if (!entry.second.hasUuid()) continue;
      uint32_t candidateAddr = 0;
      if (!parse_uuid_suffix24(entry.second.uuidSuffix(6), &candidateAddr)) continue;
      if ((candidateAddr & 0xFFFFu) != addr) continue;
      if (!found) {
        uniqueAddr = candidateAddr;
        found = true;
        continue;
      }
      if (uniqueAddr != candidateAddr) {
        ambiguous = true;
        break;
      }
    }

    if (preferredMatched) return preferredAddr;
    if (found && !ambiguous) return uniqueAddr;
    return addr;
  };

  auto push_uwb = [&](uint32_t self_addr, uint32_t target_addr, float distance, uint8_t measure_channel)->bool{
    std::string epoch;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);epoch=scope_epoch_;
      if(!scope_id_.empty()){
        if (!scope_member_locked(ip,self_addr) || !scope_member_locked({},target_addr)) return true;
        // POLL is registered under the initiator's IP. A responder reports
        // its own address as self and the initiator as target.
        auto pending=scope_pending_.find(ip);
        if (pending==scope_pending_.end() || pending->second!=(target_addr&65535)) {
          pending=std::find_if(scope_pending_.begin(),scope_pending_.end(),[&](const auto& request) {
            return request.second==(self_addr&65535) && scope_member_locked(request.first,target_addr);
          });
        }
        if (pending==scope_pending_.end()) return true;
        scope_pending_.erase(pending);
      }
    }
    const double rawDistance = static_cast<double>(distance);
    double correctedDistance = rawDistance;
    double calibrationOffset = 0.0;
    std::string calibrationSource;
    const bool calibrationMode = uwb_calibration_mode_active_now();
    const bool calibrated = calibrationMode
      ? false
      : apply_uwb_calibration(measure_channel,
                              rawDistance,
                              &correctedDistance,
                              &calibrationOffset,
                              &calibrationSource);
    // UWB2 兼容日志：标定期间必须写原始距离，普通定位写实际有效距离。
    uwb_range_logger_.write_range(target_addr, self_addr,
                                  calibrationMode ? rawDistance : correctedDistance,
                                  measure_channel, calibrationMode);
    std::ostringstream oss;
    oss << "[UWB] 测距结果 " << device_label(ip)
        << " self=0x" << std::uppercase << std::hex << std::setw(6) << std::setfill('0') << self_addr
        << " target=0x" << std::uppercase << std::hex << std::setw(6) << std::setfill('0') << target_addr
        << std::dec << std::nouppercase
        << " distance=" << std::fixed << std::setprecision(6) << correctedDistance
        << " channel=" << static_cast<unsigned int>(measure_channel);
    if (calibrated) {
      oss << " raw=" << std::fixed << std::setprecision(6) << rawDistance
          << " cal_offset=" << std::fixed << std::setprecision(6) << calibrationOffset;
    }
    const std::string txt = oss.str();
    sb::Logger::info(txt);
    try{
      simple_json::Value ev2 = simple_json::object();
      ev2["kind"] = "event";
      ev2["event"] = "uwb_result";
      ev2["data"] = simple_json::object();
      ev2["data"]["ip"] = ip;
      ev2["data"]["device"] = device_label(ip);
      ev2["data"]["scope_epoch"]=epoch;
      ev2["data"]["self_addr"] = (double)self_addr;
      ev2["data"]["target_addr"] = (double)target_addr;
      ev2["data"]["distance"] = correctedDistance;
      ev2["data"]["final_dis"] = correctedDistance;
      ev2["data"]["raw_distance"] = rawDistance;
      ev2["data"]["calibrated"] = calibrated;
      ev2["data"]["calibration_mode"] = calibrationMode;
      ev2["data"]["calibration_offset"] = calibrationOffset;
      ev2["data"]["calibration_source"] = calibrationSource;
      ev2["data"]["channel"] = (double)measure_channel;
      ev2["data"]["backend_event_ms"] = (double)duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
      push_event(ev2);

      simple_json::Value ev = simple_json::object();
      ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
      ev["data"]["text"] = txt;
      push_event(ev);
    }catch(...){ }
    return true;
  };

  // 二进制严格匹配：STA\0 + UWB\0 + para(11B / 10B / legacy 8B) + EST
  for (int i=0; i+4+4+8+3<=n; ++i){
    if (!(b[i]=='S' && b[i+1]=='T' && b[i+2]=='A' && b[i+3]=='\0')) continue;
    int j = i + 4;
    if (j < n && b[j] == ' ') ++j;
    if (!(j+4<=n && b[j]=='U' && b[j+1]=='W' && b[j+2]=='B' && b[j+3]=='\0')) continue;
    int base = j + 4;
    if (base < n && b[base] == ' ') ++base;
    bool matchedNewFrame = false;
    if (base + 11 <= n) {
      int tail11 = base + 11;
      if (tail11 < n && b[tail11] == ' ') ++tail11;
      if (tail11+3<=n && b[tail11]=='E' && b[tail11+1]=='S' && b[tail11+2]=='T') {
        matchedNewFrame = true;
        uint32_t dist_bits = 0;
        dist_bits |= (uint32_t)(uint8_t)b[base+0];
        dist_bits |= ((uint32_t)(uint8_t)b[base+1] << 8);
        dist_bits |= ((uint32_t)(uint8_t)b[base+2] << 16);
        dist_bits |= ((uint32_t)(uint8_t)b[base+3] << 24);
        float distance = 0.0f;
        std::memcpy(&distance, &dist_bits, sizeof(distance));
        const uint32_t target_addr = (uint32_t)(uint8_t)b[base+4]
          | ((uint32_t)(uint8_t)b[base+5] << 8)
          | ((uint32_t)(uint8_t)b[base+6] << 16);
        const uint32_t self_addr = (uint32_t)(uint8_t)b[base+7]
          | ((uint32_t)(uint8_t)b[base+8] << 8)
          | ((uint32_t)(uint8_t)b[base+9] << 16);
        const uint8_t measure_channel = static_cast<uint8_t>(b[base+10]);
        return push_uwb(self_addr, target_addr, distance, measure_channel);
      }
    }
    if (!matchedNewFrame && base + 10 <= n) {
      int tail10 = base + 10;
      if (tail10 < n && b[tail10] == ' ') ++tail10;
      if (tail10+3<=n && b[tail10]=='E' && b[tail10+1]=='S' && b[tail10+2]=='T') {
        matchedNewFrame = true;
        uint32_t dist_bits = 0;
        dist_bits |= (uint32_t)(uint8_t)b[base+0];
        dist_bits |= ((uint32_t)(uint8_t)b[base+1] << 8);
        dist_bits |= ((uint32_t)(uint8_t)b[base+2] << 16);
        dist_bits |= ((uint32_t)(uint8_t)b[base+3] << 24);
        float distance = 0.0f;
        std::memcpy(&distance, &dist_bits, sizeof(distance));
        const uint32_t target_addr = (uint32_t)(uint8_t)b[base+4]
          | ((uint32_t)(uint8_t)b[base+5] << 8)
          | ((uint32_t)(uint8_t)b[base+6] << 16);
        const uint32_t self_addr = (uint32_t)(uint8_t)b[base+7]
          | ((uint32_t)(uint8_t)b[base+8] << 8)
          | ((uint32_t)(uint8_t)b[base+9] << 16);
        return push_uwb(self_addr, target_addr, distance, recent_uwb_measure_channel(ip));
      }
    }
    if (matchedNewFrame) continue;

    if (base + 8 > n) continue;
    int tail = base + 8;
    if (tail < n && b[tail] == ' ') ++tail;
    if (!(tail+3<=n && b[tail]=='E' && b[tail+1]=='S' && b[tail+2]=='T')) continue;

    uint32_t dist_bits = 0;
    dist_bits |= (uint32_t)(uint8_t)b[base+0];
    dist_bits |= ((uint32_t)(uint8_t)b[base+1] << 8);
    dist_bits |= ((uint32_t)(uint8_t)b[base+2] << 16);
    dist_bits |= ((uint32_t)(uint8_t)b[base+3] << 24);
    float distance = 0.0f;
    std::memcpy(&distance, &dist_bits, sizeof(distance));
    uint32_t target_addr = (uint32_t)(uint8_t)b[base+4] | ((uint32_t)(uint8_t)b[base+5] << 8);
    uint32_t self_addr = (uint32_t)(uint8_t)b[base+6] | ((uint32_t)(uint8_t)b[base+7] << 8);

    if (!(distance > -1.0e6f && distance < 1.0e6f)){
      const uint32_t self_old = (uint32_t)(uint8_t)b[base] | ((uint32_t)(uint8_t)b[base+1] << 8);
      const uint32_t target_old = (uint32_t)(uint8_t)b[base+2] | ((uint32_t)(uint8_t)b[base+3] << 8);
      uint32_t dist_old_bits = 0;
      dist_old_bits |= (uint32_t)(uint8_t)b[base+4];
      dist_old_bits |= ((uint32_t)(uint8_t)b[base+5] << 8);
      dist_old_bits |= ((uint32_t)(uint8_t)b[base+6] << 16);
      dist_old_bits |= ((uint32_t)(uint8_t)b[base+7] << 24);
      float distance_old = 0.0f;
      std::memcpy(&distance_old, &dist_old_bits, sizeof(distance_old));
      return push_uwb(self_old, target_old, distance_old, recent_uwb_measure_channel(ip));
    }

    self_addr = expand_addr24(self_addr, ip);
    target_addr = expand_addr24(target_addr, std::string());
    return push_uwb(self_addr, target_addr, distance, recent_uwb_measure_channel(ip));
  }
  return false;
}

bool SplitBackendServer::try_handle_pps(const std::string& ip, const uint8_t* data, size_t len){
  // 仅在 AT+ 指令或 STA0 区块中解析 PPS，避免与 ERR0 报警混淆
  if (!data || len < 19) return false;
  const char* b = reinterpret_cast<const char*>(data);
  const int n = static_cast<int>(len);

  auto push_pps = [&](uint64_t raw)->bool{
    std::ostringstream oss;
    std::string state;
    if (raw == 1ULL) state = "已PPS";
    else if (raw == 2ULL) state = "进入扩散从机模式";
    else if (raw == 3ULL) state = "进入非扩散从机模式";
    else state = "未PPS";
    oss << "[PPS] " << state
        << " raw=" << raw
        << " IP=" << ip;
    {
      std::string uuid6 = device_label(ip);
      if (!uuid6.empty()) oss << " UUID=" << uuid6;
    }
    std::string txt = oss.str();
    sb::Logger::info(txt);
    simple_json::Value ev = simple_json::object();
    ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
    ev["data"]["text"] = txt; push_event(ev);
    return true;
  };

  auto has_seq = [&](int pos, const char* s)->bool{
    for (int i=0; s[i] && pos+i<n; ++i){ if (b[pos+i] != s[i]) return false; } return true; };

  // 若存在 ERR0 且位置在 PPS 之前，则交由 ERR0 解析，不在此处处理
  int firstPps = -1;
  for (int i=0; i + 3 < n; ++i){ if (b[i]=='P' && b[i+1]=='P' && b[i+2]=='S' && (b[i+3]=='0'||b[i+3]=='\0')){ firstPps=i; break; } }
  int errPos = -1;
  for (int i=0; i + 3 < n; ++i){ if (b[i]=='E' && b[i+1]=='R' && b[i+2]=='R' && (b[i+3]=='0'||b[i+3]=='\0')){ errPos=i; break; } }
  if (errPos != -1 && (firstPps == -1 || errPos <= firstPps)) return false;

  // 模式1：AT+ ... PPS0 + 8B (LE) + EAT/EST
  for (int i=0; i + 3 < n; ++i){
    if (has_seq(i, "AT+")){
      for (int k=i+3; k + 4 + 8 + 3 <= n; ++k){
        if (b[k]=='P' && b[k+1]=='P' && b[k+2]=='S' && (b[k+3]=='0' || b[k+3]=='\0')){
          int base = k + 4; int tail = base + 8;
          if (tail + 3 <= n && ((b[tail]=='E' && b[tail+1]=='A' && b[tail+2]=='T') || (b[tail]=='E' && b[tail+1]=='S' && b[tail+2]=='T'))){
            uint64_t raw = 0ULL; for (int t=0; t<8; ++t) raw |= (uint64_t)(unsigned char)b[base+t] << (8*t);
            return push_pps(raw);
          }
          break; // 避免在同一 AT+ 区块内重复搜索
        }
      }
    }
  }

  // 模式2：STA0 ... PPS0 + 8B (LE) + EST（限定在 STA0 块内搜索，避免误匹配）
  for (int i=0; i + 4 < n; ++i){
    if (b[i]=='S' && b[i+1]=='T' && b[i+2]=='A' && (b[i+3]=='0' || b[i+3]=='\0')){
      int j = i + 4;
      for (int k=j; k + 4 + 8 + 3 <= n && k < j + 64; ++k){
        if (b[k]=='P' && b[k+1]=='P' && b[k+2]=='S' && (b[k+3]=='0' || b[k+3]=='\0')){
          int base = k + 4; int tail = base + 8;
          if (tail + 3 <= n && b[tail]=='E' && b[tail+1]=='S' && b[tail+2]=='T'){
            uint64_t raw = 0ULL; for (int t=0; t<8; ++t) raw |= (uint64_t)(unsigned char)b[base+t] << (8*t);
            return push_pps(raw);
          }
          break; // 仅处理首个 PPS
        }
      }
    }
  }
  return false;
}

// 解析 19 字节状态帧：STA0 PPS0 <8B LE status> EST，并将 bit0..bit4 映射到标志文本
bool SplitBackendServer::try_handle_pps_status19(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 19) return false;
  const char* b = reinterpret_cast<const char*>(data);
  const int n = static_cast<int>(len);
  auto push_status = [&](uint64_t statusVal){
    std::vector<std::string> flags;
    if (statusVal & (1ULL<<0)) flags.push_back("master");
    if (statusVal & (1ULL<<1)) flags.push_back("slave");
    if (statusVal & (1ULL<<2)) flags.push_back("relay");
    if (statusVal & (1ULL<<3)) flags.push_back("NTP已开启");
    if (statusVal & (1ULL<<4)) flags.push_back("PPS有效");
    std::string flagText; if (flags.empty()) flagText = "无"; else { for(size_t k=0;k<flags.size();++k){ if(k) flagText += ", "; flagText += flags[k]; } }
    std::ostringstream oss; oss << "[PPS-STATUS] " << device_label(ip) << " -> 设备状态=" << flagText
                                << " (status=" << (unsigned long long)statusVal << ")";
    std::string txt = oss.str();
    try{
      simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object();
      ev["data"]["text"] = txt; push_event(ev);
    }catch(...){ }
    sb::Logger::info(txt);
    return true;
  };
  for (int i=0; i + 19 <= n; ++i){
    const char* base = b + i;
    if (!(base[16]=='E' && base[17]=='S' && base[18]=='T')) continue;
    if (base[0]=='S' && base[1]=='T' && base[2]=='A' && base[3]==0x00 &&
        base[4]=='P' && base[5]=='P' && base[6]=='S' && base[7]==0x00){
      uint64_t v=0ULL; for(int t=0;t<8;++t) v |= (uint64_t)(uint8_t)base[8+t] << (8*t);
      return push_status(v);
    }
  }
  return false;
}

// 解析 19 字节时间帧：STA0 RST0 <8B LE time> EST，并以 "单位us/5s" 输出
bool SplitBackendServer::try_handle_pps_time19(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 19) return false;
  const char* b = reinterpret_cast<const char*>(data);
  const int n = static_cast<int>(len);
  auto push_time = [&](uint64_t t){
    std::ostringstream oss; oss << "[PPS] " << device_label(ip) << " -> 时间=" << (unsigned long long)t << " 单位us/5s";
    std::string txt = oss.str();
    try{
      simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object();
      ev["data"]["text"] = txt; push_event(ev);
    }catch(...){ }
    sb::Logger::info(txt);
    return true;
  };
  for (int i=0; i + 19 <= n; ++i){
    const char* base = b + i;
    if (!(base[16]=='E' && base[17]=='S' && base[18]=='T')) continue;
    if (base[0]=='S' && base[1]=='T' && base[2]=='A' && base[3]==0x00 &&
        base[4]=='R' && base[5]=='S' && base[6]=='T' && base[7]==0x00){
      uint64_t t=0ULL; for(int k=0;k<8;++k) t |= (uint64_t)(uint8_t)base[8+k] << (8*k);
      return push_time(t);
    }
  }
  return false;
}

// 解析 19 字节 GPS 时间差帧：GPS0 OFST <8B LE int64> EST
// 其中 8 字节为小端有符号时间差，表示收到 GPS PPS 后当前设备时间与真实时间之差
bool SplitBackendServer::try_handle_gps_timeoffset19(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 19) return false;
  const char* b = reinterpret_cast<const char*>(data);
  const int n = static_cast<int>(len);

  for (int i = 0; i + 19 <= n; ++i){
    const char* base = b + i;
    if (!(base[16] == 'E' && base[17] == 'S' && base[18] == 'T')) continue;
    if (!(base[0] == 'G' && base[1] == 'P' && base[2] == 'S' && (base[3] == '0' || base[3] == '\0'))) continue;
    if (!(base[4] == 'O' && base[5] == 'F' && base[6] == 'S' && base[7] == 'T')) continue;

    uint64_t raw = 0ULL;
    for (int k = 0; k < 8; ++k) raw |= (uint64_t)(uint8_t)base[8 + k] << (8 * k);
    const int64_t offsetUs = static_cast<int64_t>(raw);
    const double offsetMs = static_cast<double>(offsetUs) / 1000.0;

    std::ostringstream oss;
    oss << "[GPS-OFST] " << device_label(ip)
        << " -> relay时间差=" << offsetUs << " us"
        << " (" << std::fixed << std::setprecision(3) << offsetMs << " ms)";
    const std::string txt = oss.str();

    try{
      simple_json::Value ev = simple_json::object();
      ev["kind"] = "event";
      ev["event"] = "gps_time_offset";
      ev["data"] = simple_json::object();
      ev["data"]["ip"] = ip;
      ev["data"]["device"] = device_label(ip);
      ev["data"]["time_offset_us"] = (double)offsetUs;
      ev["data"]["text"] = txt;
      push_event(ev);
    }catch(...){ }

    sb::Logger::info(txt);
    return true;
  }
  return false;
}

bool SplitBackendServer::try_handle_gain(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 19) return false;
  const char* b = reinterpret_cast<const char*>(data);
  const int n = static_cast<int>(len);

  // 区分：不在此处理 ERR0 的 GAIN，交由 try_handle_cmd_error

  // 模式A：AT+... GAIN + 8B (LE) + EAT/EST —— 查询增益返回
  for (int i=0; i + 3 < n; ++i){
    if (b[i]=='A' && b[i+1]=='T' && b[i+2]=='+'){
      int j = i + 3;
      for (int k=j; k + 4 + 8 + 3 <= n && k < j + 64; ++k){
        if (b[k]=='G' && b[k+1]=='A' && b[k+2]=='I' && b[k+3]=='N'){
          int base = k + 4; int tail = base + 8;
          if (tail + 3 <= n && ((b[tail]=='E' && b[tail+1]=='A' && b[tail+2]=='T') || (b[tail]=='E' && b[tail+1]=='S' && b[tail+2]=='T'))){
            uint64_t raw = 0ULL; for (int t=0; t<8; ++t) raw |= (uint64_t)(unsigned char)b[base+t] << (8*t);
            return push_gain_filtered(ip, raw, false, "at_gain_reply");
          }
          break; // 当前 AT+ 块只处理首个 GAIN
        }
      }
    }
  }

  // 模式B：STA0 ... GAIN + 8B (LE) + EST —— 设备状态块返回
  for (int i=0; i + 4 < n; ++i){
    if (b[i]=='S' && b[i+1]=='T' && b[i+2]=='A' && (b[i+3]=='0' || b[i+3]=='\0')){
      int j = i + 4;
      for (int k=j; k + 4 + 8 + 3 <= n && k < j + 64; ++k){
        if (b[k]=='G' && b[k+1]=='A' && b[k+2]=='I' && b[k+3]=='N'){
          int base = k + 4; int tail = base + 8;
          if (tail + 3 <= n && b[tail]=='E' && b[tail+1]=='S' && b[tail+2]=='T'){
            uint64_t raw = 0ULL; for (int t=0; t<8; ++t) raw |= (uint64_t)(unsigned char)b[base+t] << (8*t);
            return push_gain_filtered(ip, raw, true, "sta_gain_status");
          }
          break; // 仅处理首个 GAIN
        }
      }
    }
  }
  return false;
}

bool SplitBackendServer::push_gain_filtered(const std::string& ip, uint64_t raw, bool immediate, const char* source){
  auto now = std::chrono::steady_clock::now();
  // 更新稳定计数
  int &cnt = gain_seen_count_[ip];
  uint64_t &last = gain_last_seen_[ip];
  auto itPub = gain_last_published_.find(ip);
  auto itTs  = gain_last_pub_at_.find(ip);
  bool hasPub = (itPub != gain_last_published_.end()) && (itTs != gain_last_pub_at_.end());
  if (cnt == 0 || raw != last) { last = raw; cnt = 1; } else { cnt += 1; }

  const int requiredStable = 2;           // 至少连续两次一致才认为稳定
  const int refreshMs      = 2000;        // 周期性刷新避免 UI 长时间不更新
  bool shouldPublish = immediate;
  if (!shouldPublish) {
    if (!hasPub) {
      shouldPublish = (cnt >= requiredStable);
    } else {
      uint64_t lastPub = itPub->second;
      auto lastTs = itTs->second;
      auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTs).count();
      if (raw != lastPub && cnt >= requiredStable) shouldPublish = true;
      else if (elapsed >= refreshMs) shouldPublish = true;
    }
  }

  if (!shouldPublish) return false;
  // 记录发布点
  gain_last_published_[ip] = raw;
  gain_last_pub_at_[ip] = now;

  const uint8_t gainPosition = static_cast<uint8_t>(std::min<uint64_t>(255u, raw));
  {
    std::lock_guard<std::mutex> lk(adjust_mtx_);
    last_set_model3_[ip] = gainPosition;
    auto itTarget = pending_model3_target_.find(ip);
    if (itTarget != pending_model3_target_.end()) {
      if (itTarget->second != gainPosition) {
        sb::Logger::warn(std::string("[ADJ] GAIN reply mismatch: expected=")
          + std::to_string(static_cast<int>(itTarget->second))
          + " actual=" + std::to_string(static_cast<int>(gainPosition))
          + " IP=" + ip);
      }
      // Any fresh device reply is authoritative; release the pending target
      // even when the device reports a different value.
      pending_model3_target_.erase(itTarget);
    }
    auto itPending = adjust_start_model3_pending_.find(ip);
    if (itPending != adjust_start_model3_pending_.end() && itPending->second) {
      adjust_start_model3_[ip] = gainPosition;
      itPending->second = false;
    }
  }

  // 输出统一的日志与 UI 文本
  std::ostringstream oss;
  oss << "[GAIN] 当前二级增益=" << static_cast<int>(gainPosition) << " 原始x=" << raw << " IP=" << ip;
  if (source && *source) oss << " src=" << source;
  {
    std::string uuid6 = device_label(ip);
    if (!uuid6.empty()) oss << " UUID=" << uuid6;
  }
  std::string txt = oss.str();
  sb::Logger::info(txt);
  try{
    simple_json::Value ev = simple_json::object();
    ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
    ev["data"]["text"] = txt; push_event(ev);
  }catch(...){ }
  return true;
}
