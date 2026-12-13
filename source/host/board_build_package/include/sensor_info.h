#pragma once
#include <string>
#include <chrono>
#include <cctype>
#include <cstdint>
#include "uuid_proto.h"

namespace sensor_info_detail {

inline std::string extract_uuid_suffix6_from_full_hex(const std::string& fullHex) {
  if (fullHex.empty()) return std::string();

  const std::string displayText = uuidproto::decode_display_text(fullHex);
  if (!displayText.empty()) {
    const std::string displaySuffix = uuidproto::extract_suffix6_from_display_text(displayText);
    if (!displaySuffix.empty()) return displaySuffix;
  }

  if (fullHex.size() >= 6) return fullHex.substr(fullHex.size() - 6);
  return fullHex;
}

}

// 传感器信息：负责维护 IP、完整UUID、以及常用的后6位标签
class SensorInfo {
public:
  struct RuntimeStatus {
    bool hasStatus = false;
    std::string timeText;
    int isSampling = -1;
    int isNtp = -1;
    int isPps = -1;
    int isUploading = -1;
    int isWritingSdcard = -1;
    int gain = -1;
    int ads1220PgaGain = -1;
    int tpl0401GainWiper = -1;
    int tpl1401GainPosition = -1;
    int tpl0401OffsetWiper = -1;
    int tpl1401OffsetPosition = -1;
    int64_t batteryMv = -1;
    uint64_t sdcardFreeBytes = 0;
    int64_t startupTimeUs = -1;
    int64_t lastPpsTimeUs = -1;
    bool hasStateWord = false;
    uint32_t stateWord = 0;
    std::string phase;
    std::string acquisition;
    std::string network;
    std::string timeSync;
    std::string storage;
    std::string ota;
    std::string power;
    std::string uwb;
    bool outputSd = false;
    bool outputTcp = false;
    bool faultAdc = false;
    bool faultSd = false;
    bool faultUwb = false;
    bool faultOta = false;
    // STS3: 168-byte legacy, 172-byte sample rate, 176-byte GPS,
    // 180-byte time-source/RMT, 184-byte broadcast and 188-byte IR wakeup state.
    // The legacy fields above remain the
    // common view used by existing UI/automation code; these fields preserve
    // the richer protocol data and its per-group validity.
    std::string protocol;
    uint32_t requestId = 0;
    uint32_t validMask = 0;
    std::string firmwareVersion;
    int lastSyncSource = -1;
    int sleepPhase = -1;
    int sleepTimerActive = -1;
    int64_t lastSyncTimeUs = -1;
    int64_t snapshotMonoUs = -1;
    uint32_t sleepAfterS = 0;
    uint32_t wakeupAfterS = 0;
    uint32_t sleepRemainingS = 0;
    int64_t timerTriggerAtUs = -1;
    int64_t timerCreatedAtUs = -1;
    uint32_t nvsSleepAfterS = 0;
    uint32_t nvsWakeupAfterS = 0;
    uint64_t sdTotalBytes = 0;
    uint64_t sdUsedBytes = 0;
    uint32_t sampleRateHz = 0;
    int gpsState = -1;
    int gpsReason = -1;
    int gpsFlags = 0;
    std::string gpsStateName;
    std::string gpsReasonName;
    int timeSourceMask = -1;
    int rmtState = -1;
    std::string rmtStateName;
    int uwbTimeBroadcastEnabled = -1;
    int uwbTimeBroadcastActive = -1;
    int irWakeupEnabled = -1;
    std::chrono::system_clock::time_point updatedAt{};
  };

  explicit SensorInfo(const std::string& ip = ""): ip_(ip) {}

  void setIp(const std::string& ip){ ip_ = ip; }
  const std::string& ip() const { return ip_; }

  void clearUuid(){ uuid_full_hex_.clear(); uuid_suffix6_.clear(); }

  void setUuidHex(const std::string& fullHex){
    uuid_full_hex_ = fullHex;
    uuid_suffix6_ = sensor_info_detail::extract_uuid_suffix6_from_full_hex(fullHex);
    uuid_auto_retry_exhausted_ = false;
  }

