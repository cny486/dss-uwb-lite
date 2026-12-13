#pragma once

#include "simple_json.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

// Common, fire-and-forget telemetry client used by the Windows edge backend
// and the Linux cloud gateway.  The client deliberately owns a small durable
// JSONL outbox: device acquisition must continue when the server is offline.
struct TelemetryReporterConfig {
  bool enabled = true;
  std::string endpoint_url = "http://111.229.149.41/api/v1/telemetry/events";
  std::string api_key;
  std::string source_mode = "local";
  std::string site_id;
  std::string collector_id;
  std::string outbox_path = "logs/telemetry_outbox.jsonl";
  int flush_interval_ms = 3000;
  int request_timeout_ms = 5000;
  size_t batch_size = 50;
  size_t max_pending_events = 20000;
};
class TelemetryReporter {
public:
  using LogFn = std::function<void(const std::string& level, const std::string& message)>;

  explicit TelemetryReporter(TelemetryReporterConfig config, LogFn log = {});
  ~TelemetryReporter();

  TelemetryReporter(const TelemetryReporter&) = delete;
  TelemetryReporter& operator=(const TelemetryReporter&) = delete;

  void start();
  void stop();

  // The call only adds an event to the durable local outbox and an in-memory
  // queue. It never waits for the remote API.
  bool report(const std::string& event_type,
              const simple_json::Value& payload,
              const std::string& sensor_uuid = {},
              const std::string& sensor_ip = {},
              const std::string& session_id = {},
              const std::string& occurred_at = {});

  size_t pending_count() const;
  const TelemetryReporterConfig& config() const { return config_; }

private:
  bool append_outbox_locked(const simple_json::Value& event);
  void load_outbox();
  void rewrite_outbox_locked();
  void worker_loop();
  bool post_batch(const std::deque<simple_json::Value>& batch);

  TelemetryReporterConfig config_;
  LogFn log_;
  mutable std::mutex mtx_;
  std::condition_variable cv_;
  std::deque<simple_json::Value> pending_;
  std::thread worker_;
  std::atomic_bool running_{false};
  std::atomic_bool stop_requested_{false};
  std::atomic<unsigned long long> sequence_{0};
  std::chrono::steady_clock::time_point last_failure_log_{};
};
