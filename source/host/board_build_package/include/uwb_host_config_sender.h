#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "simple_json.h"

namespace uwb_host_config {

struct StationConfig {
  uint8_t station_id{0};
  std::string uuid6;
  float x{0.0f};
  float y{0.0f};
};

struct CommandSendResult {
  StationConfig config;
  std::vector<uint8_t> command;
};

std::string normalize_uuid6(const std::string& src);
std::vector<uint8_t> build_station_command(const StationConfig& config, std::string* error = nullptr);
bool build_station_commands(const std::vector<StationConfig>& configs,
                            std::vector<CommandSendResult>* resultsOut,
                            std::string* error = nullptr);
simple_json::Value commands_to_json(const std::vector<CommandSendResult>& results);

} // namespace uwb_host_config