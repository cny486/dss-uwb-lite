#include "../include/backend.h"
#include "logger.h"
#include <vector>
#include <map>
#include <sstream>
#include <iomanip>
#include "uuid_proto.h"
#include <cctype>
#include <thread>
#include <chrono>
#include <algorithm>
#include <sstream>
#include <filesystem>
#include <fstream>
#include <ctime>
#include <ctime>
#include <climits>
#include <cstring>
#include <cmath>
#include "../include/cmd_error.h"
#include "base64.h"

namespace {

static std::string normalize_uuid_hex_for_transport(std::string value) {
  std::string out;
  out.reserve(value.size());
  for (unsigned char ch : value) {
    if (std::isxdigit(ch)) out.push_back(static_cast<char>(std::toupper(ch)));
  }
  return out;
}

// SD upload only: keep the socket/parser path unchanged, but avoid forcing a
// filesystem flush and a disk-space syscall for every one-second DAT frame.
constexpr uint64_t kSdFastFlushBytes = 256u * 1024u;
constexpr auto kSdFastFlushInterval = std::chrono::seconds(2);
constexpr uint64_t kSdFastSpaceCheckBytes = 4u * 1024u * 1024u;
constexpr auto kSdFastSpaceCheckInterval = std::chrono::seconds(5);
constexpr auto kSdFastStatsInterval = std::chrono::milliseconds(500);
constexpr uint32_t kSdManifestPacketSize = 15u * 1024u;
constexpr uint8_t kSdWaitRoundResultState = 3u;

static uint32_t sd_manifest_crc(uint32_t transfer_id,
                                uint32_t packet_size,
                                uint32_t packet_count,
                                uint64_t total_bytes) {
  std::vector<uint8_t> manifest;
  manifest.reserve(20u);
  sdproto::append_be_u32(&manifest, transfer_id);
  sdproto::append_be_u32(&manifest, packet_size);
  sdproto::append_be_u32(&manifest, packet_count);
  sdproto::append_be_u64(&manifest, total_bytes);
  return sdproto::crc32(manifest.data(), manifest.size());
}

static bool sd_manifest_bit(const std::vector<uint8_t>& bitmap, uint32_t index) {
  const size_t byte = static_cast<size_t>(index / 8u);
  return byte < bitmap.size() && (bitmap[byte] & static_cast<uint8_t>(1u << (index % 8u))) != 0;
}

static std::string sd_path_state_for_transport_log(const std::string& path){
  if (path.empty()) return "path=<empty> exists=0";
  std::error_code ec;
  const std::filesystem::path file(path);
  const bool exists = std::filesystem::exists(file, ec);
  if (ec) return "path=" + path + " exists=? stat_error=" + ec.message();
  if (!exists) return "path=" + path + " exists=0";
  const uintmax_t size = std::filesystem::is_regular_file(file, ec)
      ? std::filesystem::file_size(file, ec) : 0u;
  if (ec) return "path=" + path + " exists=1 size=? stat_error=" + ec.message();
  return "path=" + path + " exists=1 size=" + std::to_string(size);
}

static void sd_manifest_set_bit(std::vector<uint8_t>* bitmap, uint32_t index) {
  if (!bitmap) return;
  const size_t byte = static_cast<size_t>(index / 8u);
  if (byte < bitmap->size()) (*bitmap)[byte] |= static_cast<uint8_t>(1u << (index % 8u));
}

static std::string sd_manifest_ymd() {
  std::time_t now = std::time(nullptr);
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &now);
#else
  localtime_r(&now, &tm);
#endif
  char value[16]{};
  std::strftime(value, sizeof(value), "%Y%m%d", &tm);
  return value;
}

static bool sd_manifest_crc_file(const std::string& path, uint64_t total_bytes, uint32_t* crc_out) {
  if (!crc_out) return false;
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) return false;
  uint32_t state = sdproto::crc32_begin();
  std::vector<uint8_t> buffer(256u * 1024u);
  uint64_t remaining = total_bytes;
  while (remaining > 0) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, buffer.size()));
    input.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(want));
    const std::streamsize got = input.gcount();
    if (got != static_cast<std::streamsize>(want)) return false;
    sdproto::crc32_update(&state, buffer.data(), static_cast<size_t>(got));
    remaining -= static_cast<uint64_t>(got);
  }
  *crc_out = sdproto::crc32_finish(state);
  return true;
}

static std::vector<uint8_t> sd_manifest_error_payload(uint32_t code, uint32_t related, const std::string& detail) {
  std::vector<uint8_t> payload;
  sdproto::append_be_u32(&payload, code);
  sdproto::append_be_u32(&payload, related);
  payload.insert(payload.end(), detail.begin(), detail.end());
  return payload;
}

} // namespace

bool SplitBackendServer::replay_sd_manifest_file(const std::string& ip, const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) return false;
  std::vector<uint8_t> work;
  std::vector<uint8_t> chunk(256u * 1024u);
  bool handled = false;
  for (;;) {
    input.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
    const std::streamsize got = input.gcount();
    if (got > 0) work.insert(work.end(), chunk.begin(), chunk.begin() + got);
    bool progress = true;
    while (progress) {
      progress = false;
      size_t head = std::string::npos;
      for (size_t i = 0; i + 2 < work.size(); ++i) {
        if (work[i] == 'D' && work[i + 1] == 'A' && work[i + 2] == 'T') { head = i; break; }
      }
      if (head == std::string::npos) {
        if (work.size() > 2) work.erase(work.begin(), work.end() - 2);
        break;
      }
      if (head > 0) work.erase(work.begin(), work.begin() + static_cast<std::ptrdiff_t>(head));
      if (work.size() < 59u) break;
      const uint32_t size1 = static_cast<uint32_t>(work[35])
          | (static_cast<uint32_t>(work[36]) << 8)
          | (static_cast<uint32_t>(work[37]) << 16)
          | (static_cast<uint32_t>(work[38]) << 24);
      uint32_t size2 = 0;
      if (work.size() >= 80u) {
        size2 = static_cast<uint32_t>(work[36])
            | (static_cast<uint32_t>(work[37]) << 8)
            | (static_cast<uint32_t>(work[38]) << 16)
            | (static_cast<uint32_t>(work[39]) << 24);
      }
      uint32_t total = 0;
      if (size2 >= 80u && size2 <= 4u * 1024u * 1024u
          && size2 <= work.size() && work[size2 - 3] == 'E'
          && ((work[size2 - 2] == 'S' && work[size2 - 1] == 'T')
              || (work[size2 - 2] == 'O' && work[size2 - 1] == 'F')))
        total = size2;
      else if (size1 >= 59u && size1 <= 4u * 1024u * 1024u) total = size1;
      if (total == 0) {
        work.erase(work.begin());
        progress = true;
        continue;
      }
      if (work.size() < total) break;
      std::vector<uint8_t> frame(work.begin(), work.begin() + static_cast<std::ptrdiff_t>(total));
      work.erase(work.begin(), work.begin() + static_cast<std::ptrdiff_t>(total));
      const DatFrameLayout layout = inspect_dat_frame(frame);
      if (layout.valid) {
        handled = true;
        // The manifest contains historical DAT frames.  Keep parsing and
        // publishing them, but do not compare their recording timestamps to
        // the current wall clock as if they were live sensor packets.
        if (layout.float_num == 0x18) try_handle_dat24_frame(ip, frame, false);
        else try_handle_dat18_frame(ip, frame, false);
      }
      progress = true;
    }
    if (got <= 0) break;
  }
  return handled;
}

namespace {

size_t find_bytes(const SlidingByteBuffer& buf, size_t start, const char* token, size_t token_len){
  if (token_len == 0 || start >= buf.size()) return std::string::npos;
  auto it = std::search(buf.active_begin() + (std::ptrdiff_t)start, buf.active_end(), token, token + token_len);
  return it == buf.active_end() ? std::string::npos : (size_t)std::distance(buf.active_begin(), it);
}

enum class SdUploadConfirmSignal {
  None,
  Start,
  Finish
};

static bool is_sd_confirm_tail(const unsigned char* p, size_t tailOffset, size_t totalLen){
  if (!p || tailOffset + 3 > totalLen) return false;
  const bool eatTail = (p[tailOffset] == 'E' && p[tailOffset + 1] == 'A' && p[tailOffset + 2] == 'T');
  const bool estTail = (p[tailOffset] == 'E' && p[tailOffset + 1] == 'S' && p[tailOffset + 2] == 'T');
  return eatTail || estTail;
}

static SdUploadConfirmSignal decode_sd_file_confirm_signal(const unsigned char* param8){
  if (!param8) return SdUploadConfirmSignal::None;

  bool allZero = true;
  bool legacyPacked = true;
  uint64_t leValue = 0;
  uint64_t beValue = 0;
  for (int i = 0; i < 8; ++i) {
    const uint8_t v = param8[i];
    if (v != 0x00) allZero = false;
    if (i < 7 && v != 0xFF) legacyPacked = false;
    leValue |= (static_cast<uint64_t>(v) << (8 * i));
    beValue = (beValue << 8) | static_cast<uint64_t>(v);
  }

  if (legacyPacked && param8[7] == 0x1F) return SdUploadConfirmSignal::Start;
  if (leValue == 0x1FFFu || beValue == 0x1FFFu) return SdUploadConfirmSignal::Start;
  if (leValue == 1u || beValue == 1u || (param8[0] == 0x01 && !allZero && leValue <= 0xFFu)) return SdUploadConfirmSignal::Start;
  if (allZero || leValue == 0u || beValue == 0u) return SdUploadConfirmSignal::Finish;
  return SdUploadConfirmSignal::None;
}

static bool match_sd_cmd_confirm_frame(const char* buf, int len, size_t offset, int& staDigit){
  if (!buf || offset + 7 > static_cast<size_t>(len)) return false;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(buf) + offset;
  if (p[0] != 'A' || p[1] != 'T' || p[2] != '+') return false;

  const size_t totalLen = static_cast<size_t>(len) - offset;
  size_t searchStart = 3;
  if (searchStart < totalLen && p[searchStart] == 0x00) ++searchStart;
  const size_t searchEnd = std::min(totalLen, searchStart + 16);
  for (size_t staOffset = searchStart; staOffset + 3 < searchEnd; ++staOffset) {
    if (p[staOffset] != 'S' || p[staOffset + 1] != 'T' || p[staOffset + 2] != 'A') continue;
    if (p[staOffset + 3] != '0' && p[staOffset + 3] != '1') continue;
    const size_t tailSearchBegin = staOffset + 4;
    const size_t tailSearchEnd = std::min(totalLen, tailSearchBegin + 16);
    for (size_t tailOffset = tailSearchBegin; tailOffset + 2 < tailSearchEnd; ++tailOffset) {
      if (!is_sd_confirm_tail(p, tailOffset, totalLen)) continue;
      staDigit = p[staOffset + 3] - '0';
      return true;
    }
  }
  return false;
}

static bool match_sd_file_confirm_frame(const char* buf, int len, size_t offset, SdUploadConfirmSignal& signal){
  signal = SdUploadConfirmSignal::None;
  if (!buf || offset + 12 > static_cast<size_t>(len)) return false;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(buf) + offset;
  const size_t totalLen = static_cast<size_t>(len) - offset;
  size_t pos = 0;
  bool hasConfirmHeader = false;

  if (totalLen >= 3 && p[0] == 'A' && p[1] == 'T' && p[2] == '+') {
    hasConfirmHeader = true;
    pos = 3;
    if (pos < totalLen && p[pos] == 0x00) ++pos;
  } else if (totalLen >= 4 && p[0] == 'S' && p[1] == 'T' && p[2] == 'A' && (p[3] == '0' || p[3] == '1')) {
    hasConfirmHeader = true;
    pos = 4;
    if (pos < totalLen && p[pos] == 0x00) ++pos;
  }

  if (!hasConfirmHeader) return false;

  const size_t fileSearchEnd = std::min(totalLen, pos + 16);
  size_t fileOffset = totalLen;
  for (size_t i = pos; i + 3 < fileSearchEnd; ++i) {
    if (p[i] == 'F' && p[i + 1] == 'I' && p[i + 2] == 'L' && p[i + 3] == 'E') {
      fileOffset = i;
      break;
    }
  }
  if (fileOffset == totalLen || fileOffset + 12 > totalLen) return false;

  const size_t tailSearchBegin = fileOffset + 12;
  const size_t tailSearchEnd = std::min(totalLen, tailSearchBegin + 8);
  bool tailMatched = false;
  for (size_t tailOffset = tailSearchBegin; tailOffset + 2 < tailSearchEnd; ++tailOffset) {
    if (is_sd_confirm_tail(p, tailOffset, totalLen)) {
      tailMatched = true;
      break;
    }
  }
  if (!tailMatched) return false;

  signal = decode_sd_file_confirm_signal(p + fileOffset + 4);
  return signal != SdUploadConfirmSignal::None;
}

static std::string current_local_ymd(){
#ifdef _WIN32
  std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_s(&tm_buf, &now_t);
#else
  std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_r(&now_t, &tm_buf);
#endif
  char ts[16]{}; std::strftime(ts, sizeof(ts), "%Y%m%d", &tm_buf);
  return std::string(ts);
}

static std::string dat_frame_ymd(const std::vector<uint8_t>& frame){
  const std::string fallback = current_local_ymd();
  try {
    const DatFrameLayout layout = inspect_dat_frame(frame);
    const uint64_t timestampUs = layout.valid ? dat_effective_timestamp_us(layout) : 0u;
    constexpr uint64_t kMinTimestampUs = 946684800ULL * 1000000ULL;  // 2000-01-01
    constexpr uint64_t kMaxTimestampUs = 4102444800ULL * 1000000ULL; // 2100-01-01
    if (timestampUs < kMinTimestampUs || timestampUs > kMaxTimestampUs) return fallback;
    const std::time_t seconds = static_cast<std::time_t>(timestampUs / 1000000ULL);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &seconds);
#else
    localtime_r(&seconds, &tm_buf);
#endif
    char ts[16]{};
    if (std::strftime(ts, sizeof(ts), "%Y%m%d", &tm_buf) == 0) return fallback;
    return std::string(ts);
  } catch (...) {
    return fallback;
  }
}

static std::string dat_frame_uuid_suffix(const std::vector<uint8_t>& frame,
                                         const DatFrameLayout& layout){
  if (!layout.valid || layout.uuid_offset + 32 > frame.size()) return {};
  std::ostringstream oss;
  oss << std::uppercase << std::hex << std::setfill('0');
  for (size_t i = 0; i < 32; ++i) {
    oss << std::setw(2) << static_cast<int>(frame[layout.uuid_offset + i]);
  }
  const std::string fullHex = oss.str();
  const std::string display = uuidproto::decode_display_text(fullHex);
  const std::string displaySuffix = uuidproto::extract_suffix6_from_display_text(display);
  if (!displaySuffix.empty() && displaySuffix != "000000") return displaySuffix;
  return fullHex.size() >= 6 ? fullHex.substr(fullHex.size() - 6) : std::string();
}

static std::filesystem::path sd_file_upload_marker_path(const std::string& ip,
                                                         const std::string& ymd){
  // One marker per device and per data file (the current file is split by
  // recording date).  Keep the marker independent of UUID promotion so a
  // file received before UUID discovery is still identified correctly.
  return std::filesystem::path("SD_data")
      / (std::string(".upload_file_") + ip + "_" + ymd + ".flag");
}

static void remove_sd_file_upload_markers(const std::string& ip){
  try {
    const std::filesystem::path markerDir("SD_data");
    if (!std::filesystem::is_directory(markerDir)) return;
    const std::string prefix = std::string(".upload_file_") + ip + "_";
    for (const auto& entry : std::filesystem::directory_iterator(markerDir)) {
      const std::string name = entry.path().filename().string();
      if (name.rfind(prefix, 0) != 0) continue;
      std::error_code ec;
      if (entry.is_regular_file(ec)) std::filesystem::remove(entry.path(), ec);
    }
  } catch(...) { }
}

