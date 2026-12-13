#include "uwb_range_logger.h"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <ctime>

bool UwbRangeLogger::init(const std::string& dir) {
  std::lock_guard<std::mutex> lock(mtx_);
  dir_ = dir.empty() ? "logs/uwb_range" : dir;
  std::error_code ec;
  std::filesystem::create_directories(dir_, ec);
  if (ec) return false;

  const auto now = std::chrono::system_clock::now();
  const std::time_t time = std::chrono::system_clock::to_time_t(now);
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &time);
#else
  localtime_r(&time, &local);
#endif
  std::ostringstream name;
  name << std::put_time(&local, "range-%Y%m%d-%H%M%S") << ".log";
  stream_.open(std::filesystem::path(dir_) / name.str(), std::ios::out | std::ios::app);
  return stream_.is_open();
}

bool UwbRangeLogger::is_open() const {
  std::lock_guard<std::mutex> lock(mtx_);
  return stream_.is_open();
}

void UwbRangeLogger::set_enabled(bool enabled) {
  enabled_.store(enabled);
}

bool UwbRangeLogger::enabled() const {
  return enabled_.load();
}

std::string UwbRangeLogger::timestamp_now() const {
  using namespace std::chrono;
  const auto now = system_clock::now();
  const auto milliseconds = duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
  const std::time_t time = system_clock::to_time_t(now);
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &time);
#else
  localtime_r(&time, &local);
#endif
  std::ostringstream out;
  out << std::put_time(&local, "%Y-%m-%d %H:%M:%S")
      << '.' << std::setw(3) << std::setfill('0') << milliseconds.count();
  return out.str();
}

void UwbRangeLogger::write_line(const std::string& text) {
  std::lock_guard<std::mutex> lock(mtx_);
  if (!stream_.is_open() || text.find('\n') != std::string::npos || text.find('\r') != std::string::npos) return;
  stream_ << timestamp_now() << "  " << text << '\n';
  stream_.flush();
}

void UwbRangeLogger::write_range(uint32_t target_addr, uint32_t self_addr,
                                 double distance_meters, uint8_t channel,
                                 bool calibration_mode) {
  if (!enabled_.load()) return;
  if (!std::isfinite(distance_meters)) return;
  std::ostringstream text;
  text << u8"\u6536\u5230\u6d4b\u8ddd: 0x" << std::uppercase << std::hex
       << std::setw(6) << std::setfill('0') << (target_addr & 0xFFFFFFu)
       << " -> 0x" << std::setw(6) << std::setfill('0') << (self_addr & 0xFFFFFFu)
       << std::dec << ", " << std::fixed << std::setprecision(3) << distance_meters
       << " m, " << u8"\u901a\u9053" << static_cast<unsigned int>(channel);
  write_line(text.str());
}
