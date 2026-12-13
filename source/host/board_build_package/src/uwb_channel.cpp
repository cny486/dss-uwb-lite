#include "../include/backend.h"
#include "logger.h"
#include <algorithm>
#include <thread>
#include <chrono>
#include <vector>
#include <map>
#include <sstream>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <atomic>

namespace {

std::vector<std::pair<std::string, SOCKET>> collect_channel_targets(
  std::mutex& map_mtx,
  std::map<std::string, SOCKET>& sensors_conns,
  std::map<std::string, SOCKET>& uwb_conns,
  const std::string& channel,
  const std::vector<std::string>* ips = nullptr
){
  std::vector<std::pair<std::string, SOCKET>> targets;
  std::lock_guard<std::mutex> lk(map_mtx);
  std::map<std::string, SOCKET>& conn_map = (channel == "uwb") ? uwb_conns : sensors_conns;
  if (!ips){
    targets.reserve(conn_map.size());
    for (auto& kv : conn_map) targets.emplace_back(kv.first, kv.second);
    return targets;
  }
  targets.reserve(ips->size());
  for (const auto& ip : *ips){
    auto it = conn_map.find(ip);
    targets.emplace_back(ip, it != conn_map.end() ? it->second : INVALID_SOCKET);
  }
  return targets;
}

bool sta_tag_matches(const char* data, int pos, char suffix){
  return data[pos] == 'S' && data[pos + 1] == 'T' && data[pos + 2] == 'A' && data[pos + 3] == suffix;
}

bool uwb_tag_matches(const char* data, int pos, char suffix){
  return data[pos] == 'U' && data[pos + 1] == 'W' && data[pos + 2] == 'B' && data[pos + 3] == suffix;
}

bool parse_sta_uwb_distance(const char* buf, int base, float* distanceOut){
  if (!buf || !distanceOut) return false;

  uint32_t dist_bits = 0;
  dist_bits |= (uint32_t)(uint8_t)buf[base + 0];
  dist_bits |= ((uint32_t)(uint8_t)buf[base + 1] << 8);
  dist_bits |= ((uint32_t)(uint8_t)buf[base + 2] << 16);
  dist_bits |= ((uint32_t)(uint8_t)buf[base + 3] << 24);

  float distance = 0.0f;
  std::memcpy(&distance, &dist_bits, sizeof(distance));
  if (distance > -1.0e6f && distance < 1.0e6f){
    *distanceOut = distance;
    return true;
  }

  uint32_t dist_old_bits = 0;
  dist_old_bits |= (uint32_t)(uint8_t)buf[base + 4];
  dist_old_bits |= ((uint32_t)(uint8_t)buf[base + 5] << 8);
  dist_old_bits |= ((uint32_t)(uint8_t)buf[base + 6] << 16);
  dist_old_bits |= ((uint32_t)(uint8_t)buf[base + 7] << 24);
  float distance_old = 0.0f;
  std::memcpy(&distance_old, &dist_old_bits, sizeof(distance_old));
  *distanceOut = distance_old;
  return true;
}

bool is_reasonable_uwb_distance(float distance){
  return std::isfinite(distance)
    && distance > 0.0f
    && distance <= 1000.0f
    && std::abs(distance + 100.0f) >= 1.0e-6f;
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

bool try_extract_uwb_measure_channel_packet(const std::vector<uint8_t>& data,
                                            uint8_t* measureChannelOut){
  if (!measureChannelOut || data.size() < 19) return false;
  if (!(data[0] == 'A' && data[1] == 'T' && data[2] == '+' && data[3] == 0x00)) return false;
  if (!(data[4] == 'U' && data[5] == 'W' && data[6] == 'B' && data[7] == 0x00)) return false;
  if (!(data[16] == 'E' && data[17] == 'A' && data[18] == 'T')) return false;

  const uint16_t commandCode = static_cast<uint16_t>(data[10])
    | (static_cast<uint16_t>(data[11]) << 8);
  if (!(commandCode == 4u || commandCode == 5u)) return false;

  *measureChannelOut = data[12];
  return true;
}

} // namespace

void SplitBackendServer::remember_recent_uwb_measure_channel(const std::string& ip, uint8_t measure_channel){
  if (ip.empty()) return;
  std::lock_guard<std::mutex> lk(map_mtx_);
  recent_uwb_measure_channels_[ip] = measure_channel;
}

uint8_t SplitBackendServer::recent_uwb_measure_channel(const std::string& ip){
  if (ip.empty()) return 0;
  std::lock_guard<std::mutex> lk(map_mtx_);
  auto it = recent_uwb_measure_channels_.find(ip);
  return it != recent_uwb_measure_channels_.end() ? it->second : 0;
}

bool SplitBackendServer::tx_send_to_device(const std::string& channel,
                                           const std::string& ip,
                                           const std::vector<uint8_t>& data,
                                           bool exact_ip){
  try{
    const std::string targetIp = (channel == "sensors" && !exact_ip)
        ? resolve_sensor_target_ip(ip, nullptr, nullptr) : ip;
    uint8_t measureChannel = 0;
    const bool shouldRememberMeasureChannel = (channel == "sensors")
      && try_extract_uwb_measure_channel_packet(data, &measureChannel);
    SOCKET targetSocket = INVALID_SOCKET;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      std::map<std::string, SOCKET>& conn_map = (channel == "uwb") ? uwb_conns_ : sensors_conns_;
      auto it = conn_map.find(targetIp);
      if (it == conn_map.end() || (!scope_id_.empty() && (channel!="sensors" || !scope_packet_locked(targetIp,data)))) return false;
      targetSocket = it->second;
    }
    const bool sent = send_all(targetSocket, data.data(), data.size());
    if (sent && shouldRememberMeasureChannel) {
      std::lock_guard<std::mutex> lk(map_mtx_);
      recent_uwb_measure_channels_[targetIp] = measureChannel;
    }
    return sent;
  }catch(const std::exception& e){ sb::Logger::exception("[tx_send_to_device]", e); return false; }
  catch(...){ sb::Logger::error("[tx_send_to_device] unknown exception"); return false; }
}