static void scan_and_remove_upload_marker(const std::string& ip, const std::string& uuid6){
  auto append_frame_to_sd = [&](const std::vector<uint8_t>& frame){
    if (frame.empty()) return;
    try{
      std::string outUuid = uuid6.empty() ? std::string("000000") : uuid6;
      if (frame.size() >= 35) {
        std::ostringstream oss;
        oss << std::uppercase << std::hex << std::setfill('0');
        for (size_t i = 3; i < 35; ++i) oss << std::setw(2) << static_cast<int>(frame[i]);
        const std::string uuidHex = oss.str();
        if (uuidHex.size() >= 6) outUuid = uuidHex.substr(uuidHex.size() - 6);
      }
      std::error_code ec;
      const std::string ymd = dat_frame_ymd(frame);
      const std::filesystem::path dateDir = std::filesystem::path("data") / ymd;
      std::filesystem::create_directories(dateDir, ec);
      const std::string outPath = (dateDir / (outUuid + "_" + ymd + ".dat")).string();
      std::ofstream out(outPath, std::ios::binary | std::ios::app);
      if (out.is_open()) {
        out.write(reinterpret_cast<const char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
      }
    }catch(...){ }
  };

  auto scan_one = [&](const std::filesystem::path& markerPath){
    try{
      if (!std::filesystem::exists(markerPath) || !std::filesystem::is_regular_file(markerPath)) return;
      std::ifstream in(markerPath, std::ios::binary);
      if (!in.is_open()) return;
      std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      in.close();
      if (bytes.size() >= 6) {
        for (size_t i = 0; i + 6 <= bytes.size(); ) {
          if (bytes[i] == 'D' && bytes[i + 1] == 'A' && bytes[i + 2] == 'T') {
            size_t j = i + 3;
            while (j + 2 < bytes.size()) {
              const bool eof = (bytes[j] == 'E' && bytes[j + 1] == 'O' && bytes[j + 2] == 'F');
              const bool est = (bytes[j] == 'E' && bytes[j + 1] == 'S' && bytes[j + 2] == 'T');
              if (eof || est) {
                append_frame_to_sd(std::vector<uint8_t>(bytes.begin() + static_cast<std::ptrdiff_t>(i), bytes.begin() + static_cast<std::ptrdiff_t>(j + 3)));
                i = j + 3;
                break;
              }
              ++j;
            }
            if (j + 2 >= bytes.size()) break;
            continue;
          }
          ++i;
        }
      }
      std::filesystem::remove(markerPath);
    }catch(...){ }
  };

  scan_one(std::string("SD_data/.upload_ip_") + ip + ".flag");
  if (!uuid6.empty()) scan_one(std::string("SD_data/.upload_uuid_") + uuid6 + ".flag");
  remove_sd_file_upload_markers(ip);
}

static std::string promote_sd_upload_path(const std::string& path, const std::string& uuid6){
  if (path.empty() || uuid6.empty() || uuid6 == "000000") return path;
  try {
    const std::filesystem::path source(path);
    const std::string fileName = source.filename().string();
    const size_t underscore = fileName.rfind('_');
    const size_t dot = fileName.rfind(".dat");
    if (underscore == std::string::npos || dot == std::string::npos || dot <= underscore + 1) return path;
    const std::string ymd = fileName.substr(underscore + 1, dot - underscore - 1);
    if (ymd.size() != 8) return path;
    const std::filesystem::path target = source.parent_path() / (uuid6 + "_" + ymd + ".dat");
    if (source == target || !std::filesystem::exists(source)) return source.string();
    if (!std::filesystem::exists(target)) {
      std::filesystem::rename(source, target);
    } else {
      std::ifstream in(source, std::ios::binary);
      std::ofstream out(target, std::ios::binary | std::ios::app);
      out << in.rdbuf();
      in.close();
      out.close();
      std::error_code ec;
      std::filesystem::remove(source, ec);
    }
    return target.string();
  } catch (...) {
    return path;
  }
}

} // namespace

