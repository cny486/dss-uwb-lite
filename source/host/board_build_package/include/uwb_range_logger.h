#pragma once

#include <atomic>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>

class UwbRangeLogger {
public:
  bool init(const std::string& dir = {});
  bool is_open() const;
  void set_enabled(bool enabled);
  bool enabled() const;

  void write_range(uint32_t target_addr, uint32_t self_addr,
                   double distance_meters, uint8_t channel,
                   bool calibration_mode);
  void write_line(const std::string& text);

private:
  std::string timestamp_now() const;

  mutable std::mutex mtx_;
  std::atomic_bool enabled_{true};
  std::ofstream stream_;
  std::string dir_;
};