  bool hasUuid() const { return !uuid_full_hex_.empty(); }
  const std::string& uuidFull() const { return uuid_full_hex_; }
  std::string uuidSuffix(size_t n = 6) const {
    if (uuid_suffix6_.empty()) return std::string();
    if (n >= uuid_suffix6_.size()) return uuid_suffix6_;
    return uuid_suffix6_.substr(uuid_suffix6_.size()-n);
  }
  // 标签：优先返回后6位，否则返回IP
  std::string label() const { return uuidSuffix(6).empty()? ip_ : uuid_suffix6_; }

private:
  std::string ip_;
  std::string uuid_full_hex_;
  std::string uuid_suffix6_;
  // metrics
  std::chrono::system_clock::time_point connected_at_{};
  std::chrono::system_clock::time_point last_rx_at_{};
  uint64_t total_rx_bytes_ = 0;
  uint64_t dat_frames_ = 0;
  bool     ntp_ok_ = false; // 是否已完成一次 NTP 成功握手（当前连接会话）
  bool     ntp_requested_ = false; // 当前连接会话是否已经触发过自动 NTP 调度
  bool     dat_format_notified_ = false;
  std::string dat_format_name_;
  int64_t  battery_mv_ = -1;
  std::chrono::system_clock::time_point battery_updated_at_{};
  RuntimeStatus runtime_status_;
  bool uuid_auto_retry_exhausted_ = false;
  bool ntp_auto_retry_exhausted_ = false;

public:
  void markConnectedNow(){ connected_at_ = std::chrono::system_clock::now(); last_rx_at_ = connected_at_; total_rx_bytes_ = 0; dat_frames_ = 0; ntp_ok_ = false; ntp_requested_ = false; uuid_auto_retry_exhausted_ = false; ntp_auto_retry_exhausted_ = false; dat_format_notified_ = false; dat_format_name_.clear(); battery_mv_ = -1; battery_updated_at_ = {}; runtime_status_ = RuntimeStatus{}; }
  void addRxBytes(uint64_t n){ total_rx_bytes_ += n; last_rx_at_ = std::chrono::system_clock::now(); }
  void incDatFrame(){ ++dat_frames_; }
  uint64_t rxBytes() const { return total_rx_bytes_; }
  uint64_t datFrames() const { return dat_frames_; }
  std::chrono::system_clock::time_point connectedAt() const { return connected_at_; }
  std::chrono::system_clock::time_point lastRxAt() const { return last_rx_at_; }
  double secondsSinceLastRx() const {
    if (last_rx_at_.time_since_epoch().count()==0) return 0.0;
    auto now = std::chrono::system_clock::now();
    return std::chrono::duration<double>(now - last_rx_at_).count();
  }
  double connectedSeconds() const {
    if (connected_at_.time_since_epoch().count()==0) return 0.0;
    auto now = std::chrono::system_clock::now();
    return std::chrono::duration<double>(now - connected_at_).count();
  }

  // NTP 状态（由外部在适当的锁保护下读写）
public:
  void setNtpOk(bool ok){ ntp_ok_ = ok; }
  bool ntpOk() const { return ntp_ok_; }
  void setNtpRequested(bool requested){ ntp_requested_ = requested; }
  bool ntpRequested() const { return ntp_requested_; }
  void markUuidAutoRetryExhausted(){ uuid_auto_retry_exhausted_ = true; }
  bool uuidAutoRetryExhausted() const { return uuid_auto_retry_exhausted_; }
  void markNtpAutoRetryExhausted(){ ntp_auto_retry_exhausted_ = true; ntp_requested_ = false; }
  bool ntpAutoRetryExhausted() const { return ntp_auto_retry_exhausted_; }
  bool datFormatNotified() const { return dat_format_notified_; }
  const std::string& datFormatName() const { return dat_format_name_; }
  void setDatFormatName(const std::string& name){ dat_format_notified_ = true; dat_format_name_ = name; }
  void setBatteryMv(int64_t mv){ battery_mv_ = mv; battery_updated_at_ = std::chrono::system_clock::now(); if (runtime_status_.hasStatus && mv >= 0) runtime_status_.batteryMv = mv; }
  int64_t batteryMv() const { return battery_mv_; }
  bool hasBatteryMv() const { return battery_mv_ >= 0; }
  std::chrono::system_clock::time_point batteryUpdatedAt() const { return battery_updated_at_; }
  void updateRuntimeStatus(const RuntimeStatus& status){ runtime_status_ = status; runtime_status_.hasStatus = true; if (runtime_status_.updatedAt.time_since_epoch().count() == 0) runtime_status_.updatedAt = std::chrono::system_clock::now(); if (runtime_status_.batteryMv >= 0) { battery_mv_ = runtime_status_.batteryMv; battery_updated_at_ = runtime_status_.updatedAt; } }
  const RuntimeStatus& runtimeStatus() const { return runtime_status_; }
  bool hasRuntimeStatus() const { return runtime_status_.hasStatus; }
};