bool SplitBackendServer::try_handle_sd_protocol_frame(const std::string& ip,
                                                       const sdproto::Frame& frame) {
  try {
    const auto send_error = [&](uint32_t code, uint32_t related, const std::string& detail) {
      const uint32_t sequence = frame.header.sequence + 1u;
      const bool sent = send_sd_protocol_frame(ip, sdproto::FrameType::Error,
                                               frame.header.transfer_id, sequence,
                                               sd_manifest_error_payload(code, related, detail));
      std::ostringstream errorText;
      errorText << "code=" << code << " related=";
      if (related == 0xFFFFFFFFu) errorText << "none";
      else errorText << related;
      errorText << " detail=" << detail << " send=" << (sent ? "ok" : "failed");
      publish_sd_upload_log(ip, "ERROR_TX", errorText.str(),
                            frame.header.transfer_id, sequence, true);
    };
    const auto publish = [&](bool force = false) {
      try { publish_sd_upload_stats(force); } catch (...) { }
    };

    if (frame.header.type == sdproto::FrameType::ManifestInfo) {
      bool sdSessionArmed = false;
      {
        std::lock_guard<std::mutex> sdLock(sd_mtx_);
        const auto it = sd_sessions_.find(ip);
        sdSessionArmed = it != sd_sessions_.end()
            && (it->second.pending || it->second.active);
      }
      if (!sdSessionArmed) {
        // A late ManifestInfo from the old socket must not resurrect SD mode
        // after reconnect. The new connection remains in normal DAT mode.
        publish_sd_upload_log(ip, "MANIFEST_IGNORED",
                              "session is not armed; stale SD frame ignored after TCP reconnect",
                              frame.header.transfer_id, frame.header.sequence, true);
        return true;
      }
      if (frame.payload.size() != 20u) {
        publish_sd_upload_log(ip, "MANIFEST_REJECT",
                              "invalid payload_length=" + std::to_string(frame.payload.size()),
                              frame.header.transfer_id, frame.header.sequence, true);
        send_error(1u, 0xFFFFFFFFu, "MANIFEST_INFO length");
        return true;
      }
      const uint32_t packet_size = sdproto::read_be_u32(frame.payload.data());
      const uint32_t packet_count = sdproto::read_be_u32(frame.payload.data() + 4);
      const uint64_t total_bytes = sdproto::read_be_u64(frame.payload.data() + 8);
      const uint32_t manifest_crc = sdproto::read_be_u32(frame.payload.data() + 16);
      const uint64_t expected_count = packet_size == 0
          ? 0u : (total_bytes == 0 ? 0u : (total_bytes + packet_size - 1u) / packet_size);
      if (frame.header.transfer_id == 0 || packet_size != kSdManifestPacketSize
          || packet_count != expected_count || packet_count > 64u * 1024u * 1024u
          || manifest_crc != sd_manifest_crc(frame.header.transfer_id, packet_size,
                                             packet_count, total_bytes)) {
        std::ostringstream reject;
        reject << "packet_size=" << packet_size
               << " packet_count=" << packet_count
               << " expected_count=" << expected_count
               << " total_bytes=" << total_bytes
               << " manifest_crc=0x" << std::uppercase << std::hex << manifest_crc;
        publish_sd_upload_log(ip, "MANIFEST_REJECT", reject.str(),
                              frame.header.transfer_id, frame.header.sequence, true);
        send_error(2u, 0xFFFFFFFFu, "MANIFEST_MISMATCH");
        return true;
      }

      std::string uuid6;
      {
        std::lock_guard<std::mutex> mapLock(map_mtx_);
        auto it = sensors_meta_.find(ip);
        if (it != sensors_meta_.end()) uuid6 = it->second.uuidSuffix(6);
      }
      if (uuid6.empty() || uuid6 == "000000") uuid6 = "000000";
      std::string safeIp = ip;
      for (char& c : safeIp) {
        if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
      }
      const std::string ymd = sd_manifest_ymd();
      const std::filesystem::path dir = std::filesystem::path("data") / ymd;
      std::filesystem::path finalPath = dir / (uuid6 + "_" + ymd + ".dat");
      if (std::filesystem::exists(finalPath)) {
        finalPath = dir / (uuid6 + "_" + ymd + "_manifest_" + std::to_string(frame.header.transfer_id) + ".dat");
      }
      const std::filesystem::path tempPath = dir / (std::string(".sdmanifest_") + safeIp + "_"
                                                     + std::to_string(frame.header.transfer_id) + ".part");

      publish_sd_upload_log(ip, "FILE_OPEN_BEGIN",
                            "temp_path=" + tempPath.string()
                              + " final_path=" + finalPath.string()
                              + " preallocate_bytes=" + std::to_string(total_bytes),
                            frame.header.transfer_id, frame.header.sequence);

      const uint64_t manifestSessionId = current_sensor_session(ip);
      const auto io = sd_io_mutex_for(ip);
      std::unique_lock<std::mutex> ioLock(*io);
      {
        std::lock_guard<std::mutex> sdLock(sd_mtx_);
        auto& session = sd_sessions_[ip];
        if (!(session.pending || session.active)
            || session.connection_session_id != manifestSessionId) {
          publish_sd_upload_log(ip, "MANIFEST_IGNORED",
                                "session was closed or replaced before ManifestInfo opened",
                                frame.header.transfer_id, frame.header.sequence, true);
          return true;
        }
        if (session.manifest_stream.is_open()) {
          session.manifest_stream.flush();
          session.manifest_stream.close();
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        session.manifest_stream.clear();
        session.manifest_stream.open(tempPath, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
        if (!session.manifest_stream.is_open()) {
          publish_sd_upload_log(ip, "MANIFEST_REJECT",
                                "cannot open temporary output file temp_state={"
                                  + sd_path_state_for_transport_log(tempPath.string()) + "}",
                                frame.header.transfer_id, frame.header.sequence, true);
          send_error(3u, 0xFFFFFFFFu, "SD_OPEN_FAILED");
          return true;
        }
        if (total_bytes > 0) {
          session.manifest_stream.seekp(static_cast<std::streamoff>(total_bytes - 1u));
          session.manifest_stream.put('\0');
          session.manifest_stream.flush();
          session.manifest_stream.seekp(0);
        }
        session.manifest_mode = true;
        session.transfer_id = frame.header.transfer_id;
        session.manifest_packet_size = packet_size;
        session.manifest_packet_count = packet_count;
        session.manifest_total_bytes = total_bytes;
        session.manifest_crc32 = manifest_crc;
        session.manifest_next_sequence = 1;
        session.manifest_round_id = 0;
        session.manifest_received_packets = 0;
        session.manifest_received_bytes = 0;
        session.manifest_crc_errors = 0;
        session.manifest_duplicates = 0;
        session.manifest_replayed = false;
        session.manifest_local_finalized = false;
        session.bytes_since_flush = 0;
        session.last_flush_at = std::chrono::steady_clock::now();
        session.last_stats_at = std::chrono::steady_clock::time_point{};
        session.manifest_received_bitmap.assign((static_cast<size_t>(packet_count) + 7u) / 8u, 0);
        session.manifest_temp_path = tempPath.string();
        session.manifest_final_path = finalPath.string();
        session.path = finalPath.string();
        session.uuid6 = uuid6;
        session.connection_session_id = current_sensor_session(ip);
        session.pending = false;
        session.active = true;
        session.finished = false;
        session.packets = 0;
        session.bytes = 0;
        session.write_failures = 0;
        session.last_stats_at = std::chrono::steady_clock::now();
        session.last_progress_at = std::chrono::steady_clock::now();
        session.last_packet_index = 0;
        session.has_last_packet = false;
        session.progress_stall_reported = false;
      }
      ioLock.unlock();

      publish_sd_upload_log(ip, "FILE_OPEN_DONE",
                            "temp_stream_open=1 preallocated_bytes=" + std::to_string(total_bytes)
                              + " temp_state={" + sd_path_state_for_transport_log(tempPath.string()) + "}"
                              + " final_state={" + sd_path_state_for_transport_log(finalPath.string()) + "}",
                            frame.header.transfer_id, frame.header.sequence);

      std::ostringstream manifestLog;
      manifestLog << "[sd_protocol] MANIFEST_INFO parsed: ip=" << ip
                  << " transfer_id=0x" << std::uppercase << std::hex << frame.header.transfer_id
                  << std::dec << " packet_size=" << packet_size
                  << " packet_count=" << packet_count
                  << " total_bytes=" << total_bytes
                  << " manifest_crc32=0x" << std::uppercase << std::hex
                  << std::setw(8) << std::setfill('0') << manifest_crc
                  << std::setfill(' ') << std::dec;
      publish_sd_upload_log(ip, "MANIFEST", manifestLog.str(),
                            frame.header.transfer_id, frame.header.sequence);

      std::vector<uint8_t> ready;
      sdproto::append_be_u32(&ready, packet_size);
      sdproto::append_be_u32(&ready, packet_count);
      sdproto::append_be_u64(&ready, total_bytes);
      sdproto::append_be_u32(&ready, manifest_crc);
      const uint32_t readySequence = frame.header.sequence + 1u;
      const bool readySent = send_sd_protocol_frame(ip, sdproto::FrameType::UploadReady,
                                                     frame.header.transfer_id, readySequence, ready);
      publish_sd_upload_log(ip, "READY_TX",
                            std::string("UPLOAD_READY packet_count=") + std::to_string(packet_count)
                              + " total_bytes=" + std::to_string(total_bytes)
                              + " send=" + (readySent ? "ok" : "failed"),
                            frame.header.transfer_id, readySequence, !readySent);
      if (!readySent) {
        send_error(5u, 0xFFFFFFFFu, "TCP_QUEUE_FAILED");
      }
      publish(true);
      return true;
    }

    if (frame.header.type == sdproto::FrameType::DataPacket) {
      if (frame.payload.size() < 12u) {
        publish_sd_upload_log(ip, "DATA_ERROR",
                              "payload shorter than 12-byte DATA_PACKET prefix",
                              frame.header.transfer_id, frame.header.sequence, true);
        send_error(1u, 0xFFFFFFFFu, "DATA_PACKET length");
        return true;
      }
      const uint32_t packet_index = sdproto::read_be_u32(frame.payload.data());
      const uint32_t payload_length = sdproto::read_be_u32(frame.payload.data() + 4);
      const uint32_t payload_crc = sdproto::read_be_u32(frame.payload.data() + 8);
      const auto io = sd_io_mutex_for(ip);
      std::unique_lock<std::mutex> ioLock(*io);
      bool publishNow = false;
      bool duplicate = false;
      bool logProgress = false;
      uint32_t packetCount = 0;
      uint64_t receivedPackets = 0;
      uint64_t receivedBytes = 0;
      uint64_t totalBytes = 0;
      uint64_t packetOffset = 0;
      const uint64_t wireBytes = static_cast<uint64_t>(sdproto::kHeaderLength) + frame.payload.size();
      uint32_t calculatedPayloadCrc = 0;
      bool crcChecked = false;
      uint32_t errorCode = 0;
      std::string errorText;
      bool firstWriteFailure = false;
      bool sessionMatched = false;
      bool streamOpenAtDecision = false;
      std::string errorTempPath;
      std::string errorFinalPath;
      // The per-device I/O lock above serializes this device's stream and
      // close/reconnect operations.  Keep the global SD mutex only around
      // metadata/bitmap updates; never hold it across CRC or filesystem I/O.
      // A slow flush for one device must not pause every other upload.
      bool writePacket = false;
      uint64_t bytesSinceFlushBefore = 0;
      std::chrono::steady_clock::time_point lastFlushBefore{};
      {
        std::lock_guard<std::mutex> sdLock(sd_mtx_);
        auto it = sd_sessions_.find(ip);
        if (it == sd_sessions_.end() || !it->second.manifest_mode
            || it->second.transfer_id != frame.header.transfer_id) {
          errorCode = 2u; errorText = "SESSION_MISMATCH";
        } else {
          auto& session = it->second;
          sessionMatched = true;
          streamOpenAtDecision = session.manifest_stream.is_open();
          errorTempPath = session.manifest_temp_path;
          errorFinalPath = session.manifest_final_path;
          packetCount = session.manifest_packet_count;
          totalBytes = session.manifest_total_bytes;
          const bool indexValid = packet_index < session.manifest_packet_count;
          const uint64_t offset = indexValid
              ? static_cast<uint64_t>(packet_index) * session.manifest_packet_size : 0u;
          const uint32_t expectedLength = indexValid
              ? (packet_index + 1u == session.manifest_packet_count
                    ? static_cast<uint32_t>(session.manifest_total_bytes - offset)
                    : session.manifest_packet_size)
              : 0u;
          packetOffset = offset;
          if (!indexValid || payload_length != expectedLength
              || frame.payload.size() != static_cast<size_t>(12u + payload_length)) {
            errorCode = 4u; errorText = "INVALID_PACKET";
          } else if (sd_manifest_bit(session.manifest_received_bitmap, packet_index)) {
            ++session.manifest_duplicates;
            duplicate = true;
            session.last_progress_at = std::chrono::steady_clock::now();
            session.progress_stall_reported = false;
            receivedPackets = session.manifest_received_packets;
            receivedBytes = session.manifest_received_bytes;
            publishNow = true;
          } else {
            // Do not calculate CRC while holding the global session mutex.
            writePacket = true;
            bytesSinceFlushBefore = session.bytes_since_flush;
            lastFlushBefore = session.last_flush_at;
          }
        }
      }

      if (writePacket) {
        calculatedPayloadCrc = sdproto::crc32(frame.payload.data() + 12, payload_length);
        crcChecked = true;
        if (calculatedPayloadCrc != payload_crc) {
          std::lock_guard<std::mutex> sdLock(sd_mtx_);
          auto it = sd_sessions_.find(ip);
          if (it != sd_sessions_.end() && it->second.transfer_id == frame.header.transfer_id) {
            ++it->second.manifest_crc_errors;
          }
          errorCode = 1u; errorText = "BAD_FRAME";
        } else if (!streamOpenAtDecision) {
          errorCode = 3u; errorText = "SD_OPEN_FAILED";
        } else {
          std::fstream* stream = nullptr;
          {
            std::lock_guard<std::mutex> sdLock(sd_mtx_);
            auto it = sd_sessions_.find(ip);
            if (it != sd_sessions_.end() && it->second.manifest_mode
                && it->second.transfer_id == frame.header.transfer_id
                && it->second.manifest_stream.is_open()) {
              stream = &it->second.manifest_stream;
            }
          }
          if (!stream) {
            errorCode = 3u; errorText = "SD_OPEN_FAILED";
          } else {
            const auto now = std::chrono::steady_clock::now();
            const bool flushNow = bytesSinceFlushBefore + payload_length >= kSdFastFlushBytes
                || lastFlushBefore.time_since_epoch().count() == 0
                || now - lastFlushBefore >= kSdFastFlushInterval;
            stream->clear();
            stream->seekp(static_cast<std::streamoff>(packetOffset));
            stream->write(reinterpret_cast<const char*>(frame.payload.data() + 12), payload_length);
            if (flushNow) stream->flush();
            if (!stream->good()) {
              stream->clear();
              std::lock_guard<std::mutex> sdLock(sd_mtx_);
              auto it = sd_sessions_.find(ip);
              if (it != sd_sessions_.end() && it->second.transfer_id == frame.header.transfer_id) {
                ++it->second.write_failures;
                firstWriteFailure = (it->second.write_failures == 1u);
              }
              errorCode = 3u; errorText = "SD_WRITE_FAILED";
            } else {
              std::lock_guard<std::mutex> sdLock(sd_mtx_);
              auto it = sd_sessions_.find(ip);
              if (it == sd_sessions_.end() || !it->second.manifest_mode
                  || it->second.transfer_id != frame.header.transfer_id) {
                errorCode = 2u; errorText = "SESSION_MISMATCH";
              } else {
                auto& session = it->second;
                if (flushNow) {
                  session.bytes_since_flush = 0;
                  session.last_flush_at = now;
                } else {
                  session.bytes_since_flush += payload_length;
                }
                sd_manifest_set_bit(&session.manifest_received_bitmap, packet_index);
                ++session.manifest_received_packets;
                session.manifest_received_bytes += payload_length;
                session.packets = session.manifest_received_packets;
                session.bytes = session.manifest_received_bytes;
                session.last_progress_at = now;
                session.last_packet_index = packet_index;
                session.has_last_packet = true;
                session.progress_stall_reported = false;
                receivedPackets = session.manifest_received_packets;
                receivedBytes = session.manifest_received_bytes;
                logProgress = receivedPackets == 1u
                    || (receivedPackets % 16u) == 0u
                    || receivedPackets == session.manifest_packet_count;
                publishNow = session.last_stats_at.time_since_epoch().count() == 0
                    || now - session.last_stats_at >= kSdFastStatsInterval
                    || receivedPackets == session.manifest_packet_count;
                if (publishNow) session.last_stats_at = now;
              }
            }
          }
        }
      }
      ioLock.unlock();
      if (errorText == "SD_WRITE_FAILED" && firstWriteFailure) {
        try {
          recover_sd_upload_temp_files_for_device(ip, errorTempPath,
                                                  frame.header.transfer_id,
                                                  "after_write_failure=" + std::to_string(packet_index));
        } catch (...) {
          publish_sd_upload_log(ip, "TEMP_RECOVER",
                                "reason=after_write_failure recovery_exception=1",
                                frame.header.transfer_id, frame.header.sequence, true);
        }
      }
      if (errorCode != 0) {
        std::ostringstream dataError;
        dataError << "packet_index=" << packet_index
                  << " packet_bytes=" << payload_length
                  << " frame_bytes=" << wireBytes
                  << " offset=" << packetOffset;
        if (crcChecked) {
          dataError << " declared_crc32=0x" << std::uppercase << std::hex
                    << std::setw(8) << std::setfill('0') << payload_crc
                    << " calculated_crc32=0x" << std::setw(8) << calculatedPayloadCrc
                    << std::setfill(' ') << std::dec;
        }
        dataError << " reason=" << errorText
                  << " session_matched=" << (sessionMatched ? 1 : 0)
                  << " stream_open_at_decision=" << (streamOpenAtDecision ? 1 : 0)
                  << " temp_state={" << sd_path_state_for_transport_log(errorTempPath) << "}"
                  << " final_state={" << sd_path_state_for_transport_log(errorFinalPath) << "}";
        publish_sd_upload_log(ip, "DATA_ERROR", dataError.str(),
                              frame.header.transfer_id, frame.header.sequence, true);
        send_error(errorCode, packet_index, errorText);
      } else if (duplicate) {
        std::ostringstream duplicateLog;
        duplicateLog << "duplicate packet=" << (static_cast<uint64_t>(packet_index) + 1u)
                     << "/" << packetCount
                     << " packet_index=" << packet_index
                     << " packet_bytes=" << payload_length
                     << " sent_bytes=" << payload_length
                     << " frame_bytes=" << wireBytes
                     << " offset=" << packetOffset
                     << " received=" << receivedPackets << "/" << packetCount
                     << " received_bytes=" << receivedBytes << "/" << totalBytes;
        publish_sd_upload_log(ip, "DATA_DUP", duplicateLog.str(),
                              frame.header.transfer_id, frame.header.sequence);
      } else if (logProgress) {
        std::ostringstream progress;
        progress << "packet=" << (static_cast<uint64_t>(packet_index) + 1u)
                 << "/" << packetCount
                 << " packet_index=" << packet_index
                 << " packet_bytes=" << payload_length
                 << " sent_bytes=" << payload_length
                 << " frame_bytes=" << wireBytes
                 << " offset=" << packetOffset
                 << " received=" << receivedPackets << "/" << packetCount
                 << " received_bytes=" << receivedBytes << "/" << totalBytes
                 << " declared_crc32=0x" << std::uppercase << std::hex
                 << std::setw(8) << std::setfill('0') << payload_crc
                 << " calculated_crc32=0x" << std::setw(8) << calculatedPayloadCrc
                 << std::setfill(' ') << std::dec << " crc=ok";
        publish_sd_upload_log(ip, "DATA_RX", progress.str(),
                              frame.header.transfer_id, frame.header.sequence);
      }
      if (publishNow) publish(receivedPackets == packetCount);
      return true;
    }

    if (frame.header.type == sdproto::FrameType::Status) {
      if (frame.payload.size() != 12u) {
        publish_sd_upload_log(ip, "STATUS_ERROR",
                              "invalid payload_length=" + std::to_string(frame.payload.size()),
                              frame.header.transfer_id, frame.header.sequence, true);
        send_error(1u, 0xFFFFFFFFu, "STATUS length");
        return true;
      }
      if (frame.payload[0] != kSdWaitRoundResultState || frame.payload[1] != 0u
          || frame.payload[2] != 0u || frame.payload[3] != 0u) {
        std::ostringstream statusError;
        statusError << "invalid state=" << static_cast<unsigned int>(frame.payload[0])
                    << " reserved=" << static_cast<unsigned int>(frame.payload[1]) << ","
                    << static_cast<unsigned int>(frame.payload[2]) << ","
                    << static_cast<unsigned int>(frame.payload[3]);
        publish_sd_upload_log(ip, "STATUS_ERROR", statusError.str(),
                              frame.header.transfer_id, frame.header.sequence, true);
        send_error(2u, 0xFFFFFFFFu, "STATUS_STATE");
        return true;
      }
      const uint32_t packetCount = sdproto::read_be_u32(frame.payload.data() + 4);
      const uint32_t sentPacketCount = sdproto::read_be_u32(frame.payload.data() + 8);
      uint32_t transferId = 0;
      uint32_t roundId = 0;
      uint64_t totalBytes = 0;
      uint32_t manifestCrc = 0;
      uint64_t receivedPackets = 0;
      std::vector<uint8_t> receivedBitmap;
      {
        const auto io = sd_io_mutex_for(ip);
        std::lock_guard<std::mutex> ioLock(*io);
        std::lock_guard<std::mutex> sdLock(sd_mtx_);
        auto it = sd_sessions_.find(ip);
        if (it == sd_sessions_.end() || !it->second.manifest_mode
            || it->second.transfer_id != frame.header.transfer_id) {
          publish_sd_upload_log(ip, "STATUS_ERROR", "session mismatch", frame.header.transfer_id,
                                frame.header.sequence, true);
          return true;
        }
        auto& session = it->second;
        // The first round must report all queued packets. Later rounds may
        // contain only the retransmitted subset.
        if (packetCount != session.manifest_packet_count
            || (session.manifest_round_id == 0 && sentPacketCount < packetCount)) {
          std::ostringstream mismatch;
          mismatch << "packet_count=" << packetCount
                   << " expected=" << session.manifest_packet_count
                   << " sent_packet_count=" << sentPacketCount
                   << " round_before=" << session.manifest_round_id;
          publish_sd_upload_log(ip, "STATUS_ERROR", mismatch.str(), frame.header.transfer_id,
                                frame.header.sequence, true);
          return true;
        }
        transferId = session.transfer_id;
        roundId = ++session.manifest_round_id;
        totalBytes = session.manifest_total_bytes;
        manifestCrc = session.manifest_crc32;
        receivedPackets = session.manifest_received_packets;
        receivedBitmap = session.manifest_received_bitmap;
      }
      {
        std::ostringstream statusLog;
        statusLog << "round=" << roundId
                  << " packet_count=" << packetCount
                  << " sent_packet_count=" << sentPacketCount
                  << " received=" << receivedPackets << "/" << packetCount
                  << " " << sd_upload_session_snapshot(ip);
        publish_sd_upload_log(ip, "STATUS", statusLog.str(), transferId, frame.header.sequence);
      }
      if (receivedPackets < packetCount) {
        std::vector<uint32_t> missingIndexes;
        missingIndexes.reserve(static_cast<size_t>(packetCount - receivedPackets));
        for (uint32_t index = 0; index < packetCount; ++index) {
          if (!sd_manifest_bit(receivedBitmap, index)) missingIndexes.push_back(index);
        }
        std::vector<uint8_t> missing;
        sdproto::append_be_u32(&missing, roundId);
        missing.push_back(0u); // LIST
        missing.push_back(0u); missing.push_back(0u); missing.push_back(0u);
        sdproto::append_be_u32(&missing, static_cast<uint32_t>(missingIndexes.size()));
        for (const uint32_t index : missingIndexes) sdproto::append_be_u32(&missing, index);
        sdproto::append_be_u32(&missing, sdproto::crc32(missing.data(), missing.size()));
        const uint32_t missingSequence = frame.header.sequence + 1u;
        const bool missingSent = send_sd_protocol_frame(ip, sdproto::FrameType::MissingRequest,
                                                         transferId, missingSequence, missing);
        std::ostringstream missingLog;
        missingLog << "round=" << roundId
                   << " missing_count=" << missingIndexes.size()
                   << " received=" << receivedPackets << "/" << packetCount
                   << " send=" << (missingSent ? "ok" : "failed")
                   << " " << sd_upload_session_snapshot(ip);
        if (!missingIndexes.empty()) {
          missingLog << " first=" << missingIndexes.front()
                     << " last=" << missingIndexes.back();
          missingLog << " indexes=";
          const size_t previewCount = std::min<size_t>(missingIndexes.size(), 32u);
          for (size_t index = 0; index < previewCount; ++index) {
            if (index != 0) missingLog << ',';
            missingLog << missingIndexes[index];
          }
          if (missingIndexes.size() > previewCount) missingLog << ",...";
        }
        publish_sd_upload_log(ip, "MISSING_TX", missingLog.str(), transferId, missingSequence, !missingSent);
        publish(true);
        return true;
      }

      std::string tempPath;
      {
        const auto io = sd_io_mutex_for(ip);
        std::lock_guard<std::mutex> ioLock(*io);
        std::lock_guard<std::mutex> sdLock(sd_mtx_);
        auto it = sd_sessions_.find(ip);
        if (it == sd_sessions_.end() || !it->second.manifest_mode) return true;
        if (it->second.manifest_stream.is_open()) {
          it->second.manifest_stream.flush();
          it->second.manifest_stream.close();
        }
        tempPath = it->second.manifest_temp_path;
      }
      publish_sd_upload_log(ip, "FILE_CLOSE_BEFORE_CRC",
                            "all packets received; closing temp stream before total CRC "
                              + sd_upload_session_snapshot(ip),
                            transferId, frame.header.sequence);
      uint32_t totalCrc = 0;
      if (!sd_manifest_crc_file(tempPath, totalBytes, &totalCrc)) {
        publish_sd_upload_log(ip, "CRC_ERROR",
                              "cannot calculate total file CRC temp_state={"
                                + sd_path_state_for_transport_log(tempPath) + "} "
                                + sd_upload_session_snapshot(ip),
                              transferId, frame.header.sequence, true);
        send_error(3u, 0xFFFFFFFFu, "SD_READ_FAILED");
        return true;
      }
      publish_sd_upload_log(ip, "TOTAL_CRC",
                            "total_crc=0x" + [&]() {
                                std::ostringstream crc;
                                crc << std::uppercase << std::hex << std::setw(8)
                                    << std::setfill('0') << totalCrc;
                                return crc.str();
                              }()
                              + " bytes=" + std::to_string(totalBytes)
                              + " temp_state={" + sd_path_state_for_transport_log(tempPath) + "}",
                            transferId, frame.header.sequence);
      bool replay = false;
      {
        const auto io = sd_io_mutex_for(ip);
        std::lock_guard<std::mutex> ioLock(*io);
        std::lock_guard<std::mutex> sdLock(sd_mtx_);
        auto it = sd_sessions_.find(ip);
        if (it != sd_sessions_.end() && !it->second.manifest_replayed) {
          it->second.manifest_replayed = true;
          replay = true;
        }
      }
      if (replay) {
        const bool replayOk = replay_sd_manifest_file(ip, tempPath);
        publish_sd_upload_log(ip, "REPLAY", std::string("replay local file to legacy SD parser send=")
                                  + (replayOk ? "ok" : "failed"), transferId, frame.header.sequence,
                              !replayOk);
      }
      std::vector<uint8_t> complete;
      sdproto::append_be_u32(&complete, manifestCrc);
      sdproto::append_be_u32(&complete, packetCount);
      sdproto::append_be_u32(&complete, 0u);
      sdproto::append_be_u32(&complete, totalCrc);
      const bool completeSent = send_sd_protocol_frame(ip, sdproto::FrameType::Complete,
                                                        transferId, frame.header.sequence + 1u, complete);
      publish_sd_upload_log(ip, "COMPLETE_TX",
                            std::string("packet_count=") + std::to_string(packetCount)
                              + " total_crc=0x" + [&]() {
                                  std::ostringstream crc;
                                  crc << std::uppercase << std::hex << std::setw(8)
                                      << std::setfill('0') << totalCrc;
                                  return crc.str();
                                }()
                              + " send=" + (completeSent ? "ok" : "failed"),
                              transferId, frame.header.sequence + 1u, !completeSent);
      if (!completeSent) {
        publish_sd_upload_log(ip, "FINALIZE_DEFERRED",
                              "complete frame send failed; temp file intentionally retained temp_state={"
                                + sd_path_state_for_transport_log(tempPath) + "}",
                              transferId, frame.header.sequence, true);
        publish();
        return true;
      }

      // The local file is already complete and its CRC has been verified at
      // this point.  Finalize it immediately after COMPLETE is queued so a
      // lost device COMPLETE_ACK cannot leave valid data stranded as .part.
      bool localFinalized = false;
      std::string finalizeError;
      std::string finalPathForLog;
      bool tempExistsBeforeFinalize = false;
      bool finalExistsBeforeFinalize = false;
      {
        const auto io = sd_io_mutex_for(ip);
        std::lock_guard<std::mutex> ioLock(*io);
        std::lock_guard<std::mutex> sdLock(sd_mtx_);
        auto it = sd_sessions_.find(ip);
        if (it != sd_sessions_.end() && it->second.manifest_mode
            && it->second.transfer_id == transferId) {
          std::error_code ec;
          finalPathForLog = it->second.manifest_final_path;
          const bool finalExists = std::filesystem::exists(it->second.manifest_final_path, ec);
          const bool tempExists = !ec && std::filesystem::exists(it->second.manifest_temp_path, ec);
          tempExistsBeforeFinalize = tempExists;
          finalExistsBeforeFinalize = finalExists;
          if (finalExists && !tempExists) {
            localFinalized = true;
          } else if (!finalExists && tempExists) {
            std::filesystem::rename(it->second.manifest_temp_path,
                                    it->second.manifest_final_path, ec);
            localFinalized = !ec;
            if (!localFinalized) finalizeError = ec.message();
          } else {
            finalizeError = ec ? ec.message() : "temporary or final file state is invalid";
          }
          if (localFinalized) it->second.manifest_local_finalized = true;
        }
      }
      {
        std::ostringstream finalizeCheck;
        finalizeCheck << "temp_exists_before=" << (tempExistsBeforeFinalize ? 1 : 0)
                      << " final_exists_before=" << (finalExistsBeforeFinalize ? 1 : 0)
                      << " temp_state={" << sd_path_state_for_transport_log(tempPath) << "}"
                      << " final_state={" << sd_path_state_for_transport_log(finalPathForLog) << "}";
        publish_sd_upload_log(ip, "FINALIZE_CHECK", finalizeCheck.str(), transferId,
                              frame.header.sequence);
      }
      if (!localFinalized) {
        publish_sd_upload_log(ip, "FINALIZE_ERROR",
                              std::string("local file finalize failed")
                                + (finalizeError.empty() ? std::string() : ": " + finalizeError)
                                + " temp_state={" + sd_path_state_for_transport_log(tempPath) + "}"
                                + " final_state={" + sd_path_state_for_transport_log(finalPathForLog) + "}",
                              transferId, frame.header.sequence, true);
      } else {
        publish_sd_upload_log(ip, "FINALIZE",
                              "local .part file renamed to final output temp_state={"
                                + sd_path_state_for_transport_log(tempPath) + "} final_state={"
                                + sd_path_state_for_transport_log(finalPathForLog) + "}",
                              transferId, frame.header.sequence);
      }
      publish(true);
      return true;
    }

    if (frame.header.type == sdproto::FrameType::CompleteAck) {
      if (frame.payload.size() != 12u) {
        publish_sd_upload_log(ip, "ACK_ERROR",
                              "invalid payload_length=" + std::to_string(frame.payload.size()),
                              frame.header.transfer_id, frame.header.sequence, true);
        send_error(1u, 0xFFFFFFFFu, "COMPLETE_ACK length");
        return true;
      }
      const auto io = sd_io_mutex_for(ip);
      std::unique_lock<std::mutex> ioLock(*io);
      bool completed = false;
      std::string ackFinalPath;
      {
        std::lock_guard<std::mutex> sdLock(sd_mtx_);
        auto it = sd_sessions_.find(ip);
        if (it == sd_sessions_.end() || !it->second.manifest_mode
            || it->second.transfer_id != frame.header.transfer_id) return true;
        auto& session = it->second;
        const uint32_t ackPacketCount = sdproto::read_be_u32(frame.payload.data());
        const uint64_t ackTotalBytes = sdproto::read_be_u64(frame.payload.data() + 4);
        if (ackPacketCount != session.manifest_packet_count
            || ackTotalBytes != session.manifest_total_bytes) {
          std::ostringstream mismatch;
          mismatch << "packet_count=" << ackPacketCount
                   << " expected=" << session.manifest_packet_count
                   << " total_bytes=" << ackTotalBytes
                   << " expected_total_bytes=" << session.manifest_total_bytes;
          publish_sd_upload_log(ip, "ACK_ERROR", mismatch.str(), frame.header.transfer_id,
                                frame.header.sequence, true);
          send_error(2u, 0xFFFFFFFFu, "COMPLETE_ACK_MISMATCH");
          return true;
        }
        if (!session.manifest_local_finalized) {
          if (session.manifest_stream.is_open()) {
            session.manifest_stream.flush();
            session.manifest_stream.close();
          }
          std::error_code ec;
          const bool finalExists = std::filesystem::exists(session.manifest_final_path, ec);
          const bool tempExists = !ec && std::filesystem::exists(session.manifest_temp_path, ec);
          if (!finalExists && tempExists) {
            std::filesystem::rename(session.manifest_temp_path, session.manifest_final_path, ec);
          } else if (finalExists && !tempExists) {
            // It was finalized locally just before the device ACK arrived.
            ec.clear();
          } else if (!ec) {
            ec = std::make_error_code(std::errc::no_such_file_or_directory);
          }
          if (ec) {
            send_error(3u, 0xFFFFFFFFu, "SD_RENAME_FAILED");
            return true;
          }
          session.manifest_local_finalized = true;
        }
        session.pending = false;
        session.active = false;
        session.finished = true;
        session.path = session.manifest_final_path;
        ackFinalPath = session.manifest_final_path;
        completed = true;
      }
      ioLock.unlock();
      if (completed) {
        publish_sd_upload_log(ip, "ACK",
                              "COMPLETE_ACK accepted; upload session finished final_path="
                                + ackFinalPath + " final_state={"
                                + sd_path_state_for_transport_log(ackFinalPath) + "} "
                                + sd_upload_session_snapshot(ip),
                              frame.header.transfer_id, frame.header.sequence);
        publish(true);
      }
      return true;
    }

    if (frame.header.type == sdproto::FrameType::Error) {
      simple_json::Value event = simple_json::object();
      event["kind"] = "event";
      event["event"] = "sd_upload_error";
      event["data"] = simple_json::object();
      event["data"]["ip"] = ip;
      event["data"]["transfer_id"] = static_cast<double>(frame.header.transfer_id);
      if (frame.payload.size() >= 4u) event["data"]["code"] = static_cast<double>(sdproto::read_be_u32(frame.payload.data()));
      uint32_t errorCode = 0;
      uint32_t relatedPacket = 0xFFFFFFFFu;
      std::string detail;
      if (frame.payload.size() >= 4u) errorCode = sdproto::read_be_u32(frame.payload.data());
      if (frame.payload.size() >= 8u) relatedPacket = sdproto::read_be_u32(frame.payload.data() + 4u);
      if (frame.payload.size() > 8u) {
        detail.assign(frame.payload.begin() + 8, frame.payload.end());
        event["data"]["detail"] = detail;
      }
      std::ostringstream errorLog;
      errorLog << "device ERROR code=" << errorCode << " related=";
      if (relatedPacket == 0xFFFFFFFFu) errorLog << "none";
      else errorLog << relatedPacket;
      if (!detail.empty()) errorLog << " detail=" << detail;
      sb::Logger::error(errorLog.str());
      push_event(event);
      return true;
    }
    publish_sd_upload_log(ip, "FRAME", "unsupported SD frame type="
                              + std::to_string(static_cast<unsigned int>(frame.header.type)),
                          frame.header.transfer_id, frame.header.sequence, true);
    return true;
  } catch (const std::exception& e) {
    sb::Logger::exception("[sd_protocol]", e);
    publish_sd_upload_log(ip, "PARSER_ERROR", e.what(), frame.header.transfer_id,
                          frame.header.sequence, true);
  } catch (...) {
    sb::Logger::error("[sd_protocol] unknown exception");
    publish_sd_upload_log(ip, "PARSER_ERROR", "unknown exception", frame.header.transfer_id,
                          frame.header.sequence, true);
  }
  return true;
}

void SplitBackendServer::parse_fast(const std::string& ip,uint64_t session,const uint8_t* data,size_t len){
  std::unique_lock<std::mutex> lock(map_mtx_);
  auto it=fast_requests_.find(ip);
  if(it==fast_requests_.end() || it->second.session!=session || current_sensor_session(ip)!=session || !sensors_conns_.count(ip))return;
  auto& req=it->second;
  if(!scope_member_locked(ip,req.self) || (req.role&&!scope_member_locked({},req.peer)))return;
  const auto epoch=scope_epoch_;
  std::vector<std::pair<int,float>> events;
  auto& buf=req.tail;
  buf.append(reinterpret_cast<const char*>(data),len);
  size_t pos=0;
  while(pos+19<=buf.size()){
    auto p=reinterpret_cast<const uint8_t*>(buf.data()+pos);
    if(std::memcmp(p,"AT+\0",4)||std::memcmp(p+16,"EAT",3)){++pos;continue;}
    pos+=19;
    if(std::memcmp(p+4,"UFST",4) || (p[8]+256u*p[9]+65536u*p[10])!=req.id)continue;
    int code=p[11];
    if(!(req.role==0 ? code==1 : req.role==1 ? (code==3||code==4) : (code==2||code==5||code==6)))continue;
    uint32_t bits=p[12]+256u*p[13]+65536u*p[14]+16777216u*p[15];
    float meters;std::memcpy(&meters,&bits,4);
    if(code==6 ? !(std::isfinite(meters)&&meters>0) : bits!=0)continue;
    events.emplace_back(code,meters);
  }
  buf.erase(0,pos);
  const auto id=req.id;
  lock.unlock();
  for(auto [code,raw]:events){
    double distance=raw,offset=0;std::string source;
    if(code==6){
      if(uwb_calibration_mode_active_now())continue;
      apply_uwb_calibration(4,raw,&distance,&offset,&source);
      if(!std::isfinite(distance)||distance<=0)continue;
    }
    auto ev=simple_json::object();ev["kind"]="event";ev["event"]="uwb_fast";ev["data"]=simple_json::object();
    auto& d=ev["data"];d["ip"]=ip;d["session_id"]=std::to_string(session);d["epoch"]=epoch;
    d["attempt"]=int(id);d["code"]=code;d["distance"]=distance;push_event(ev);
  }
}

void SplitBackendServer::rx_handle_sensors_bytes(const std::string& ip, uint64_t session_id, const uint8_t* data, size_t len){
  if (current_sensor_session(ip) != session_id) return;
  SlidingByteBuffer buf;
  std::vector<uint8_t> imuTail;
  auto commitBuffer = [&] {
    buf.append(imuTail.data(), imuTail.size());
    imuTail.clear();
    sensors_rxbufs_[ip][session_id] = std::move(buf);
  };
  size_t frames_extracted = 0;
  size_t consumed = 0;
  bool bufferCommitted = false;
  try{
    // Raw receive diagnostics are opt-in from the UI. Publish the exact TCP
    // bytes before parsing so split and coalesced frames remain inspectable.
    if (ui_raw_sensor_bytes_enabled_.load(std::memory_order_relaxed) && data && len > 0) {
      std::string uuid6;
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        const auto it = sensors_meta_.find(ip);
        if (it != sensors_meta_.end()) uuid6 = it->second.uuidSuffix(6);
      }
      simple_json::Value rawEvent = simple_json::object();
      rawEvent["kind"] = "event";
      rawEvent["event"] = "sensor_rx_raw";
      rawEvent["data"] = simple_json::object();
      rawEvent["data"]["ip"] = ip;
      rawEvent["data"]["uuid_suffix"] = uuid6;
      rawEvent["data"]["bytes"] = static_cast<double>(len);
      rawEvent["data"]["payload_b64"] = base64::encode(std::vector<uint8_t>(data, data + len));
      push_event(rawEvent);
    }
    parse_fast(ip,session_id,data,len);
    uint64_t dat_frames_before = 0;
    bool ntp_ok_before = false;
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      auto &shared = sensors_rxbufs_[ip][session_id];
      if (!shared.empty()) buf = std::move(shared);
      buf.append(data, len);
      auto &meta = sensors_meta_[ip];
      meta.setIp(ip);
      meta.addRxBytes(len);
      dat_frames_before = meta.datFrames();
      ntp_ok_before = meta.ntpOk();
    }

    // Extract fixed-length IMU frames before legacy scanners see binary sample bytes.
    const auto extractImu = [&](size_t start) {
      const bool wide = buf[start + 3] == 'W';
      const bool sample = wide || buf[start + 3] == 'D';
      const size_t length = sample ? 33 : 10;
      if (buf.size() - start < length) {
        imuTail = buf.slice(start, buf.size()-start);
        buf.erase_active(start, imuTail.size());
        return true;
      }
      const auto end = start + length;
      if (buf[end-3] != 'E' || buf[end-2] != 'O' || buf[end-1] != 'F') return false;
      const auto be = [&](size_t pos, size_t count) {
        uint64_t value = 0;
        while (count--) value = (value << 8) | buf[start + pos++];
        return value;
      };
      auto ev = simple_json::object();
      ev["kind"] = "event";
      ev["event"] = sample ? "imu_sample" : "imu_status";
      auto& body = ev["data"] = simple_json::object();
      body["ip"] = ip;
      tag_sensor_session(body, session_id);
      if (sample) {
        body["accel_range_g"] = wide ? 16 : 8;
        body["seq"] = static_cast<double>(be(4,4));
        body["time_us"] = std::to_string(be(8,8));
        size_t pos = 16;
        for (const char* key : {"ax","ay","az","gx","gy","gz","temp"}) {
          body[key] = static_cast<int>(static_cast<int16_t>(be(pos,2)));
          pos += 2;
        }
      } else {
        const int hz = static_cast<int>(be(5,2));
        if (buf[start+4] > 3 || hz > 2000) return false;
        body["status"] = static_cast<int>(buf[start+4]);
        body["hz"] = hz;
      }
      buf.erase_active(start, length);
      if (current_sensor_session(ip) == session_id) push_event(ev);
      return true;
    };

    // The manifest protocol is a framed byte stream.  Consume it before the
    // legacy UUID/DAT scanners so an SD frame can never be mistaken for a
    // normal telemetry packet.
    bool waitingForSdProtocolFrame = false;
    size_t sdScan = 0;
    while (true) {
      const size_t sdStart = find_bytes(buf, sdScan, "SD", 2);
      const size_t imu = find_bytes(buf, sdScan, "IMU", 3);
      if (imu < sdStart && imu + 4 <= buf.size()) {
        const bool known = buf[imu+3] == 'W' || buf[imu+3] == 'D' || buf[imu+3] == 'S';
        sdScan = known && extractImu(imu) ? imu : imu + 1;
        continue;
      }
      if (sdStart == std::string::npos) break;
      std::vector<uint8_t> protocolBytes(buf.bytes.begin() + static_cast<std::ptrdiff_t>(buf.offset + sdStart),
                                         buf.bytes.begin() + static_cast<std::ptrdiff_t>(buf.offset + buf.size()));
      const size_t before = protocolBytes.size();
      sdproto::Frame sdFrame;
      std::string sdError;
      const sdproto::ExtractResult result = sdproto::try_extract_frame(protocolBytes, &sdFrame, &sdError);
      if (result == sdproto::ExtractResult::NeedMore) {
        // A TCP read may contain legacy telemetry bytes before the SD stream.
        // Do not let an incidental "SD" inside those bytes pin the whole
        // receive buffer forever.  Once a complete header is available,
        // try_extract_frame has already checked its version/length/CRC and it
        // is safe to wait for that frame's payload.  With only a partial
        // header, prefer a later candidate if one is already present; it is
        // much more likely to be the actual SD frame boundary.
        if (protocolBytes.size() < sdproto::kHeaderLength) {
          const size_t nextSdStart = find_bytes(buf, sdStart + 1u, "SD", 2);
          if (nextSdStart != std::string::npos) {
            sdScan = nextSdStart;
            continue;
          }
          if (sdStart > 0u) {
            // This is not a frame at the active stream boundary yet.  Let
            // the legacy parser consume any complete DAT/UUID bytes before
            // trying this candidate again on the next recv.
            sdScan = sdStart + 1u;
            continue;
          }
        }
        waitingForSdProtocolFrame = true;
        break;
      }
      if (result == sdproto::ExtractResult::Invalid) {
        sdScan = sdStart + 1u;
        continue;
      }
      if (result != sdproto::ExtractResult::Frame) break;
      const size_t frameLength = before - protocolBytes.size();
      buf.erase_active(sdStart, frameLength);
      sdScan = 0;
      (void)try_handle_sd_protocol_frame(ip, sdFrame);
    }
    if (waitingForSdProtocolFrame) {
      buf.compact_if_needed();
      std::lock_guard<std::mutex> lk(map_mtx_);
      commitBuffer();
      return;
    }

    bool otaActive = false;
    {
      std::lock_guard<std::mutex> lk(ota_mtx_);
      const auto it = ota_sessions_.find(ip);
      otaActive = it != ota_sessions_.end() && it->second.connectionId == session_id && it->second.totalPackets > 0;
    }

    // OTA replies are also a TCP byte stream.  The old direct recv() parsing
    // lost replies when STA0/OTA0/.../EST was split across reads.  Consume
    // complete OTA request frames from the accumulated sensor buffer instead.
    if (otaActive) {
      constexpr char binaryReply[] = "STA0OTA";
      constexpr char nullReply[] = "STA\0OTA";
      size_t scan = 0;
      while (true) {
        const size_t start = find_bytes(buf, scan, "STA", 3);
        if (start == std::string::npos) break;
        const uint8_t* frameData = buf.bytes.data() + buf.offset + start;
        const size_t prefixSize = std::min<size_t>(buf.size() - start, sizeof(binaryReply) - 1);
        if (std::memcmp(frameData, binaryReply, prefixSize) != 0 &&
            std::memcmp(frameData, nullReply, prefixSize) != 0) {
          scan = start + 3;
          continue;  // Other STA frames continue through the regular parser.
        }
        const size_t est = find_bytes(buf, start + 8, "EST", 3);
        if (est == std::string::npos && buf.size() - start < 32) {
          buf.compact_if_needed();
          std::lock_guard<std::mutex> lk(map_mtx_);
          commitBuffer();
          return;
        }
        if (est == std::string::npos || est - start >= 32 ||
            !try_handle_ota(ip, session_id, frameData, est + 3 - start)) {
          scan = start + 3;
          continue;
        }
        buf.erase_active(start, est + 3 - start);
        scan = start;
      }
    }

    bool waitingForCdrfFrame = false;
    size_t cdrfScan = 0;
    while (!otaActive) {
      const size_t start = find_bytes(buf, cdrfScan, "CDRF", 4);
      if (start == std::string::npos) break;
      if (buf.size() < start + 8) {
        waitingForCdrfFrame = (start == 0);
        break;
      }
      const uint16_t version = static_cast<uint16_t>(buf[start + 4]) |
        (static_cast<uint16_t>(buf[start + 5]) << 8);
      const uint16_t totalLength = static_cast<uint16_t>(buf[start + 6]) |
        (static_cast<uint16_t>(buf[start + 7]) << 8);
      if (version != 1 || totalLength != 1684) {
        cdrfScan = start + 1;
        continue;
      }
      if (buf.size() < start + totalLength) {
        waitingForCdrfFrame = (start == 0);
        break;
      }
      const std::vector<uint8_t> frame = buf.slice(start, totalLength);
      if (!try_handle_cpu_drift_status_frame(ip, frame)) {
        cdrfScan = start + 1;
        continue;
      }
      buf.erase_active(start, totalLength);
      cdrfScan = 0;
    }

    if (waitingForCdrfFrame) {
      buf.compact_if_needed();
      {
        std::lock_guard<std::mutex> lk(map_mtx_);
        commitBuffer();
      }
      return;
    }

    // SYNC_TEST 上报：TEST + state(1B) + 4 个大端整数 + EST，共 36 字节。
    // 必须从每个设备的持久 TCP 缓冲中拆帧，不能只解析本次 recv 的 data，
    // 否则 TEST 帧跨 recv 边界时会丢失。
    while (true) {
      const size_t start = find_bytes(buf, 0, "TEST", 4);
      if (start == std::string::npos || buf.size() < start + 36) break;
      if (buf[start + 33] != 'E' || buf[start + 34] != 'S' || buf[start + 35] != 'T' || buf[start + 4] != 1) {
        buf.erase_active(start, 1);
        continue;
      }
      const auto read_be_u64 = [&buf, start](size_t relative) {
        uint64_t value = 0;
        for (size_t i = 0; i < 8; ++i) value = (value << 8) | static_cast<uint64_t>(buf[start + relative + i]);
        return value;
      };
      const uint64_t deviceRaw = read_be_u64(5);
      const uint64_t offsetRaw = read_be_u64(13);
      const uint32_t sourceRaw = (static_cast<uint32_t>(buf[start + 21]) << 24) |
        (static_cast<uint32_t>(buf[start + 22]) << 16) |
        (static_cast<uint32_t>(buf[start + 23]) << 8) |
        static_cast<uint32_t>(buf[start + 24]);
      const uint64_t lastSyncRaw = read_be_u64(25);
      const int64_t deviceTimeUs = static_cast<int64_t>(deviceRaw);
      const int64_t timeOffsetUs = static_cast<int64_t>(offsetRaw);
      const int32_t lastSyncSource = static_cast<int32_t>(sourceRaw);
      const int64_t lastSyncTimeUs = static_cast<int64_t>(lastSyncRaw);
      const int64_t correctedTimeUs = deviceTimeUs + timeOffsetUs;
      // Group SYNC_TEST samples by the corrected whole second.  This key is
      // produced at the backend so cloud/network latency cannot split samples
      // from the same PPS second into different UI groups.
      const int64_t sampleGroupSecond = correctedTimeUs / 1000000LL;
      const int64_t backendReceivedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

      simple_json::Value ev = simple_json::object();
      ev["kind"] = "event";
      ev["event"] = "sync_test_sample";
      ev["data"] = simple_json::object();
      ev["data"]["ip"] = ip;
      ev["data"]["device"] = device_label(ip);
      ev["data"]["uuid6"] = device_label(ip);
      ev["data"]["test_state"] = 1;
      // 微秒时间戳用字符串传输，避免 JSON double 丢失 64 位精度。
      ev["data"]["device_time_us"] = std::to_string(deviceTimeUs);
      ev["data"]["time_offset_us"] = std::to_string(timeOffsetUs);
      ev["data"]["corrected_time_us"] = std::to_string(correctedTimeUs);
      ev["data"]["last_sync_source"] = lastSyncSource;
      ev["data"]["last_sync_time_us"] = std::to_string(lastSyncTimeUs);
      ev["data"]["sample_group_second"] = std::to_string(sampleGroupSecond);
      ev["data"]["backend_received_ms"] = std::to_string(backendReceivedMs);
      push_event(ev);
      buf.erase_active(start, 36);
    }

    // STS3 accepts 168 bytes, 172-byte sample rate, 176-byte GPS and
    // 180-byte time-source/RMT, 184-byte broadcast and 188-byte IR wakeup extensions. Parse them before the
    // legacy STA scanner: STS3 has an explicit version/length and CRC, so a
    // split or coalesced TCP read can be handled without guessing by recv().
    bool waitingForSts3Frame = false;
    size_t sts3Scan = 0;
    while (true) {
      const size_t start = find_bytes(buf, sts3Scan, "STS3", 4);
      if (start == std::string::npos) break;
      if (buf.size() < start + 16u) {
        if (start == 0u) waitingForSts3Frame = true;
        break;
      }
      const uint8_t version = buf[start + 4u];
      const uint16_t totalLength = static_cast<uint16_t>(
          (static_cast<uint16_t>(buf[start + 6u]) << 8) | static_cast<uint16_t>(buf[start + 7u]));
      if (version == 3u && (totalLength == 168u || totalLength == 172u || totalLength == 176u || totalLength == 180u || totalLength == 184u || totalLength == 188u)) {
        if (buf.size() < start + totalLength) {
          if (start == 0u) waitingForSts3Frame = true;
          break;
        }
        const std::vector<uint8_t> frame = buf.slice(start, totalLength);
        if (!try_handle_sts3_status_frame(ip, session_id, frame)) {
          // CRC/field framing failure: resynchronise one byte at a time so a
          // later valid STS3/DAT frame in the same TCP read is not discarded.
          buf.erase_active(start, 1u);
          sts3Scan = 0u;
          continue;
        }
        buf.erase_active(start, totalLength);
        sts3Scan = 0u;
        continue;
      }
      // Unknown STS version: consume a sane declared frame length and report
      // it, otherwise drop one byte and keep searching for the next magic.
      if (totalLength >= 20u && totalLength <= 1024u) {
        if (buf.size() < start + totalLength) {
          if (start == 0u) waitingForSts3Frame = true;
          break;
        }
        sb::Logger::warn(std::string("[STS3] unsupported status version/length ip=") + ip
                         + " version=" + std::to_string(version)
                         + " length=" + std::to_string(totalLength));
        buf.erase_active(start, totalLength);
        sts3Scan = 0u;
        continue;
      }
      sts3Scan = start + 1u;
    }
    if (waitingForSts3Frame) {
      buf.compact_if_needed();
      std::lock_guard<std::mutex> lk(map_mtx_);
      commitBuffer();
      return;
    }

    // SLPC/TSRC/IRWK replies are fixed 19-byte frames but use STA\0 as their success
    // header. Extract them before the legacy 23/41/49-byte STA scanner, and
    // keep partial frames in the per-connection TCP buffer.
    bool waitingForSlpcFrame = false;
    size_t slpcScan = 0;
    while (true) {
      size_t start = std::string::npos;
      for (size_t index = slpcScan; index + 3u < buf.size(); ++index) {
        const bool sta = buf[index] == 'S' && buf[index + 1u] == 'T'
          && buf[index + 2u] == 'A' && buf[index + 3u] == 0x00;
        const bool err = buf[index] == 'E' && buf[index + 1u] == 'R'
          && buf[index + 2u] == 'R' && buf[index + 3u] == 0x00;
        if (sta || err) {
          start = index;
          break;
        }
      }
      if (start == std::string::npos) break;
      if (buf.size() < start + 19u) {
        waitingForSlpcFrame = start == 0u;
        break;
      }
      const bool slpcCommand = buf[start + 4u] == 'S' && buf[start + 5u] == 'L'
        && buf[start + 6u] == 'P' && buf[start + 7u] == 'C';
      const bool tsrcCommand = buf[start + 4u] == 'T' && buf[start + 5u] == 'S'
        && buf[start + 6u] == 'R' && buf[start + 7u] == 'C';
      const bool irwkCommand = buf[start + 4u] == 'I' && buf[start + 5u] == 'R'
        && buf[start + 6u] == 'W' && buf[start + 7u] == 'K';
      if (!slpcCommand && !tsrcCommand && !irwkCommand) {
        slpcScan = start + 1u;
        continue;
      }
      const bool successTail = buf[start + 16u] == 'E' && buf[start + 17u] == 'S' && buf[start + 18u] == 'T';
      const bool errorTail = buf[start + 16u] == 'E' && buf[start + 17u] == 'O' && buf[start + 18u] == 'E';
      if (!successTail && !errorTail) {
        // A complete but malformed candidate must not pin the stream. Drop
        // one byte and continue looking for the next valid frame boundary.
        buf.erase_active(start, 1u);
        slpcScan = 0u;
        continue;
      }
      const std::vector<uint8_t> frame = buf.slice(start, 19u);
      buf.erase_active(start, 19u);
      slpcScan = 0u;
      if (slpcCommand) {
        (void)try_handle_slpc_reply(ip, frame);
      } else if (irwkCommand) {
        uint64_t value = 0;
        for (unsigned i = 0; i < 8; ++i) value |= static_cast<uint64_t>(frame[8 + i]) << (8 * i);
        const bool accepted = frame[0] == 'S' && successTail && value <= 1u;
        const bool rejected = frame[0] == 'E' && errorTail && (value == 1u || value == 2u);
        if (accepted || rejected) {
          const std::string message = std::string("[IRWK] ") + ip + (accepted
              ? (value ? " 设备确认红外唤醒已开启" : " 设备确认红外唤醒已关闭")
              : (value == 1u ? " 设备拒绝红外唤醒参数" : " 保存红外唤醒配置失败，原配置保持不变"));
          sb::Logger::info(message);
          simple_json::Value ev = simple_json::object();
          ev["kind"] = "event"; ev["event"] = "ir_wakeup_result"; ev["data"] = simple_json::object();
          ev["data"]["ip"] = ip; ev["data"]["success"] = accepted;
          if (accepted) ev["data"]["ir_wakeup_enabled"] = value != 0u;
          else ev["data"]["error_code"] = static_cast<int>(value);
          ev["data"]["message"] = message;
          push_event(ev);
        } else {
          sb::Logger::warn("[IRWK] malformed reply ip=" + ip);
        }
      } else {
        uint64_t value = 0;
        for (unsigned i = 0; i < 8; ++i) value |= static_cast<uint64_t>(frame[8 + i]) << (8 * i);
        const bool accepted = frame[0] == 'S' && successTail && value <= 15u;
        const bool rejected = frame[0] == 'E' && errorTail && value == 1u;
        if (accepted || rejected) {
          const std::string message = std::string("[TSRC] ") + ip + (accepted
              ? " 设备已设置授时来源开关，mask=" + std::to_string(value)
              : " 设备拒绝授时开关参数，允许值为0～15");
          sb::Logger::info(message);
          simple_json::Value ev = simple_json::object();
          ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
          ev["data"]["ip"] = ip; ev["data"]["text"] = message;
          push_event(ev);
        } else {
          sb::Logger::warn("[TSRC] malformed reply ip=" + ip);
        }
      }
    }
    if (waitingForSlpcFrame) {
      buf.compact_if_needed();
      std::lock_guard<std::mutex> lk(map_mtx_);
      commitBuffer();
      return;
    }

    // UUID readback can arrive alongside a packet request or a reboot.
    {
      while (true) {
        size_t start = find_bytes(buf, 0, "UUID", 4);
        if (start == std::string::npos) break;
        if (buf.size() < start + 39) {
          buf.consume(start);
          break;
        }
        std::string full_hex, suffix6;
        std::string uuidDisplay;
        if (uuidproto::parse_reply(buf.bytes.data() + (std::ptrdiff_t)(buf.offset + start), 39, full_hex, suffix6, &uuidDisplay)) {
          if (current_sensor_session(ip) != session_id) return;
          bool duplicateUuid = false;
          const std::string normalizedFull = normalize_uuid_hex_for_transport(full_hex);
          {
            std::lock_guard<std::mutex> mapLock(map_mtx_);
            const auto it = sensors_meta_.find(ip);
            duplicateUuid = it != sensors_meta_.end() && it->second.hasUuid()
                && normalize_uuid_hex_for_transport(it->second.uuidFull()) == normalizedFull;
          }
          if (!record_sensor_uuid(ip, full_hex, session_id)) return;
          clear_uuid_task(ip, session_id);
          if (duplicateUuid) {
            sb::Logger::info(std::string("[sensors] uuid read back for ") + ip + ": " + suffix6);
          } else {
            sb::Logger::info(std::string("[sensors] uuid updated for ") + ip + ": " + suffix6);
            if (auto_ntp_after_uuid_enabled_.load()) schedule_ntp_task(ip, ntp_initial_delay_ms_.load(), session_id);
          }
          simple_json::Value ev2 = simple_json::object();
          ev2["kind"] = "event"; ev2["event"] = "sensor_uuid"; ev2["data"] = simple_json::object();
          ev2["data"]["ip"] = ip; ev2["data"]["uuid_full"] = full_hex; ev2["data"]["uuid_suffix"] = suffix6;
          tag_sensor_session(ev2["data"], session_id);
          if (!uuidDisplay.empty()) ev2["data"]["uuid_display"] = uuidDisplay;
          push_event(ev2);
        }
        buf.erase_active(start, 39);
      }

    }
    if (!otaActive) {
      size_t staScan = 0;
      while (true) {
        size_t start = std::string::npos;
        for (size_t index = staScan; index + 3 < buf.size(); ++index) {
          if (buf[index] == 'S' && buf[index + 1] == 'T' && buf[index + 2] == 'A' && buf[index + 3] == 0x00) {
            start = index;
            break;
          }
        }
        if (start == std::string::npos) break;
        // 新状态字帧长度为23字节；旧固件仍使用41字节状态帧。
        if (buf.size() >= start + 49 &&
            buf[start + 46] == 'E' && buf[start + 47] == 'S' && buf[start + 48] == 'T') {
          const std::vector<uint8_t> frame = buf.slice(start, 49);
          if (!try_handle_sta_status_frame(ip, session_id, frame)) {
            staScan = start + 1;
            continue;
          }
          buf.erase_active(start, 49);
          staScan = 0;
          continue;
        }
        if (buf.size() >= start + 23 &&
            buf[start + 20] == 'E' && buf[start + 21] == 'S' && buf[start + 22] == 'T') {
          const std::vector<uint8_t> frame = buf.slice(start, 23);
          if (!try_handle_sta_status_frame(ip, session_id, frame)) {
            staScan = start + 1;
            continue;
          }
          buf.erase_active(start, 23);
          staScan = 0;
          continue;
        }
        if (buf.size() < start + 41) {
          buf.consume(start);
          break;
        }
        if (!(buf[start + 38] == 'E' && buf[start + 39] == 'S' && buf[start + 40] == 'T')) {
          staScan = start + 1;
          continue;
        }
        const std::vector<uint8_t> frame = buf.slice(start, 41);
        if (!try_handle_sta_status_frame(ip, session_id, frame)) {
          staScan = start + 1;
          continue;
        }
        buf.erase_active(start, 41);
        staScan = 0;
      }
    }

    size_t dat_scan = 0;
    while (true) {
      size_t head = find_bytes(buf, dat_scan, "DAT", 3);
      if (head == std::string::npos) break;
      std::vector<uint8_t> frame;
      size_t frame_end = 0;
      if (buf.size() < head + 59) {
        buf.consume(head);
        consumed = 0;
        break;
      }

      // DAT payload is arbitrary binary and may naturally contain the bytes
      // "EST" or "EOF".  Prefer the header's total_size so those sample bytes
      // cannot split a valid frame, and avoid rescanning a multi-megabyte
      // payload on every recv chunk.  Tail scanning is recovery-only for
      // legacy/corrupt frames with an unusable length field.
      const uint32_t size_flag1 = dat_le32_at(buf, head + 35);
      const bool hasFlag2Header = buf.size() >= head + 77;
      const uint32_t size_flag2 = hasFlag2Header ? dat_le32_at(buf, head + 36) : 0u;
      int score1 = 2;
      int score2 = -100;
      const uint8_t float1 = buf[head + 55];
      if (dat_has_supported_float_num(float1)) score1 += 2;
      if (size_flag1 >= 59u && size_flag1 <= 4u * 1024u * 1024u) score1 += 1;
      if (size_flag1 > 0u && head + static_cast<size_t>(size_flag1) <= buf.size()) score1 += 1;
      if (hasFlag2Header) {
        score2 = 0;
        const uint32_t pps_flag = dat_le32_at(buf, head + 56);
        const uint8_t float2 = buf[head + 76];
        if (pps_flag <= 3u) score2 += 3; else score2 -= 4;
        if (dat_has_supported_float_num(float2)) score2 += 2;
        if (size_flag2 >= 80u && size_flag2 <= 4u * 1024u * 1024u) score2 += 1;
        if (size_flag2 > 0u && head + static_cast<size_t>(size_flag2) <= buf.size()) score2 += 1;
        if (dat_tag_byte_looks_like_flag2(buf[head + 3])) score2 += 1;
      } else if (size_flag1 >= 80u) {
        // Wait for enough header bytes to distinguish flag1 from flag2.
        buf.consume(head);
        consumed = 0;
        break;
      }

      const bool use_flag2 = score2 > score1;
      const uint32_t total_size = use_flag2 ? size_flag2 : size_flag1;
      const uint32_t min_size = use_flag2 ? 80u : 59u;
      if (total_size >= min_size && total_size <= 4u * 1024u * 1024u) {
        frame_end = head + static_cast<size_t>(total_size);
        if (frame_end > buf.size()) {
          buf.consume(head);
          consumed = 0;
          break;
        }
        frame = buf.slice(head, static_cast<size_t>(total_size));
      } else {
        size_t tail = std::string::npos;
        const size_t scanEnd = std::min(buf.size(), head + 4u * 1024u * 1024u);
        for (size_t i = head + 3; i + 2 < scanEnd; ++i) {
          const bool eof = (buf[i] == 'E' && buf[i+1] == 'O' && buf[i+2] == 'F');
          const bool est = (buf[i] == 'E' && buf[i+1] == 'S' && buf[i+2] == 'T');
          if (eof || est) { tail = i; break; }
        }
        if (tail == std::string::npos) {
          if (buf.size() - head < 4u * 1024u * 1024u) {
            buf.consume(head);
            consumed = 0;
            break;
          }
          dat_scan = head + 3;
          consumed = dat_scan;
          continue;
        }
        frame_end = tail + 3;
        frame = buf.slice(head, frame_end - head);
      }

      consumed = frame_end;
      dat_scan = consumed;
      ++frames_extracted;

      // The raw history is needed by normal TCP/UI capture. During an SD
      // upload the complete DAT frame is already going straight to disk, so
      // keeping a second 8 MiB copy only adds memory bandwidth and locking.
      bool sdArmed = false;
      {
        std::lock_guard<std::mutex> lk(sd_mtx_);
        auto itSD = sd_sessions_.find(ip);
        sdArmed = (itSD != sd_sessions_.end()
                   && (itSD->second.pending || itSD->second.active));
      }
      const auto cacheNormalDatFrame = [&]() {
        try {
          std::lock_guard<std::mutex> lk(raw_data_mtx_);
          auto &raw = raw_device_data_[ip];
          raw.frames.emplace_back(frame);
          raw.bytes += frame.size();
          const size_t capBytes = 8u * 1024u * 1024u;
          // Drop whole oldest frames.  Erasing bytes from the front of one
          // contiguous 8 MiB vector moved almost the entire buffer for every
          // subsequent packet after the cap was reached.
          while (raw.bytes > capBytes && raw.frames.size() > 1u) {
            raw.bytes -= raw.frames.front().size();
            raw.frames.pop_front();
          }
        } catch(...) { }
      };
      if (!sdArmed) cacheNormalDatFrame();

      DatFrameLayout layout = inspect_dat_frame(frame);
      std::string frame_uuid6 = dat_frame_uuid_suffix(frame, layout);

      auto has_upload_marker = [&](const std::string& ipAddr, const std::string& u6)->bool{
        try{
          std::filesystem::path p1 = std::string("SD_data/.upload_ip_") + ipAddr + ".flag";
          if (std::filesystem::exists(p1)) return true;
          if (!u6.empty()){
            std::filesystem::path p2 = std::string("SD_data/.upload_uuid_") + u6 + ".flag";
            if (std::filesystem::exists(p2)) return true;
          }
        }catch(...){ }
        return false;
      };

      bool shouldSave = sdArmed || has_upload_marker(ip, frame_uuid6);
      if (shouldSave) {
        // The connection may have been replaced after sdArmed was sampled.
        // Re-check immediately before opening/writing the SD stream so an old
        // queued frame falls back to normal DAT handling after reconnect.
        bool sessionStillArmed = false;
        {
          std::lock_guard<std::mutex> lk(sd_mtx_);
          const auto it = sd_sessions_.find(ip);
          if (it != sd_sessions_.end()) {
            const auto& session = it->second;
            sessionStillArmed = (session.pending || session.active)
                && (session.connection_session_id == 0
                    || session.connection_session_id == session_id);
          }
        }
        if (!sessionStillArmed) {
          if (sdArmed) cacheNormalDatFrame();
          if (!layout.valid) continue;
          if (layout.float_num == 0x18) {
            try_handle_dat24_frame(ip, frame, true, session_id);
          } else {
            try_handle_dat18_frame(ip, frame, true, session_id);
          }
          continue;
        }
        // Serialize only this device's file state.  Other devices can keep
        // parsing and writing while this device's filesystem call is slow.
        const auto sdIoMutex = sd_io_mutex_for(ip);
        std::unique_lock<std::mutex> sdIoLock(*sdIoMutex);
        bool sessionStillArmedAfterIo = false;
        {
          std::lock_guard<std::mutex> lk(sd_mtx_);
          const auto it = sd_sessions_.find(ip);
          if (it != sd_sessions_.end()) {
            const auto& session = it->second;
            sessionStillArmedAfterIo = (session.pending || session.active)
                && (session.connection_session_id == 0
                    || session.connection_session_id == session_id);
          }
        }
        if (!sessionStillArmedAfterIo) {
          sdIoLock.unlock();
          if (sdArmed) cacheNormalDatFrame();
          if (!layout.valid) continue;
          if (layout.float_num == 0x18) {
            try_handle_dat24_frame(ip, frame, true, session_id);
          } else {
            try_handle_dat18_frame(ip, frame, true, session_id);
          }
          continue;
        }
        const std::string frameYmd = dat_frame_ymd(frame);
        const std::filesystem::path dateDir = std::filesystem::path("data") / frameYmd;
        const std::string dateDirKey = dateDir.string();
        std::string sessionPath;
        std::string sessionUuid6;
        bool uuidUnknown = true;
        bool createDateDir = false;
        std::string metaUuid6;
        {
          std::lock_guard<std::mutex> metaLk(map_mtx_);
          auto metaIt = sensors_meta_.find(ip);
          if (metaIt != sensors_meta_.end()) metaUuid6 = metaIt->second.uuidSuffix(6);
        }
        {
          std::lock_guard<std::mutex> lk(sd_mtx_);
          auto &sess = sd_sessions_[ip];
          // Receiving the first DAT frame is itself authoritative proof that
          // upload has started.  Promote the pre-armed session immediately so
          // saving never depends on dialog creation or confirmation ordering.
          if (sess.pending) {
            sess.pending = false;
            sess.active = true;
            sess.finished = false;
            sess.last_progress_at = std::chrono::steady_clock::now();
            sess.progress_stall_reported = false;
          }
          if (sess.connection_session_id == 0) sess.connection_session_id = session_id;
          if (sess.uuid6.empty() && !metaUuid6.empty()) sess.uuid6 = metaUuid6;
          if ((sess.uuid6.empty() || sess.uuid6 == "000000") && !frame_uuid6.empty()) sess.uuid6 = frame_uuid6;
          sessionUuid6 = sess.uuid6;
          uuidUnknown = (sessionUuid6.empty() || sessionUuid6 == "000000");
          if (sess.path.empty()) {
            const std::string finalPath = (dateDir / ((uuidUnknown ? std::string("000000") : sessionUuid6) + "_" + frameYmd + ".dat")).string();
            const std::string tmpPath = (dateDir / (std::string("_tmp_ip_") + ip + "_" + frameYmd + ".dat")).string();
            sess.path = uuidUnknown ? tmpPath : finalPath;
          }
          if (sess.prepared_directory != dateDirKey) {
            sess.prepared_directory = dateDirKey;
            sess.directory_ready = false;
          }
          createDateDir = !sess.directory_ready;
          sessionPath = sess.path;
        }

        bool writeOk = false;
        bool publishStats = false;
        try {
          if (createDateDir) {
            std::error_code ec;
            std::filesystem::create_directories(dateDir, ec);
            if (!ec) {
              std::lock_guard<std::mutex> lk(sd_mtx_);
              auto it = sd_sessions_.find(ip);
              if (it != sd_sessions_.end() && it->second.prepared_directory == dateDirKey) {
                it->second.directory_ready = true;
              }
            }
          }
          if (!uuidUnknown && !sessionUuid6.empty()) {
            const std::string finalPath = (dateDir / (sessionUuid6 + "_" + frameYmd + ".dat")).string();
            const std::string legacy000 = (std::filesystem::path("SD_data") / (std::string("000000_") + frameYmd + ".dat")).string();
            const std::string tmpPath = (dateDir / (std::string("_tmp_ip_") + ip + "_" + frameYmd + ".dat")).string();
            std::ofstream* oldStream = nullptr;
            {
              std::lock_guard<std::mutex> lk(sd_mtx_);
              auto it = sd_sessions_.find(ip);
              if (it != sd_sessions_.end() && it->second.stream.is_open() && it->second.path != finalPath) {
                oldStream = &it->second.stream;
              }
            }
            if (oldStream) {
              oldStream->flush();
              oldStream->close();
            }
            if (std::filesystem::exists(legacy000)) {
              if (!std::filesystem::exists(finalPath)) {
                std::filesystem::rename(legacy000, finalPath);
              } else {
                std::ifstream in(legacy000, std::ios::binary);
                std::ofstream out(finalPath, std::ios::binary | std::ios::app);
                out << in.rdbuf();
                in.close();
                out.close();
                std::filesystem::remove(legacy000);
              }
            }
            if (std::filesystem::exists(tmpPath)) {
              if (!std::filesystem::exists(finalPath)) {
                std::filesystem::rename(tmpPath, finalPath);
              } else {
                std::ifstream in(tmpPath, std::ios::binary);
                std::ofstream out(finalPath, std::ios::binary | std::ios::app);
                out << in.rdbuf();
                in.close();
                out.close();
                std::filesystem::remove(tmpPath);
              }
            }
            if (sessionPath != finalPath) {
              std::lock_guard<std::mutex> lk(sd_mtx_);
              auto &sess = sd_sessions_[ip];
              sess.uuid6 = sessionUuid6;
              sess.path = finalPath;
              sess.upload_marker_written = false;
              sessionPath = finalPath;
            }
          } else {
            const std::string tmpPath = (dateDir / (std::string("_tmp_ip_") + ip + "_" + frameYmd + ".dat")).string();
            if (sessionPath != tmpPath) {
              std::ofstream* oldStream = nullptr;
              {
                std::lock_guard<std::mutex> lk(sd_mtx_);
                auto &sess = sd_sessions_[ip];
                if (sess.stream.is_open()) {
                  oldStream = &sess.stream;
                }
                sess.path = tmpPath;
                sessionPath = tmpPath;
              }
              if (oldStream) {
                oldStream->flush();
                oldStream->close();
              }
            }
          }

          bool firstWriteFailure = false;
          bool needIpMarker = false;
          bool needMarker = false;
          const std::string fileMarkerPath = sd_file_upload_marker_path(ip, frameYmd).string();
          bool needFileMarker = false;
          constexpr std::uintmax_t kSdWriteSafetyMargin = 64u * 1024u;
          const std::uintmax_t requiredBytes = static_cast<std::uintmax_t>(frame.size()) + kSdWriteSafetyMargin;
          std::uintmax_t availableBytes = 0;
          bool diskSpaceKnown = false;
          bool diskFull = false;
          const auto now = std::chrono::steady_clock::now();
          SdUploadSession* sessPtr = nullptr;
          std::string pathForWrite;
          bool pathChanged = false;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            auto &sess = sd_sessions_[ip];
            sessPtr = &sess;
            if (!sessionUuid6.empty()) sess.uuid6 = sessionUuid6;
            if (sess.path != sessionPath) {
              sess.path = sessionPath;
              sess.bytes_since_flush = 0;
              sess.bytes_since_space_check = 0;
              sess.available_bytes = 0;
              sess.disk_space_known = false;
              sess.last_flush_at = now;
              sess.last_space_check_at = std::chrono::steady_clock::time_point{};
              pathChanged = true;
            }
            pathForWrite = sess.path;
          }
          auto &sess = *sessPtr;
          if (pathChanged && sess.stream.is_open()) {
            sess.stream.flush();
            sess.stream.close();
          }

          bool checkSpace = false;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            checkSpace = !sess.disk_space_known
                || sess.bytes_since_space_check >= kSdFastSpaceCheckBytes
                || now - sess.last_space_check_at >= kSdFastSpaceCheckInterval;
          }
          if (checkSpace) {
            std::error_code spaceEc;
            const auto spaceInfo = std::filesystem::space(dateDir, spaceEc);
            if (!spaceEc) {
              std::lock_guard<std::mutex> lk(sd_mtx_);
              sess.disk_space_known = true;
              sess.available_bytes = spaceInfo.available;
              sess.bytes_since_space_check = 0;
              sess.last_space_check_at = now;
            }
          }
          bool flushNow = false;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            diskSpaceKnown = sess.disk_space_known;
            availableBytes = sess.available_bytes;
            diskFull = diskSpaceKnown && availableBytes < requiredBytes;
            flushNow = sess.bytes_since_flush + frame.size() >= kSdFastFlushBytes
                  || now - sess.last_flush_at >= kSdFastFlushInterval;
          }
          if (!diskFull && !sess.stream.is_open()) {
            sess.stream.clear();
            sess.stream.open(pathForWrite, std::ios::binary | std::ios::app);
          }
          if (!diskFull && sess.stream.is_open()) {
            sess.stream.write(reinterpret_cast<const char*>(frame.data()), (std::streamsize)frame.size());
            if (flushNow) sess.stream.flush();
            writeOk = sess.stream.good();
            if (writeOk) {
              std::lock_guard<std::mutex> lk(sd_mtx_);
              if (flushNow) {
                sess.bytes_since_flush = 0;
                sess.last_flush_at = now;
              } else {
                sess.bytes_since_flush += frame.size();
              }
            }
          }

          if (!writeOk && !diskFull) {
              // A long-running ofstream can become bad after a transient disk
              // or handle error.  Reopen it and retry the current complete DAT
              // frame once.  A possible partial prefix is preferable to losing
              // the frame: the DAT scanner can resynchronise at the next header.
            if (sess.stream.is_open()) sess.stream.close();
            sess.stream.clear();
            sess.stream.open(pathForWrite, std::ios::binary | std::ios::app);
            if (sess.stream.is_open()) {
              sess.stream.write(reinterpret_cast<const char*>(frame.data()), (std::streamsize)frame.size());
              sess.stream.flush();
              writeOk = sess.stream.good();
              if (writeOk) {
                std::lock_guard<std::mutex> lk(sd_mtx_);
                sess.bytes_since_flush = 0;
                sess.last_flush_at = now;
              }
            }
          }

          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            if (writeOk) {
              needIpMarker = (sess.packets == 0);
              sess.packets += 1;
              sess.bytes += (uint64_t)frame.size();
              sess.last_progress_at = now;
              sess.progress_stall_reported = false;
              sess.bytes_since_space_check += frame.size();
              if (sess.disk_space_known) {
                sess.available_bytes = sess.available_bytes >= frame.size()
                    ? sess.available_bytes - frame.size() : 0;
              }
              needMarker = (!sess.upload_marker_written && !sess.uuid6.empty() && sess.uuid6 != "000000");
              if (needMarker) sess.upload_marker_written = true;
              needFileMarker = (sess.file_markers_written.find(fileMarkerPath) == sess.file_markers_written.end());
              publishStats = (sess.last_stats_at.time_since_epoch().count() == 0
                  || now - sess.last_stats_at >= kSdFastStatsInterval);
              if (publishStats) sess.last_stats_at = now;
            } else {
              ++sess.write_failures;
              firstWriteFailure = (sess.write_failures == 1);
            }
          }
          if (!writeOk) {
            if (sess.stream.is_open()) sess.stream.close();
            sess.stream.clear();
          }
          if (writeOk && needIpMarker) {
            // This marker makes the active upload recoverable if the backend is
            // restarted while the device continues transmitting.
            std::ofstream mk(std::string("SD_data/.upload_ip_") + ip + ".flag", std::ios::binary);
            if (mk) { mk << "upload"; mk.close(); }
          }
          if (writeOk && needMarker) {
            std::ofstream mk(std::string("SD_data/.upload_uuid_") + sessionUuid6 + ".flag", std::ios::binary);
            if (mk) { mk << "upload"; mk.close(); }
          }
          if (writeOk && needFileMarker) {
            // Keep a per-device/per-date marker so every output file can be
            // associated with its source device during recovery or diagnosis.
            std::ofstream mk(fileMarkerPath, std::ios::binary | std::ios::trunc);
            if (mk) {
              mk << sessionPath << "\n";
              mk.close();
              if (mk.good()) {
                std::lock_guard<std::mutex> lk(sd_mtx_);
                auto it = sd_sessions_.find(ip);
                if (it != sd_sessions_.end()) it->second.file_markers_written.insert(fileMarkerPath);
              }
            }
          }
          if (!writeOk && firstWriteFailure) {
            try {
              // The legacy path has no manifest temp file of its own, but it
              // can still leave upload marker/cache files behind.  Abort only
              // this device's session, salvage complete DAT frames, then
              // remove the handled cache files before reporting the failure.
              recover_sd_upload_temp_files_for_device(ip, std::string(), 0,
                                                      "after_write_failure=legacy");
            } catch (...) {
              publish_sd_upload_log(ip, "TEMP_RECOVER",
                                    "reason=after_write_failure recovery_exception=1",
                                    0, 0, true);
            }
            try {
              // A write can fail even when the preflight check succeeded
              // (another process may have consumed the remaining space).
              // Recheck so the operator receives an explicit disk-full reason.
              std::error_code spaceEc;
              const auto spaceInfo = std::filesystem::space(dateDir, spaceEc);
              if (!spaceEc) {
                diskSpaceKnown = true;
                availableBytes = spaceInfo.available;
                if (availableBytes < requiredBytes) diskFull = true;
              }
              const std::string reason = diskFull ? "disk_full" : "write_failed";
              simple_json::Value writeError = simple_json::object();
              writeError["kind"] = "event";
              writeError["event"] = "sd_upload_write_error";
              writeError["data"] = simple_json::object();
              writeError["data"]["ip"] = ip;
              writeError["data"]["uuid_suffix"] = sessionUuid6;
              writeError["data"]["path"] = sessionPath;
              writeError["data"]["reason"] = reason;
              writeError["data"]["required_bytes"] = static_cast<double>(requiredBytes);
              writeError["data"]["available_bytes"] = diskSpaceKnown
                  ? static_cast<double>(availableBytes) : -1.0;
              push_event(writeError);

              simple_json::Value ev = simple_json::object();
              ev["kind"] = "event";
              ev["event"] = "status_line";
              ev["data"] = simple_json::object();
              ev["data"]["text"] = std::string("[SD][严重] ")
                  + (diskFull ? "本地磁盘空间不足，DAT 无法写入：" : "DAT 写入失败（已自动重试）：")
                  + device_label(ip) + "，目标文件=" + sessionPath
                  + (diskSpaceKnown ? "，剩余字节=" + std::to_string(availableBytes) : std::string());
              push_event(ev);
              sb::Logger::error(std::string("[SD] DAT write failed, reason=") + reason
                  + ", ip=" + ip + ", path=" + sessionPath
                  + (diskSpaceKnown ? ", available=" + std::to_string(availableBytes) : std::string()));
            } catch(...) { }
          }
        } catch(...) { }

        if (publishStats || !writeOk) publish_sd_upload_stats();
        continue;
      }

      if (!layout.valid) continue;
      if (layout.float_num == 0x18) {
        try_handle_dat24_frame(ip, frame, true, session_id);
      } else {
        try_handle_dat18_frame(ip, frame, true, session_id);
      }
    }

    if (consumed > 0) buf.consume(consumed);

    const size_t kBufMax = 65536;
    const size_t kKeepTail = 32768;
    if (buf.size() > kBufMax) {
      buf.keep_tail(kKeepTail);
    }

    buf.compact_if_needed();

    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      if (current_sensor_session(ip) != session_id) return;
      commitBuffer();
      if (frames_extracted > 0) {
        auto &meta = sensors_meta_[ip];
        for (size_t i = 0; i < frames_extracted; ++i) meta.incDatFrame();
      }
    }
    bufferCommitted = true;

    bool sdTransferActive = false;
    bool sdManifestTransferActive = false;
    {
      std::lock_guard<std::mutex> lk(sd_mtx_);
      auto it = sd_sessions_.find(ip);
      sdTransferActive = (it != sd_sessions_.end() && (it->second.pending || it->second.active));
      sdManifestTransferActive = (it != sd_sessions_.end() && it->second.manifest_mode
                                  && (it->second.pending || it->second.active));
    }
    if (auto_ntp_after_uuid_enabled_.load() && !sdTransferActive && dat_frames_before == 0 && frames_extracted > 0 && !ntp_ok_before) {
      schedule_ntp_task(ip, ntp_initial_delay_ms_.load(), session_id);
    }

    if (should_publish_device_stats(ip, false)) publish_device_stats();

    // During SD transfer the DAT payload has already been handled above.
    // Keep only upload control/error confirmations on this hot path; normal
    // TCP reception retains the complete decoder set below unchanged.
    if (sdTransferActive && !sdManifestTransferActive) {
      // The manifest stream is binary.  Never run the legacy STA/FILE/ERR0
      // text scanners over DATA_PACKET payloads: arbitrary file bytes can
      // contain those strings and accidentally reset or finish the upload.
      (void)try_handle_cmd_error(ip, (const char*)data, (int)len);
      (void)try_handle_file_confirm(ip, (const char*)data, (int)len);
    } else if (!sdManifestTransferActive) {
      (void)try_handle_pps_status19(ip, data, len);
      (void)try_handle_pps_time19(ip, data, len);
      (void)try_handle_gps_timeoffset19(ip, data, len);
      (void)try_handle_ntp(ip, data, len);
      (void)try_handle_sync_result(ip, data, len);
      (void)try_handle_bat(ip, data, len);
      (void)try_handle_cfg(ip, data, len);
      (void)try_handle_version(ip, session_id, data, len);
      (void)try_handle_timeoffset(ip, data, len);
      (void)try_forward_sta_uwb_raw(ip, data, len);
      (void)try_handle_sta_uwb(ip, data, len);
      (void)try_handle_pps(ip, data, len);
      (void)try_handle_gain(ip, data, len);
      (void)try_handle_uwb_measure_feedback(ip, (const char*)data, (int)len);
      (void)try_handle_cmd_error(ip, (const char*)data, (int)len);
      (void)try_handle_file_confirm(ip, (const char*)data, (int)len);
    }
  }catch(const std::exception& e){
    sb::Logger::exception("[rx_handle_sensors_bytes]", e);
    publish_sd_upload_log(ip, "PARSER_ERROR", e.what(), 0, 0, true);
    if (!bufferCommitted) {
      try {
        if (consumed > 0) buf.consume(consumed);
        buf.compact_if_needed();
        std::lock_guard<std::mutex> lk(map_mtx_);
        commitBuffer();
        auto &meta = sensors_meta_[ip];
        for (size_t i = 0; i < frames_extracted; ++i) meta.incDatFrame();
      } catch(...) { sb::Logger::error("[rx_handle_sensors_bytes] failed to preserve parser buffer"); }
    }
  }
  catch(...){
    sb::Logger::error("[rx_handle_sensors_bytes] unknown exception");
    publish_sd_upload_log(ip, "PARSER_ERROR", "unknown exception", 0, 0, true);
    if (!bufferCommitted) {
      try {
        if (consumed > 0) buf.consume(consumed);
        buf.compact_if_needed();
        std::lock_guard<std::mutex> lk(map_mtx_);
        commitBuffer();
        auto &meta = sensors_meta_[ip];
        for (size_t i = 0; i < frames_extracted; ++i) meta.incDatFrame();
      } catch(...) { sb::Logger::error("[rx_handle_sensors_bytes] failed to preserve parser buffer"); }
    }
  }
}

