#include "TelemetryReporter.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <vector>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <cerrno>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace {

struct ParsedUrl {
  std::string host;
  std::string port;
  std::string target;
  bool valid = false;
};

ParsedUrl parse_http_url(const std::string& url) {
  ParsedUrl result;
  const std::string prefix = "http://";
  if (url.rfind(prefix, 0) != 0) return result;
  const size_t authority_start = prefix.size();
  const size_t slash = url.find('/', authority_start);
  const std::string authority = url.substr(
      authority_start, slash == std::string::npos ? std::string::npos : slash - authority_start);
  if (authority.empty()) return result;
  result.target = slash == std::string::npos ? "/" : url.substr(slash);

  if (authority.front() == '[') {
    const size_t close = authority.find(']');
    if (close == std::string::npos) return ParsedUrl{};
    result.host = authority.substr(1, close - 1);
    if (close + 1 < authority.size()) {
      if (authority[close + 1] != ':') return ParsedUrl{};
      result.port = authority.substr(close + 2);
    }
  } else {
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(':') == colon) {
      result.host = authority.substr(0, colon);
      result.port = authority.substr(colon + 1);
    } else {
      result.host = authority;
    }
  }
  if (result.host.empty()) return ParsedUrl{};
  if (result.port.empty()) result.port = "80";
  result.valid = true;
  return result;
}

std::string utc_now() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t time = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &time);
#else
  gmtime_r(&time, &tm);
#endif
  std::ostringstream out;
  out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
  return out.str();
}

std::string parent_dir(const std::string& path) {
  std::error_code ec;
  const auto parent = std::filesystem::path(path).parent_path();
  return parent.empty() ? std::string() : parent.string();
}

void ensure_parent_dir(const std::string& path) {
  const std::string parent = parent_dir(path);
  if (parent.empty()) return;
  std::error_code ec;
  std::filesystem::create_directories(parent, ec);
}

#ifdef _WIN32
using SocketType = SOCKET;
constexpr SocketType kInvalidSocket = INVALID_SOCKET;
void close_socket(SocketType socket) { if (socket != kInvalidSocket) ::closesocket(socket); }
void set_socket_timeout(SocketType socket, int timeout_ms) {
  const DWORD timeout = static_cast<DWORD>(std::max(100, timeout_ms));
  ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
  ::setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
}
#else
using SocketType = int;
constexpr SocketType kInvalidSocket = -1;
void close_socket(SocketType socket) { if (socket != kInvalidSocket) ::close(socket); }
void set_socket_timeout(SocketType socket, int timeout_ms) {
  timeval tv{};
  tv.tv_sec = std::max(100, timeout_ms) / 1000;
  tv.tv_usec = (std::max(100, timeout_ms) % 1000) * 1000;
  ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}
#endif

bool send_all(SocketType socket, const char* data, size_t size) {
  while (size > 0) {
#ifdef _WIN32
    const int written = ::send(socket, data, static_cast<int>(std::min<size_t>(size, 1u << 20)), 0);
#else
    const ssize_t written = ::send(socket, data, std::min<size_t>(size, 1u << 20), MSG_NOSIGNAL);
#endif
    if (written <= 0) return false;
    data += written;
    size -= static_cast<size_t>(written);
  }
  return true;
}

