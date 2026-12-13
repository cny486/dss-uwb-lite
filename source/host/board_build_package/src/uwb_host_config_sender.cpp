#include "uwb_host_config_sender.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <sstream>

namespace uwb_host_config {

namespace {

void set_error(std::string* error, const std::string& message) {
  if (error) *error = message;
}

std::string bytes_to_hex(const std::vector<uint8_t>& bytes) {
  std::ostringstream oss;
  oss.setf(std::ios::uppercase);
  oss.fill('0');
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (i != 0) oss << ' ';
    oss.width(2);
    oss << std::hex << static_cast<int>(bytes[i]);
  }
  return oss.str();
}

void append_float_le(std::vector<uint8_t>& out, float value) {
  uint32_t raw = 0;
  static_assert(sizeof(float) == sizeof(uint32_t), "float size mismatch");
  std::memcpy(&raw, &value, sizeof(float));
  out.push_back(static_cast<uint8_t>(raw & 0xFFu));
  out.push_back(static_cast<uint8_t>((raw >> 8) & 0xFFu));
  out.push_back(static_cast<uint8_t>((raw >> 16) & 0xFFu));
  out.push_back(static_cast<uint8_t>((raw >> 24) & 0xFFu));
}

} // namespace

std::string normalize_uuid6(const std::string& src) {
  std::string out;
  out.reserve(src.size());
  for (unsigned char ch : src) {
    if (ch >= '0' && ch <= '9') out.push_back(static_cast<char>(ch));
    else if (ch >= 'a' && ch <= 'f') out.push_back(static_cast<char>(ch - 'a' + 'A'));
    else if (ch >= 'A' && ch <= 'F') out.push_back(static_cast<char>(ch));
  }
  if (out.size() > 6) out = out.substr(out.size() - 6);
  return out;
}

std::vector<uint8_t> build_station_command(const StationConfig& config, std::string* error) {
  const std::string uuid6 = normalize_uuid6(config.uuid6);
  if (uuid6.size() != 6) {
    set_error(error, "UUID must be 6 hex chars");
    return {};
  }

  char* end = nullptr;
  const auto parse_byte = [&](size_t off) -> uint8_t {
    return static_cast<uint8_t>(std::strtoul(uuid6.substr(off, 2).c_str(), &end, 16));
  };
  const uint8_t u0 = parse_byte(0);
  const uint8_t u1 = parse_byte(2);
  const uint8_t u2 = parse_byte(4);

  std::vector<uint8_t> out;
  out.reserve(23);
  out.push_back('S');
  out.push_back('T');
  out.push_back('A');
  out.push_back(0x00);
  out.push_back('U');
  out.push_back('W');
  out.push_back('B');
  out.push_back(0x01);
  out.push_back(config.station_id);
  out.push_back(u0);
  out.push_back(u1);
  out.push_back(u2);
  append_float_le(out, config.x);
  append_float_le(out, config.y);
  out.push_back('E');
  out.push_back('A');
  out.push_back('T');
  return out;
}

bool build_station_commands(const std::vector<StationConfig>& configs,
                            std::vector<CommandSendResult>* resultsOut,
                            std::string* error) {
  std::vector<CommandSendResult> results;
  results.reserve(configs.size());
  for (const auto& config : configs) {
    std::string oneError;
    auto cmd = build_station_command(config, &oneError);
    if (cmd.empty()) {
      set_error(error, "station " + std::to_string(static_cast<int>(config.station_id)) + ": " + oneError);
      return false;
    }
    CommandSendResult item;
    item.config = config;
    item.command = std::move(cmd);
    results.push_back(std::move(item));
  }

  if (resultsOut) *resultsOut = std::move(results);
  return true;
}

simple_json::Value commands_to_json(const std::vector<CommandSendResult>& results) {
  simple_json::Value arr = simple_json::array();
  for (const auto& result : results) {
    simple_json::Value item = simple_json::object();
    item["station_id"] = static_cast<int>(result.config.station_id);
    item["uuid6"] = normalize_uuid6(result.config.uuid6);
    item["x"] = static_cast<double>(result.config.x);
    item["y"] = static_cast<double>(result.config.y);
    item["hex"] = bytes_to_hex(result.command);
    arr.as_array().push_back(item);
  }
  return arr;
}

} // namespace uwb_host_config