bool SplitBackendServer::try_handle_uwb_measure_feedback(const std::string& ip, const char* buf, int len){
  if (!buf || len < 19) return false;
  bool matched = false;
  try{
    for (int i = 0; i + 19 <= len; ++i) {
      const char* base = buf + i;
      if (!(base[0] == 'A' && base[1] == 'T' && base[2] == '+' && base[3] == 0x00)) continue;
      if (!(base[16] == 'E' && base[17] == 'A' && base[18] == 'T')) continue;

      std::string cmd;
      if (base[4] == 'E' && base[5] == 'R' && base[6] == 'R' && (base[7] == 0x00 || base[7] == 0x01)) {
        cmd = (base[7] == 0x00) ? "ERR0" : "ERR1";
      } else if (base[4] == 'E' && base[5] == 'N' && base[6] == 'D' && base[7] == 0x00) {
        cmd = "END0";
      } else {
        continue;
      }

      bool zeroPara = true;
      for (int paraIndex = 8; paraIndex < 16; ++paraIndex) {
        if (static_cast<unsigned char>(base[paraIndex]) != 0x00) {
          zeroPara = false;
          break;
        }
      }
      if (!zeroPara) continue;

      std::ostringstream hexOss;
      hexOss << std::uppercase << std::hex << std::setfill('0');
      for (int byteIndex = 0; byteIndex < 19; ++byteIndex) {
        if (byteIndex) hexOss << ' ';
        hexOss << std::setw(2) << static_cast<unsigned int>(static_cast<unsigned char>(base[byteIndex]));
      }

      const std::string device = device_label(ip);
      std::string message;
      if (cmd == "ERR0") {
        message = "从机 " + device + " 发送内容：此次测距失败";
      } else if (cmd == "END0") {
        message = "主机 " + device + " 发送内容：此次测距结束";
      } else {
        message = "主机 " + device + " 发送内容：此次测距失败";
      }

      try{
        simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="uwb_measure_feedback"; ev["data"]=simple_json::object();
        ev["data"]["ip"] = ip;
        ev["data"]["device"] = device_label(ip);
        ev["data"]["cmd"] = cmd;
        ev["data"]["hex"] = hexOss.str();
        ev["data"]["text"] = message;
        push_event(ev);
      }catch(...){ }

      matched = true;
      i += 18;
    }
  }catch(...){ }
  return matched;
}