bool post_http_json(const ParsedUrl& url, const std::string& body, const std::string& api_key,
                   int timeout_ms, int* status, std::string* error) {
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  addrinfo* addresses = nullptr;
  const int lookup = ::getaddrinfo(url.host.c_str(), url.port.c_str(), &hints, &addresses);
  if (lookup != 0) {
    if (error) *error = "DNS lookup failed for " + url.host;
    return false;
  }

  SocketType socket = kInvalidSocket;
  for (addrinfo* address = addresses; address; address = address->ai_next) {
    socket = static_cast<SocketType>(::socket(address->ai_family, address->ai_socktype, address->ai_protocol));
    if (socket == kInvalidSocket) continue;
    set_socket_timeout(socket, timeout_ms);
    if (::connect(socket, address->ai_addr, static_cast<int>(address->ai_addrlen)) == 0) break;
    close_socket(socket);
    socket = kInvalidSocket;
  }
  ::freeaddrinfo(addresses);
  if (socket == kInvalidSocket) {
    if (error) *error = "connect failed to " + url.host + ":" + url.port;
    return false;
  }

  std::ostringstream request;
  request << "POST " << url.target << " HTTP/1.1\r\n"
          << "Host: " << url.host << "\r\n"
          << "Content-Type: application/json\r\n"
          << "Accept: application/json\r\n"
          << "Connection: close\r\n"
          << "Content-Length: " << body.size() << "\r\n";
  if (!api_key.empty()) request << "X-DSS-Telemetry-Key: " << api_key << "\r\n";
  request << "\r\n" << body;
  const std::string request_text = request.str();
  if (!send_all(socket, request_text.data(), request_text.size())) {
    close_socket(socket);
    if (error) *error = "HTTP request send failed";
    return false;
  }

  char response[1024]{};
  std::string response_text;
  for (;;) {
#ifdef _WIN32
    const int count = ::recv(socket, response, static_cast<int>(sizeof(response)), 0);
#else
    const ssize_t count = ::recv(socket, response, sizeof(response), 0);
#endif
    if (count <= 0) break;
    response_text.append(response, static_cast<size_t>(count));
    if (response_text.size() > 8192) break;
  }
  close_socket(socket);
  const size_t first_space = response_text.find(' ');
  const size_t second_space = first_space == std::string::npos ? std::string::npos : response_text.find(' ', first_space + 1);
  if (first_space == std::string::npos || second_space == std::string::npos) {
    if (error) *error = "invalid HTTP response";
    return false;
  }
  int parsed_status = 0;
  try { parsed_status = std::stoi(response_text.substr(first_space + 1, second_space - first_space - 1)); }
  catch (...) { parsed_status = 0; }
  if (status) *status = parsed_status;
  if (parsed_status < 200 || parsed_status >= 300) {
    if (error) *error = "server returned HTTP " + std::to_string(parsed_status);
    return false;
  }
  return true;
}

}  // namespace

TelemetryReporter::TelemetryReporter(TelemetryReporterConfig config, LogFn log)
    : config_(std::move(config)), log_(std::move(log)) {}

TelemetryReporter::~TelemetryReporter() { stop(); }

void TelemetryReporter::start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true)) return;
  stop_requested_.store(false);
  load_outbox();
  worker_ = std::thread(&TelemetryReporter::worker_loop, this);
}

void TelemetryReporter::stop() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false)) return;
  stop_requested_.store(true);
  cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

bool TelemetryReporter::append_outbox_locked(const simple_json::Value& event) {
  if (config_.outbox_path.empty()) return true;
  ensure_parent_dir(config_.outbox_path);
  std::ofstream out(config_.outbox_path, std::ios::app);
  if (!out.is_open()) return false;
  out << simple_json::dump(event) << '\n';
  out.flush();
  return out.good();
}

void TelemetryReporter::load_outbox() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (config_.outbox_path.empty()) return;
  std::ifstream in(config_.outbox_path);
  if (!in.is_open()) return;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    try {
      const auto event = simple_json::parse(line);
      if (event.is_object()) pending_.push_back(event);
    } catch (...) {
      // Keep a malformed line from preventing future telemetry from sending.
    }
  }
  while (pending_.size() > config_.max_pending_events) pending_.pop_front();
}

void TelemetryReporter::rewrite_outbox_locked() {
  if (config_.outbox_path.empty()) return;
  ensure_parent_dir(config_.outbox_path);
  const std::string temp_path = config_.outbox_path + ".tmp";
  std::ofstream out(temp_path, std::ios::trunc);
  if (!out.is_open()) return;
  for (const auto& event : pending_) out << simple_json::dump(event) << '\n';
  out.flush();
  out.close();
  std::error_code ec;
  std::filesystem::rename(temp_path, config_.outbox_path, ec);
  if (ec) {
    std::filesystem::remove(config_.outbox_path, ec);
    ec.clear();
    std::filesystem::rename(temp_path, config_.outbox_path, ec);
  }
}