simple_json::Value SplitBackendServer::tx_broadcast_collect(const std::string& channel,
                                                            const std::vector<uint8_t>& data,
                                                            int delay_ms){
  simple_json::Value results = simple_json::array();
  try{
    auto targets = collect_channel_targets(map_mtx_, sensors_conns_, uwb_conns_, channel);
    std::vector<unsigned char> success(targets.size(), 0);
    std::atomic<size_t> nextIndex{0};
    const unsigned int hw = std::thread::hardware_concurrency();
    const size_t workerCount = std::min<size_t>(std::max<size_t>(1u, hw == 0 ? 4u : hw), std::min<size_t>(targets.size(), 16u));
    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (size_t worker = 0; worker < workerCount; ++worker) {
      workers.emplace_back([&, delay_ms]() {
        while (true) {
          const size_t index = nextIndex.fetch_add(1);
          if (index >= targets.size()) break;
          SOCKET socket = targets[index].second;
          {std::lock_guard<std::mutex> lk(map_mtx_);const auto& ip=targets[index].first;
           if(!scope_id_.empty() && (channel!="sensors" || !sensors_conns_.count(ip) || sensors_conns_.at(ip)!=socket || !scope_packet_locked(ip,data)))continue;}
          success[index] = (socket != INVALID_SOCKET && send_all(socket, data.data(), data.size())) ? 1u : 0u;
          if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
      });
    }
    for (auto& worker : workers) {
      if (worker.joinable()) worker.join();
    }
    for (size_t i = 0; i < targets.size(); ++i){
      simple_json::Value e = simple_json::object();
      e["ip"] = targets[i].first;
      e["success"] = success[i] != 0;
      results.as_array().push_back(e);
    }
  }catch(const std::exception& e){ sb::Logger::exception("[tx_broadcast_collect]", e); }
  catch(...){ sb::Logger::error("[tx_broadcast_collect] unknown exception"); }
  return results;
}

simple_json::Value SplitBackendServer::tx_send_list_collect(const std::string& channel,
                                                            const std::vector<uint8_t>& data,
                                                            const std::vector<std::string>& ips,
                                                            int delay_ms){
  simple_json::Value results = simple_json::array();
  try{
    std::vector<std::string> resolvedIps;
    resolvedIps.reserve(ips.size());
    for (const auto& ip : ips) resolvedIps.push_back(channel == "sensors" ? resolve_sensor_target_ip(ip, nullptr, nullptr) : ip);
    auto targets = collect_channel_targets(map_mtx_, sensors_conns_, uwb_conns_, channel, &resolvedIps);
    std::vector<unsigned char> success(targets.size(), 0);
    std::atomic<size_t> nextIndex{0};
    const unsigned int hw = std::thread::hardware_concurrency();
    const size_t workerCount = std::min<size_t>(std::max<size_t>(1u, hw == 0 ? 4u : hw), std::min<size_t>(targets.size(), 16u));
    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (size_t worker = 0; worker < workerCount; ++worker) {
      workers.emplace_back([&, delay_ms]() {
        while (true) {
          const size_t index = nextIndex.fetch_add(1);
          if (index >= targets.size()) break;
          SOCKET socket = targets[index].second;
          {std::lock_guard<std::mutex> lk(map_mtx_);const auto& ip=targets[index].first;
           if(!scope_id_.empty() && (channel!="sensors" || !sensors_conns_.count(ip) || sensors_conns_.at(ip)!=socket || !scope_packet_locked(ip,data)))continue;}
          success[index] = (socket != INVALID_SOCKET && send_all(socket, data.data(), data.size())) ? 1u : 0u;
          if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
      });
    }
    for (auto& worker : workers) {
      if (worker.joinable()) worker.join();
    }
    for (size_t i = 0; i < targets.size(); ++i){
      simple_json::Value e = simple_json::object();
      e["ip"] = targets[i].first;
      e["success"] = success[i] != 0;
      results.as_array().push_back(e);
    }
  }catch(const std::exception& e){ sb::Logger::exception("[tx_send_list_collect]", e); }
  catch(...){ sb::Logger::error("[tx_send_list_collect] unknown exception"); }
  return results;
}

size_t SplitBackendServer::forward_raw_to_uwb_clients(const uint8_t* data, size_t len){
  if (!data || len == 0) return 0;
  size_t success_count = 0;
  try{
    auto targets = collect_channel_targets(map_mtx_, sensors_conns_, uwb_conns_, "uwb");
    if (targets.empty()){
      std::ostringstream oss;
      oss << "[uwb-forward] no connected uwb clients, drop raw len=" << len;
      sb::Logger::warn(oss.str());
      return 0;
    }
    for (const auto& target : targets){
      if (target.second == INVALID_SOCKET){
        std::ostringstream oss;
        oss << "[uwb-forward] skip invalid uwb socket for " << target.first
            << " len=" << len;
        sb::Logger::warn(oss.str());
        continue;
      }
      if (send_all(target.second, data, len)){
        ++success_count;
      } else {
        std::ostringstream oss;
        oss << "[uwb-forward] send failed to " << target.first
            << " len=" << len;
        sb::Logger::warn(oss.str());
      }
    }
  }catch(const std::exception& e){ sb::Logger::exception("[forward_raw_to_uwb_clients]", e); }
  catch(...){ sb::Logger::error("[forward_raw_to_uwb_clients] unknown exception"); }
  return success_count;
}

bool SplitBackendServer::try_forward_sta_uwb_raw(const std::string& ip, const uint8_t* data, size_t len){
  if (!data || len < 19) return false;
  const char* buf = reinterpret_cast<const char*>(data);
  const int n = static_cast<int>(len);
  bool forwarded = false;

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

  auto build_forward_frame = [&](int base, int* tailOut, float* distanceOut,
                                 uint32_t* selfAddrOut, uint32_t* targetAddrOut,
                                 uint8_t* measureChannelOut,
                                 std::vector<uint8_t>* frameOut)->bool {
    if (!tailOut || !distanceOut || !selfAddrOut || !targetAddrOut || !measureChannelOut || !frameOut) return false;

    *measureChannelOut = 0;

    if (base + 11 <= n) {
      int tail11 = base + 11;
      if (tail11 < n && buf[tail11] == ' ') ++tail11;
      if (tail11 + 3 <= n && buf[tail11] == 'E' && buf[tail11 + 1] == 'S' && buf[tail11 + 2] == 'T') {
        uint32_t dist_bits = 0;
        dist_bits |= (uint32_t)(uint8_t)buf[base + 0];
        dist_bits |= ((uint32_t)(uint8_t)buf[base + 1] << 8);
        dist_bits |= ((uint32_t)(uint8_t)buf[base + 2] << 16);
        dist_bits |= ((uint32_t)(uint8_t)buf[base + 3] << 24);
        float distance = 0.0f;
        std::memcpy(&distance, &dist_bits, sizeof(distance));
        const uint32_t targetAddr = (uint32_t)(uint8_t)buf[base + 4]
          | ((uint32_t)(uint8_t)buf[base + 5] << 8)
          | ((uint32_t)(uint8_t)buf[base + 6] << 16);
        const uint32_t selfAddr = (uint32_t)(uint8_t)buf[base + 7]
          | ((uint32_t)(uint8_t)buf[base + 8] << 8)
          | ((uint32_t)(uint8_t)buf[base + 9] << 16);

        *tailOut = tail11;
        *distanceOut = distance;
        *selfAddrOut = selfAddr;
        *targetAddrOut = targetAddr;
        *measureChannelOut = static_cast<uint8_t>(buf[base + 10]);
      } else {
        goto parse_para10_or_legacy;
      }
    } else {
parse_para10_or_legacy:

    if (base + 10 <= n) {
      int tail10 = base + 10;
      if (tail10 < n && buf[tail10] == ' ') ++tail10;
      if (tail10 + 3 <= n && buf[tail10] == 'E' && buf[tail10 + 1] == 'S' && buf[tail10 + 2] == 'T') {
        uint32_t dist_bits = 0;
        dist_bits |= (uint32_t)(uint8_t)buf[base + 0];
        dist_bits |= ((uint32_t)(uint8_t)buf[base + 1] << 8);
        dist_bits |= ((uint32_t)(uint8_t)buf[base + 2] << 16);
        dist_bits |= ((uint32_t)(uint8_t)buf[base + 3] << 24);
        float distance = 0.0f;
        std::memcpy(&distance, &dist_bits, sizeof(distance));
        const uint32_t targetAddr = (uint32_t)(uint8_t)buf[base + 4]
          | ((uint32_t)(uint8_t)buf[base + 5] << 8)
          | ((uint32_t)(uint8_t)buf[base + 6] << 16);
        const uint32_t selfAddr = (uint32_t)(uint8_t)buf[base + 7]
          | ((uint32_t)(uint8_t)buf[base + 8] << 8)
          | ((uint32_t)(uint8_t)buf[base + 9] << 16);

        *tailOut = tail10;
        *distanceOut = distance;
        *selfAddrOut = selfAddr;
        *targetAddrOut = targetAddr;
        *measureChannelOut = recent_uwb_measure_channel(ip);
      } else {
        goto parse_legacy;
      }
    } else {
parse_legacy:
      if (base + 8 > n) return false;
      int tail8 = base + 8;
      if (tail8 < n && buf[tail8] == ' ') ++tail8;
      if (!(tail8 + 3 <= n && buf[tail8] == 'E' && buf[tail8 + 1] == 'S' && buf[tail8 + 2] == 'T')) return false;

      uint32_t dist_bits = 0;
      dist_bits |= (uint32_t)(uint8_t)buf[base + 0];
      dist_bits |= ((uint32_t)(uint8_t)buf[base + 1] << 8);
      dist_bits |= ((uint32_t)(uint8_t)buf[base + 2] << 16);
      dist_bits |= ((uint32_t)(uint8_t)buf[base + 3] << 24);
      float distance = 0.0f;
      std::memcpy(&distance, &dist_bits, sizeof(distance));

      uint32_t targetAddr = (uint32_t)(uint8_t)buf[base + 4] | ((uint32_t)(uint8_t)buf[base + 5] << 8);
      uint32_t selfAddr = (uint32_t)(uint8_t)buf[base + 6] | ((uint32_t)(uint8_t)buf[base + 7] << 8);
      if (!(distance > -1.0e6f && distance < 1.0e6f)) {
        selfAddr = (uint32_t)(uint8_t)buf[base + 0] | ((uint32_t)(uint8_t)buf[base + 1] << 8);
        targetAddr = (uint32_t)(uint8_t)buf[base + 2] | ((uint32_t)(uint8_t)buf[base + 3] << 8);
        uint32_t dist_old_bits = 0;
        dist_old_bits |= (uint32_t)(uint8_t)buf[base + 4];
        dist_old_bits |= ((uint32_t)(uint8_t)buf[base + 5] << 8);
        dist_old_bits |= ((uint32_t)(uint8_t)buf[base + 6] << 16);
        dist_old_bits |= ((uint32_t)(uint8_t)buf[base + 7] << 24);
        std::memcpy(&distance, &dist_old_bits, sizeof(distance));
      }

      *tailOut = tail8;
      *distanceOut = distance;
      *selfAddrOut = expand_addr24(selfAddr, ip);
      *targetAddrOut = expand_addr24(targetAddr, std::string());
      *measureChannelOut = recent_uwb_measure_channel(ip);
    }
    }

    frameOut->assign(22, 0);
    (*frameOut)[0] = 'S'; (*frameOut)[1] = 'T'; (*frameOut)[2] = 'A'; (*frameOut)[3] = 0x00;
    (*frameOut)[4] = 'U'; (*frameOut)[5] = 'W'; (*frameOut)[6] = 'B'; (*frameOut)[7] = 0x00;

    uint32_t dist_bits = 0;
    std::memcpy(&dist_bits, distanceOut, sizeof(dist_bits));
    (*frameOut)[8]  = static_cast<uint8_t>(dist_bits & 0xFFu);
    (*frameOut)[9]  = static_cast<uint8_t>((dist_bits >> 8) & 0xFFu);
    (*frameOut)[10] = static_cast<uint8_t>((dist_bits >> 16) & 0xFFu);
    (*frameOut)[11] = static_cast<uint8_t>((dist_bits >> 24) & 0xFFu);
    (*frameOut)[12] = static_cast<uint8_t>(*targetAddrOut & 0xFFu);
    (*frameOut)[13] = static_cast<uint8_t>((*targetAddrOut >> 8) & 0xFFu);
    (*frameOut)[14] = static_cast<uint8_t>((*targetAddrOut >> 16) & 0xFFu);
    (*frameOut)[15] = static_cast<uint8_t>(*selfAddrOut & 0xFFu);
    (*frameOut)[16] = static_cast<uint8_t>((*selfAddrOut >> 8) & 0xFFu);
    (*frameOut)[17] = static_cast<uint8_t>((*selfAddrOut >> 16) & 0xFFu);
    (*frameOut)[18] = *measureChannelOut;
    (*frameOut)[19] = 'E'; (*frameOut)[20] = 'S'; (*frameOut)[21] = 'T';
    return true;
  };

  for (int i = 0; i + 4 + 4 + 8 + 3 <= n; ++i){
    if (!(sta_tag_matches(buf, i, '\0') || sta_tag_matches(buf, i, '0'))) continue;
    int j = i + 4;
    if (j < n && buf[j] == ' ') ++j;
    if (!(uwb_tag_matches(buf, j, '\0') || uwb_tag_matches(buf, j, '0'))) continue;
    int base = j + 4;
    if (base < n && buf[base] == ' ') ++base;
    float distance = 0.0f;
    uint32_t selfAddr = 0;
    uint32_t targetAddr = 0;
    uint8_t measureChannel = 0;
    int tail = 0;
    std::vector<uint8_t> normalizedFrame;
    if (!build_forward_frame(base, &tail, &distance, &selfAddr, &targetAddr, &measureChannel, &normalizedFrame)) continue;

    if (!is_reasonable_uwb_distance(distance)){
      std::ostringstream oss;
      oss << "[uwb-forward] drop invalid STA/UWB raw from " << device_label(ip)
          << " len=" << normalizedFrame.size()
        << " reason=abnormal_distance distance=" << distance;
      sb::Logger::warn(oss.str());
      forwarded = true;
      i = tail + 2;
      continue;
    }

    const size_t frame_len = normalizedFrame.size();
    const size_t sent_count = forward_raw_to_uwb_clients(normalizedFrame.data(), frame_len);
    std::ostringstream oss;
    if (sent_count > 0){
      oss << "[uwb-forward] forwarded STA/UWB raw from " << device_label(ip)
          << " len=" << frame_len
          << " channel=" << static_cast<unsigned int>(measureChannel)
          << " success_targets=" << sent_count;
      sb::Logger::info(oss.str());
    } else {
      oss << "[uwb-forward] matched STA/UWB raw from " << device_label(ip)
          << " len=" << frame_len
          << " channel=" << static_cast<unsigned int>(measureChannel)
          << " but sent to 0 uwb clients";
      sb::Logger::warn(oss.str());
    }
    forwarded = true;
    i = tail + 2;
  }
  return forwarded;
}