// 解析设备错误上报：以 "ERR0" 开头，后接最多8字节参数；
// 同时兼容旧式 "STA? ERR0 <8B> EST"
bool SplitBackendServer::try_handle_cmd_error(const std::string& ip, const char* buf, int len){
  if (len < 19) return false;
  try{
    const unsigned char* b = reinterpret_cast<const unsigned char*>(buf);
    const int n = len;
    std::string raw_key, desc;
    bool matched = match_err0_frame_bytes(b, n, raw_key, desc);
    if (!matched) return false;
    // UUID 后缀（若有）
    std::string u6; {
      std::lock_guard<std::mutex> lk(map_mtx_);
      auto it = sensors_meta_.find(ip); if (it!=sensors_meta_.end() && it->second.hasUuid()) u6 = it->second.uuidSuffix(6);
    }
    // 时间戳
#ifdef _WIN32
    std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_s(&tm_buf, &now_t);
#else
    std::time_t now_t = std::time(nullptr); std::tm tm_buf{}; localtime_r(&now_t, &tm_buf);
#endif
    char ts[32]{}; std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
    // 后端日志输出（便于离线排查）
    try{
      std::string disp = u6.empty()? ip : u6;
      std::ostringstream oss; oss << "[ERR0] " << ts << " " << disp << " | " << desc << " (" << raw_key << ")";
      sb::Logger::info(oss.str());
    }catch(...){ }
    // 推送到 UI
    try{
      simple_json::Value ev = simple_json::object();
      ev["kind"] = "event"; ev["event"] = "cmd_error"; ev["data"] = simple_json::object();
      ev["data"]["ip"] = ip; ev["data"]["uuid_suffix"] = u6; ev["data"]["time"] = ts; ev["data"]["message"] = desc; ev["data"]["raw_key"] = raw_key;
      push_event(ev);
    }catch(...){ }
    return true;
  }catch(...){ }
  return false;
}