bool TelemetryReporter::report(const std::string& event_type,
                               const simple_json::Value& payload,
                               const std::string& sensor_uuid,
                               const std::string& sensor_ip,
                               const std::string& session_id,
                               const std::string& occurred_at) {
  if (!config_.enabled || event_type.empty()) return false;
  simple_json::Value event = simple_json::object();
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  event["schema"] = "dss.telemetry.v1";
  event["event_id"] = "telemetry-" + std::to_string(now_ms) + "-" + std::to_string(++sequence_);
  event["event_type"] = event_type;
  event["occurred_at"] = occurred_at.empty() ? utc_now() : occurred_at;
  event["source_mode"] = config_.source_mode;
  event["site_id"] = config_.site_id;
  event["collector_id"] = config_.collector_id;
  if (!sensor_uuid.empty()) event["sensor_uuid"] = sensor_uuid;
  if (!sensor_ip.empty()) event["sensor_ip"] = sensor_ip;
  if (!session_id.empty()) event["session_id"] = session_id;
  event["payload"] = payload;

  {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!append_outbox_locked(event)) {
      if (log_) log_("error", "telemetry outbox write failed: " + config_.outbox_path);
      return false;
    }
    pending_.push_back(std::move(event));
    while (pending_.size() > config_.max_pending_events) pending_.pop_front();
  }
  cv_.notify_one();
  return true;
}

size_t TelemetryReporter::pending_count() const {
  std::lock_guard<std::mutex> lock(mtx_);
  return pending_.size();
}

bool TelemetryReporter::post_batch(const std::deque<simple_json::Value>& batch) {
  const ParsedUrl url = parse_http_url(config_.endpoint_url);
  if (!url.valid) {
    if (log_) log_("error", "telemetry endpoint must be an http:// URL: " + config_.endpoint_url);
    return false;
  }
  auto body = simple_json::object();
  body["schema"] = "dss.telemetry.batch.v1";
  body["events"] = simple_json::array();
  for (const auto& event : batch) body["events"].as_array().push_back(event);
  int status = 0;
  std::string error;
  if (!post_http_json(url, simple_json::dump(body), config_.api_key,
                      config_.request_timeout_ms, &status, &error)) {
    const auto now = std::chrono::steady_clock::now();
    if (log_ && (last_failure_log_.time_since_epoch().count() == 0 ||
                 now - last_failure_log_ >= std::chrono::seconds(30))) {
      last_failure_log_ = now;
      log_("warn", "telemetry upload temporarily unavailable: " + error);
    }
    return false;
  }
  return true;
}

void TelemetryReporter::worker_loop() {
  auto retry_delay = std::chrono::milliseconds(std::max(250, config_.flush_interval_ms));
  while (!stop_requested_.load()) {
    std::deque<simple_json::Value> batch;
    {
      std::unique_lock<std::mutex> lock(mtx_);
      cv_.wait_for(lock, retry_delay, [this] {
        return stop_requested_.load() || !pending_.empty();
      });
      if (stop_requested_.load()) break;
      const size_t count = std::min(config_.batch_size, pending_.size());
      for (size_t i = 0; i < count; ++i) batch.push_back(pending_[i]);
    }
    if (batch.empty()) continue;
    if (post_batch(batch)) {
      std::lock_guard<std::mutex> lock(mtx_);
      const size_t remove_count = std::min(batch.size(), pending_.size());
      for (size_t i = 0; i < remove_count; ++i) pending_.pop_front();
      rewrite_outbox_locked();
      retry_delay = std::chrono::milliseconds(std::max(250, config_.flush_interval_ms));
    } else {
      retry_delay = std::chrono::milliseconds(
          std::min<int64_t>(30000, retry_delay.count() * 2));
    }
  }
}