// 解析设备侧确认帧："STA0 FILE <8B> EST"，其中第一个参数字节为 code：0x01 开启，0x00 结束
bool SplitBackendServer::try_handle_file_confirm(const std::string& ip, const char* buf, int len){
  if (len < 19) return false;
  try{
    // FILE 0 (delete SD data) can return a zero-valued STA0/FILE frame. It is
    // not an upload handshake. Only accept upload confirmations after the
    // explicit AT+FILE 0x1FFF path has pre-armed a session.
    {
      std::lock_guard<std::mutex> lk(sd_mtx_);
      const auto it = sd_sessions_.find(ip);
      if (it == sd_sessions_.end() || !(it->second.pending || it->second.active)) {
        return false;
      }
    }
    const auto sdIoMutex = sd_io_mutex_for(ip);
    std::unique_lock<std::mutex> sdIoLock(*sdIoMutex);
    for (size_t offset = 0; offset + 19 <= static_cast<size_t>(len); ++offset) {
      int staDigit = -1;
      if (match_sd_cmd_confirm_frame(buf, len, offset, staDigit)) {
        if (staDigit == 0) {
          bool wasActive = false;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            auto &sess = sd_sessions_[ip];
            wasActive = sess.active;
            // Start confirmations may arrive after one or more DAT frames, or
            // may be repeated.  The session was already reset by prearm, so a
            // confirmation must only change state and must never discard the
            // path/counters of data that has already been written.
            sess.pending = false;
            sess.active = true;
            sess.finished = false;
          }
          if (!wasActive) {
            try {
              simple_json::Value ev = simple_json::object();
              ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
              ev["data"]["text"] = std::string("[SD] 设备确认开始 SD 上传，已开启保存模式：") + device_label(ip);
              push_event(ev);
            } catch(...){ }
          }
          try{
            std::error_code ec; std::filesystem::create_directories("SD_data", ec);
            std::ofstream mk(std::string("SD_data/.upload_ip_") + ip + ".flag", std::ios::binary);
            if (mk) { mk << "upload"; mk.close(); }
          }catch(...){ }
          publish_sd_upload_stats();
          return true;
        }
        if (staDigit == 1) {
          bool wasActive = false;
          std::string path;
          std::string uuid6;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            auto it = sd_sessions_.find(ip);
            if (it != sd_sessions_.end()) {
              wasActive = it->second.active;
              path = it->second.path;
              uuid6 = it->second.uuid6;
              if (it->second.stream.is_open()) { it->second.stream.flush(); it->second.stream.close(); }
              it->second.pending = false;
              it->second.active = false;
              it->second.finished = true;
            }
          }
          if (wasActive) {
            try {
              simple_json::Value ev = simple_json::object();
              ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
              ev["data"]["text"] = std::string("[SD] 设备指示本次 SD 上传结束，文件：") + (path.empty()? std::string("<未知>") : path);
              push_event(ev);
            } catch(...){ }
          }
          path = promote_sd_upload_path(path, uuid6);
          scan_and_remove_upload_marker(ip, uuid6);
          publish_sd_upload_stats();
          return true;
        }
      }

      SdUploadConfirmSignal signal = SdUploadConfirmSignal::None;
      if (match_sd_file_confirm_frame(buf, len, offset, signal)) {
        if (signal == SdUploadConfirmSignal::Start) {
          bool wasActive = false;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            auto &sess = sd_sessions_[ip];
            wasActive = sess.active;
            sess.pending = false;
            sess.active = true;
            sess.finished = false;
          }
          if (!wasActive) {
            try { simple_json::Value ev = simple_json::object(); ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
                  ev["data"]["text"] = std::string("[SD] 设备确认后续发送 SD 数据，已开启保存模式：") + device_label(ip); push_event(ev);} catch(...){ }
          }
          try{ std::error_code ec; std::filesystem::create_directories("SD_data", ec);
                std::ofstream mk(std::string("SD_data/.upload_ip_") + ip + ".flag", std::ios::binary); if (mk){ mk<<"upload"; mk.close(); } }catch(...){ }
          publish_sd_upload_stats();
          return true;
        }
        if (signal == SdUploadConfirmSignal::Finish) {
          bool wasActive = false;
          std::string path;
          std::string uuid6;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            auto it = sd_sessions_.find(ip);
            if (it != sd_sessions_.end()) {
              wasActive = it->second.active;
              path = it->second.path;
              uuid6 = it->second.uuid6;
              if (it->second.stream.is_open()) { it->second.stream.flush(); it->second.stream.close(); }
              it->second.pending = false;
              it->second.active = false;
              it->second.finished = true;
            }
          }
          if (wasActive) {
            try { simple_json::Value ev = simple_json::object(); ev["kind"] = "event"; ev["event"] = "status_line"; ev["data"] = simple_json::object();
                  ev["data"]["text"] = std::string("[SD] 设备指示 SD 传输结束，文件：") + (path.empty()? std::string("<未知>") : path); push_event(ev);} catch(...){ }
          }
          path = promote_sd_upload_path(path, uuid6);
          scan_and_remove_upload_marker(ip, uuid6);
          publish_sd_upload_stats();
          return true;
        }
      }
    }

    // 回退到 0107 的宽松字符串识别，兼容设备返回中夹杂空字节、空格或额外负载的确认帧。
    std::string s(buf, buf + len);
    size_t posAT = s.find("AT+");
    size_t posSTA = s.find("STA", posAT == std::string::npos ? 0 : posAT);
    bool handled = false;
    if (posSTA != std::string::npos) {
      int staDigit = -1;
      if (posSTA + 3 < s.size()) {
        const char d = s[posSTA + 3];
        if (d == '0') staDigit = 0;
        else if (d == '1') staDigit = 1;
      }
      size_t base = posSTA + 4;
      if (base < s.size() && s[base] == ' ') ++base;
      if (base + 8 <= static_cast<size_t>(len)) {
        if (staDigit == 0) {
          bool wasActive = false;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            auto &sess = sd_sessions_[ip];
            wasActive = sess.active;
            if (sess.stream.is_open()) { sess.stream.flush(); sess.stream.close(); }
            sess.pending = false;
            sess.active = true;
            sess.finished = false;
            sess.packets = 0;
            sess.bytes = 0;
            sess.path.clear();
            sess.prepared_directory.clear();
            sess.directory_ready = false;
            sess.uuid6.clear();
            sess.upload_marker_written = false;
            sess.file_markers_written.clear();
            sess.last_progress_at = std::chrono::steady_clock::now();
            sess.has_last_packet = false;
            sess.progress_stall_reported = false;
          }
          if (!wasActive) {
            try {
              simple_json::Value ev = simple_json::object();
              ev["kind"] = "event";
              ev["event"] = "status_line";
              ev["data"] = simple_json::object();
              ev["data"]["text"] = std::string("[SD] 设备确认开始 SD 上传，已开启保存模式：") + device_label(ip);
              push_event(ev);
            } catch(...){}
          }
          try {
            std::error_code ec;
            std::filesystem::create_directories("SD_data", ec);
            std::ofstream mk(std::string("SD_data/.upload_ip_") + ip + ".flag", std::ios::binary);
            if (mk) { mk << "upload"; mk.close(); }
          } catch(...){}
          publish_sd_upload_stats();
          handled = true;
        } else if (staDigit == 1) {
          bool wasActive = false;
          std::string path;
          std::string uuid6;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            auto it = sd_sessions_.find(ip);
            if (it != sd_sessions_.end()) {
              wasActive = it->second.active;
              path = it->second.path;
              uuid6 = it->second.uuid6;
              if (it->second.stream.is_open()) { it->second.stream.flush(); it->second.stream.close(); }
              it->second.pending = false;
              it->second.active = false;
              it->second.finished = true;
            }
          }
          if (wasActive) {
            try {
              simple_json::Value ev = simple_json::object();
              ev["kind"] = "event";
              ev["event"] = "status_line";
              ev["data"] = simple_json::object();
              ev["data"]["text"] = std::string("[SD] 设备指示本次 SD 上传结束，文件：") + (path.empty() ? std::string("<未知>") : path);
              push_event(ev);
            } catch(...){}
          }
          path = promote_sd_upload_path(path, uuid6);
          scan_and_remove_upload_marker(ip, uuid6);
          publish_sd_upload_stats();
          handled = true;
        }
      }
    }
    if (handled) return true;

    size_t posFILE = s.find("FILE");
    size_t posEST = s.find("EST", posFILE == std::string::npos ? 0 : posFILE);
    if (posFILE != std::string::npos && posEST != std::string::npos && posEST > posFILE + 4) {
      size_t base = posFILE + 4;
      if (base < s.size() && s[base] == ' ') ++base;
      if (base + 8 <= static_cast<size_t>(len)) {
        const unsigned char code = static_cast<unsigned char>(buf[base]);
        if (code == 0x01) {
          bool wasActive = false;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            auto &sess = sd_sessions_[ip];
            wasActive = sess.active;
            if (sess.stream.is_open()) { sess.stream.flush(); sess.stream.close(); }
            sess.pending = false;
            sess.active = true;
            sess.finished = false;
            sess.packets = 0;
            sess.bytes = 0;
            sess.path.clear();
            sess.prepared_directory.clear();
            sess.directory_ready = false;
            sess.uuid6.clear();
            sess.upload_marker_written = false;
            sess.file_markers_written.clear();
            sess.last_progress_at = std::chrono::steady_clock::now();
            sess.has_last_packet = false;
            sess.progress_stall_reported = false;
          }
          if (!wasActive) {
            try {
              simple_json::Value ev = simple_json::object();
              ev["kind"] = "event";
              ev["event"] = "status_line";
              ev["data"] = simple_json::object();
              ev["data"]["text"] = std::string("[SD] 设备确认后续发送 SD 数据，已开启保存模式：") + device_label(ip);
              push_event(ev);
            } catch(...){}
          }
          try {
            std::error_code ec;
            std::filesystem::create_directories("SD_data", ec);
            std::ofstream mk(std::string("SD_data/.upload_ip_") + ip + ".flag", std::ios::binary);
            if (mk) { mk << "upload"; mk.close(); }
          } catch(...){}
          publish_sd_upload_stats();
          return true;
        }
        if (code == 0x00) {
          bool wasActive = false;
          std::string path;
          std::string uuid6;
          {
            std::lock_guard<std::mutex> lk(sd_mtx_);
            auto it = sd_sessions_.find(ip);
            if (it != sd_sessions_.end()) {
              wasActive = it->second.active;
              path = it->second.path;
              uuid6 = it->second.uuid6;
              if (it->second.stream.is_open()) { it->second.stream.flush(); it->second.stream.close(); }
              it->second.pending = false;
              it->second.active = false;
              it->second.finished = true;
            }
          }
          if (wasActive) {
            try {
              simple_json::Value ev = simple_json::object();
              ev["kind"] = "event";
              ev["event"] = "status_line";
              ev["data"] = simple_json::object();
              ev["data"]["text"] = std::string("[SD] 设备指示 SD 传输结束，文件：") + (path.empty() ? std::string("<未知>") : path);
              push_event(ev);
            } catch(...){}
          }
          path = promote_sd_upload_path(path, uuid6);
          scan_and_remove_upload_marker(ip, uuid6);
          publish_sd_upload_stats();
          return true;
        }
      }
    }
  }catch(...){}
  return false;
}

void SplitBackendServer::rx_handle_uwb_bytes(const std::string& ip, const uint8_t* data, size_t len){
  try{
    if (!data || len < 19) return;
    (void)try_handle_sta_uwb(ip, data, len);
    const char* buf = reinterpret_cast<const char*>(data);
    auto push_status = [&](const std::string& text){
      try{
        simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object();
        ev["data"]["text"] = text; push_event(ev);
      }catch(...){ }
    };
    auto push_uwb_status = [&](const std::string& cmd,
                               const std::string& text,
                               const std::string& ack,
                               int deviceCount,
                               int distanceCount,
                               int coordMeters,
                               double distanceMeters,
                               const std::string& hexText){
      try{
        simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="uwb_status"; ev["data"]=simple_json::object();
        ev["data"]["ip"] = ip;
        ev["data"]["device"] = device_label(ip);
        ev["data"]["cmd"] = cmd;
        ev["data"]["ack"] = ack;
        ev["data"]["device_count"] = deviceCount;
        ev["data"]["distance_count"] = distanceCount;
        ev["data"]["coord_meters"] = coordMeters;
        ev["data"]["distance_meters"] = distanceMeters;
        ev["data"]["hex"] = hexText;
        ev["data"]["text"] = text;
        push_event(ev);
      }catch(...){ }
    };
    (void)try_handle_uwb_measure_feedback(ip, buf, (int)len);

    for (size_t i = 0; i + 19 <= len; ++i) {
      const char* base = buf + i;
      if (!(base[0] == 'A' && base[1] == 'T' && base[2] == '+' && base[3] == 0x00)) continue;
      std::string cmd;
      if (base[4] == 'U' && base[5] == 'W' && base[6] == 'B') {
        if (base[7] == 0x00 || base[7] == '0') cmd = "UWB0";
        else if (base[7] == '2') cmd = "UWB2";
        else continue;
      } else if (base[4] == 'C' && base[5] == 'H' && base[6] == 'A' && base[7] == 'N') {
        cmd = "CHAN";
      } else {
        continue;
      }

      const size_t frameLen = (cmd == "UWB2") ? 21u : 19u;
      const size_t tailOffset = frameLen - 3u;
      if (i + frameLen > len) continue;
      if (!(base[tailOffset] == 'E' && base[tailOffset + 1] == 'A' && base[tailOffset + 2] == 'T')) continue;

      const std::string ack(base + 8, base + 10);
      const int deviceCount = static_cast<int>(static_cast<unsigned char>(base[10]));
      const int distanceCount = static_cast<int>(static_cast<unsigned char>(base[11]));
      const uint32_t totalChannelCount = static_cast<uint32_t>(static_cast<unsigned char>(base[8]))
        | (static_cast<uint32_t>(static_cast<unsigned char>(base[9])) << 8)
        | (static_cast<uint32_t>(static_cast<unsigned char>(base[10])) << 16)
        | (static_cast<uint32_t>(static_cast<unsigned char>(base[11])) << 24);
      const uint32_t currentChannel = static_cast<uint32_t>(static_cast<unsigned char>(base[12]))
        | (static_cast<uint32_t>(static_cast<unsigned char>(base[13])) << 8)
        | (static_cast<uint32_t>(static_cast<unsigned char>(base[14])) << 16)
        | (static_cast<uint32_t>(static_cast<unsigned char>(base[15])) << 24);
      const int coordMeters = static_cast<int>((static_cast<unsigned char>(base[8]))
        | (static_cast<unsigned char>(base[9]) << 8));
      double distanceMeters = 0.0;
      if (cmd == "UWB2") {
        std::memcpy(&distanceMeters, base + 10, sizeof(double));
      }
      std::ostringstream hexOss;
      hexOss << std::uppercase << std::hex << std::setfill('0');
      for (size_t b = 0; b < frameLen; ++b) {
        if (b) hexOss << ' ';
        hexOss << std::setw(2) << static_cast<unsigned int>(static_cast<unsigned char>(base[b]));
      }
      std::ostringstream textOss;
      if (cmd == "UWB0") {
        textOss << "[UWB0] " << device_label(ip)
                << " -> ack=" << ack
                << " device_count=" << deviceCount;
        push_uwb_status(cmd, textOss.str(), ack, deviceCount, 0, -1, 0.0, hexOss.str());
      } else if (cmd == "CHAN") {
        textOss << "[CHAN] " << device_label(ip)
          << " -> total_channel=" << totalChannelCount
          << " current_channel=" << currentChannel;
          push_uwb_status(cmd,
            textOss.str(),
            "",
            static_cast<int>(std::min<uint32_t>(totalChannelCount, static_cast<uint32_t>(INT_MAX))),
            static_cast<int>(std::min<uint32_t>(currentChannel, static_cast<uint32_t>(INT_MAX))),
            -1,
            0.0,
            hexOss.str());
        if (uwb_calibration_mode_active_now()) {
          std::ostringstream calibrationLine;
          calibrationLine << u8"[\u81ea\u52a8\u6807\u5b9a] \u6536\u5230CHAN\u6307\u4ee4：\u901a\u9053 " << currentChannel
                           << " / " << totalChannelCount
                           << u8"，\u6e05\u7a7a\u6d4b\u8ddd\u6837\u672c，\u5f00\u59cb\u65b0\u4e00\u8f6e\u91c7\u96c6...";
          uwb_range_logger_.write_line(calibrationLine.str());
        }
      } else {
        textOss << "[UWB2] " << device_label(ip)
                << " -> coord_m=" << coordMeters
                << " distance_m=" << std::fixed << std::setprecision(6) << distanceMeters;
        push_uwb_status(cmd, textOss.str(), "", 0, 0, coordMeters, distanceMeters, hexOss.str());
      }
      i += frameLen - 1;
    }

    // 扫描 19 字节子帧
    for (size_t i = 0; i + 19 <= len; ++i) {
      const char* base = buf + i;
      // 匹配固定尾部 EST
      if (!(base[16]=='E' && base[17]=='S' && base[18]=='T')) continue;
      // 1) 状态帧：STA0 PPS0 <8B LE status> EST
      if (base[0]=='S' && base[1]=='T' && base[2]=='A' && base[3]==0x00 &&
          base[4]=='P' && base[5]=='P' && base[6]=='S' && base[7]==0x00) {
        uint64_t statusVal = 0; for (int b=0;b<8;++b) statusVal |= (uint64_t)(uint8_t)base[8+b] << (8*b);
        // 构造 flags 文本
        std::vector<std::string> flags;
        if (statusVal & (1ULL<<0)) flags.push_back("master");
        if (statusVal & (1ULL<<1)) flags.push_back("slave");
        if (statusVal & (1ULL<<2)) flags.push_back("relay");
        if (statusVal & (1ULL<<3)) flags.push_back("NTP已开启");
        if (statusVal & (1ULL<<4)) flags.push_back("PPS有效");
        std::string flagText;
        if (flags.empty()) flagText = "无"; else {
          for (size_t k=0;k<flags.size();++k){ if (k) flagText += ", "; flagText += flags[k]; }
        }
        std::ostringstream oss;
        oss << "[PPS-STATUS] " << device_label(ip) << " -> 设备状态=" << flagText
            << " (status=" << (unsigned long long)statusVal << ")";
        push_status(oss.str());
        // 跳过本帧，避免重叠匹配
        i += 18; continue;
      }
      // 2) 时间帧：STA0 RST0 <8B LE time> EST （兼容 RST0 变体）
      if (base[0]=='S' && base[1]=='T' && base[2]=='A' && base[3]==0x00 &&
          (base[4]=='R' && base[5]=='S' && base[6]=='T' && base[7]==0x00)) {
        uint64_t t = 0; for (int b=0;b<8;++b) t |= (uint64_t)(uint8_t)base[8+b] << (8*b);
        std::ostringstream oss;
        oss << "[PPS] " << device_label(ip) << " -> 时间=" << (unsigned long long)t << " 单位us/5s";
        push_status(oss.str());
        i += 18; continue;
      }
    }
  }catch(const std::exception& e){ sb::Logger::exception("[rx_handle_uwb_bytes]", e);} 
  catch(...){ sb::Logger::error("[rx_handle_uwb_bytes] unknown exception"); }
}
