#include "backend.h"
#include "logger.h"
#include "simple_json.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <string_view>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <unistd.h>
#endif

namespace {

enum class BackendExitCode {
  Ok = 0,
  InvalidArguments = 64,
  InvalidConfig = 78,
  FatalException = 1,
  FatalUnknown = 2,
};

struct BackendMainOptions {
  bool serviceMode = false;
  bool printConfig = false;
  bool checkConfigOnly = false;
  bool showHelp = false;
  std::optional<bool> consoleEnabled;
  std::string envFilePath;
  std::string logDir;
};

std::string lowercase_copy(std::string value) {
  for (char& ch : value) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return value;
}

std::string trim_ascii_whitespace(std::string value) {
  auto is_space = [](unsigned char ch) {
    return std::isspace(ch) != 0;
  };

  while (!value.empty() && is_space(static_cast<unsigned char>(value.front()))) {
    value.erase(value.begin());
  }
  while (!value.empty() && is_space(static_cast<unsigned char>(value.back()))) {
    value.pop_back();
  }
  return value;
}

bool try_get_env_string(const char* name, std::string* value) {
  if (!name || !value) return false;
  const char* raw = std::getenv(name);
  if (!raw) return false;
  *value = trim_ascii_whitespace(raw);
  return true;
}

bool set_process_env_string(const std::string& name, const std::string& value) {
  if (name.empty()) return false;
#ifdef _WIN32
  return _putenv_s(name.c_str(), value.c_str()) == 0;
#else
  return ::setenv(name.c_str(), value.c_str(), 1) == 0;
#endif
}

bool load_env_file(const std::string& path, std::string* errorMessage) {
  std::ifstream input(path);
  if (!input.is_open()) {
    if (errorMessage) *errorMessage = "unable to open env file: " + path;
    return false;
  }

  std::string line;
  int lineNumber = 0;
  while (std::getline(input, line)) {
    ++lineNumber;
    std::string trimmed = trim_ascii_whitespace(line);
    if (trimmed.empty() || trimmed[0] == '#') continue;
    if (trimmed.rfind("export ", 0) == 0) {
      trimmed = trim_ascii_whitespace(trimmed.substr(7));
    }

    const std::size_t equals = trimmed.find('=');
    if (equals == std::string::npos) {
      if (errorMessage) *errorMessage = "invalid env line " + std::to_string(lineNumber) + " in " + path;
      return false;
    }

    std::string key = trim_ascii_whitespace(trimmed.substr(0, equals));
    std::string value = trim_ascii_whitespace(trimmed.substr(equals + 1));
    if (key.empty()) {
      if (errorMessage) *errorMessage = "empty env key on line " + std::to_string(lineNumber) + " in " + path;
      return false;
    }
    if (value.size() >= 2) {
      const char first = value.front();
      const char last = value.back();
      if ((first == '"' && last == '"') || (first == '\'' && last == '\'')) {
        value = value.substr(1, value.size() - 2);
      }
    }
    if (!set_process_env_string(key, value)) {
      if (errorMessage) *errorMessage = "failed to set env " + key + " from " + path;
      return false;
    }
  }
  return true;
}

bool try_get_env_bool(const char* name, bool* value) {
  std::string raw;
  if (!value || !try_get_env_string(name, &raw)) return false;
  raw = lowercase_copy(raw);
  if (raw == "1" || raw == "true" || raw == "yes" || raw == "on") {
    *value = true;
    return true;
  }
  if (raw == "0" || raw == "false" || raw == "no" || raw == "off") {
    *value = false;
    return true;
  }
  return false;
}

bool try_get_env_int(const char* name, int* value) {
  std::string raw;
  if (!value || !try_get_env_string(name, &raw)) return false;
  try {
    *value = std::stoi(raw);
    return true;
  } catch (...) {
    return false;
  }
}

bool try_get_env_port(const char* name, uint16_t* value) {
  int port = 0;
  if (!value || !try_get_env_int(name, &port)) return false;
  if (port <= 0 || port > std::numeric_limits<uint16_t>::max()) return false;
  *value = static_cast<uint16_t>(port);
  return true;
}

bool stdin_is_interactive() {
  return isatty(fileno(stdin)) != 0;
}

std::string bool_to_string(bool value) {
  return value ? "true" : "false";
}

std::string summarize_backend_config(const BackendConfigSB& cfg) {
  std::ostringstream oss;
  oss << "control=" << cfg.control_bind_ip << ':' << cfg.control_port
      << ", sensors=" << cfg.sensors_bind_ip << ':' << cfg.sensors_port
      << ", uwb=" << cfg.uwb_bind_ip << ':' << cfg.uwb_port
      << ", auto_uuid_on_connect=" << bool_to_string(cfg.auto_uuid_on_connect)
      << ", auto_ntp_after_uuid=" << bool_to_string(cfg.auto_ntp_after_uuid)
      << ", auto_sta_status_poll=" << bool_to_string(cfg.auto_sta_status_poll)
      << ", ntp_initial_delay_ms=" << cfg.ntp_initial_delay_ms
      << ", retry_interval_ms=" << cfg.retry_interval_ms
      << ", max_uuid_retries=" << cfg.max_uuid_retries
      << ", max_ntp_retries=" << cfg.max_ntp_retries
      << ", keepalive_idle_sec=" << cfg.ka_idle_sec
      << ", keepalive_interval_sec=" << cfg.ka_interval_sec
      << ", keepalive_probes=" << cfg.ka_probes
      << ", recv_timeout_ms=" << cfg.rcv_timeout_ms
      << ", aggressive_disconnect_ms=" << cfg.aggressive_disconnect_ms
      << ", sensor_parser_workers=" << cfg.sensor_parser_workers
      << ", sensor_parser_queue_limit_bytes=" << cfg.sensor_parser_queue_limit_bytes
      << ", sensor_receive_buffer_bytes=" << cfg.sensor_receive_buffer_bytes
      << ", max_sensor_connections=" << cfg.max_sensor_connections;
  oss << ", uwb_range_log_dir=" << cfg.uwb_range_log_dir
      << ", uwb_range_log_enabled=" << bool_to_string(cfg.uwb_range_log_enabled)
      << ", telemetry_enabled=" << bool_to_string(cfg.telemetry_enabled)
      << ", telemetry_endpoint_url=" << cfg.telemetry_endpoint_url
      << ", telemetry_source_mode=" << cfg.telemetry_source_mode
      << ", telemetry_site_id=" << cfg.telemetry_site_id
      << ", telemetry_collector_id=" << cfg.telemetry_collector_id
      << ", telemetry_outbox_path=" << cfg.telemetry_outbox_path;
  return oss.str();
}

void print_backend_usage(std::ostream& os, const char* argv0) {
  os << "usage: " << (argv0 ? argv0 : "backend") << " [options]\n"
  << "  --service            run as background-style service without console input\n"
  << "  --console            enable local interactive console when stdin is a tty\n"
  << "  --no-console         disable local interactive console explicitly\n"
     << "  --env-file <path>    load BACKEND_* variables from env file before startup\n"
     << "  --log-dir <path>     override backend log directory\n"
  << "  env: BACKEND_CONSOLE_LOG_LEVEL=info|warn|error|none controls console log mirroring\n"
     << "  --print-config       print effective backend config to stdout\n"
     << "  --check-config       validate config, print if requested, then exit\n"
     << "  --help               show this help text\n";
}

bool parse_backend_options(int argc, char* argv[], BackendMainOptions* options, std::string* errorMessage) {
  if (!options) return false;
  for (int index = 1; index < argc; ++index) {
    const std::string_view arg(argv[index]);
    if (arg == "--service") {
      options->serviceMode = true;
      options->consoleEnabled = false;
      continue;
    }
    if (arg == "--console") {
      options->consoleEnabled = true;
      continue;
    }
    if (arg == "--no-console") {
      options->consoleEnabled = false;
      continue;
    }
    if (arg == "--print-config") {
      options->printConfig = true;
      continue;
    }
    if (arg == "--check-config") {
      options->checkConfigOnly = true;
      continue;
    }
    if (arg == "--help" || arg == "-h") {
      options->showHelp = true;
      continue;
    }
    if (arg == "--env-file" || arg == "--log-dir") {
      if (index + 1 >= argc) {
        if (errorMessage) *errorMessage = std::string("missing value for ") + std::string(arg);
        return false;
      }
      const std::string value = argv[++index];
      if (arg == "--env-file") options->envFilePath = value;
      else options->logDir = value;
      continue;
    }
    if (errorMessage) *errorMessage = std::string("unknown argument: ") + std::string(arg);
    return false;
  }
  return true;
}

void apply_backend_env_overrides(BackendConfigSB* cfg) {
  if (!cfg) return;
  std::string env_string;
  if (try_get_env_string("BACKEND_CONTROL_BIND_IP", &env_string) && !env_string.empty()) cfg->control_bind_ip = env_string;
  try_get_env_port("BACKEND_CONTROL_PORT", &cfg->control_port);
  if (try_get_env_string("BACKEND_SENSORS_BIND_IP", &env_string) && !env_string.empty()) cfg->sensors_bind_ip = env_string;
  try_get_env_port("BACKEND_SENSORS_PORT", &cfg->sensors_port);
  if (try_get_env_string("BACKEND_UWB_BIND_IP", &env_string) && !env_string.empty()) cfg->uwb_bind_ip = env_string;
  try_get_env_port("BACKEND_UWB_PORT", &cfg->uwb_port);
  try_get_env_bool("BACKEND_AUTO_UUID_ON_CONNECT", &cfg->auto_uuid_on_connect);
  try_get_env_bool("BACKEND_AUTO_NTP_AFTER_UUID", &cfg->auto_ntp_after_uuid);
  try_get_env_bool("BACKEND_AUTO_STA_STATUS_POLL", &cfg->auto_sta_status_poll);
  try_get_env_int("BACKEND_NTP_INITIAL_DELAY_MS", &cfg->ntp_initial_delay_ms);
  try_get_env_int("BACKEND_RETRY_INTERVAL_MS", &cfg->retry_interval_ms);
  try_get_env_int("BACKEND_MAX_UUID_RETRIES", &cfg->max_uuid_retries);
  try_get_env_int("BACKEND_MAX_NTP_RETRIES", &cfg->max_ntp_retries);
  try_get_env_int("BACKEND_KEEPALIVE_IDLE_SEC", &cfg->ka_idle_sec);
  try_get_env_int("BACKEND_KEEPALIVE_INTERVAL_SEC", &cfg->ka_interval_sec);
  try_get_env_int("BACKEND_KEEPALIVE_PROBES", &cfg->ka_probes);
  try_get_env_int("BACKEND_RECV_TIMEOUT_MS", &cfg->rcv_timeout_ms);
  try_get_env_int("BACKEND_AGGRESSIVE_DISCONNECT_MS", &cfg->aggressive_disconnect_ms);
  try_get_env_int("BACKEND_SENSOR_PARSER_WORKERS", &cfg->sensor_parser_workers);
  if (try_get_env_string("BACKEND_RANGE_LOG_DIR", &env_string) && !env_string.empty()) cfg->uwb_range_log_dir = env_string;
  try_get_env_bool("BACKEND_UWB_RANGE_LOG_ENABLED", &cfg->uwb_range_log_enabled);
  try_get_env_bool("BACKEND_TELEMETRY_ENABLED", &cfg->telemetry_enabled);
  if (try_get_env_string("BACKEND_TELEMETRY_URL", &env_string) && !env_string.empty()) cfg->telemetry_endpoint_url = env_string;
  if (try_get_env_string("BACKEND_TELEMETRY_API_KEY", &env_string)) cfg->telemetry_api_key = env_string;
  if (try_get_env_string("BACKEND_TELEMETRY_SOURCE_MODE", &env_string) && !env_string.empty()) cfg->telemetry_source_mode = env_string;
  if (try_get_env_string("BACKEND_TELEMETRY_SITE_ID", &env_string)) cfg->telemetry_site_id = env_string;
  if (try_get_env_string("BACKEND_TELEMETRY_COLLECTOR_ID", &env_string)) cfg->telemetry_collector_id = env_string;
  if (try_get_env_string("BACKEND_TELEMETRY_OUTBOX", &env_string) && !env_string.empty()) cfg->telemetry_outbox_path = env_string;

  int maxSensorConnections = 0;
  if (try_get_env_int("BACKEND_MAX_SENSOR_CONNECTIONS", &maxSensorConnections) && maxSensorConnections > 0) {
    if (maxSensorConnections < 32) maxSensorConnections = 32;
    if (maxSensorConnections > 1024) maxSensorConnections = 1024;
    cfg->max_sensor_connections = static_cast<size_t>(maxSensorConnections);
  }

  int queueLimitMb = 0;
  if (try_get_env_int("BACKEND_SENSOR_PARSER_QUEUE_LIMIT_MB", &queueLimitMb) && queueLimitMb > 0) {
    cfg->sensor_parser_queue_limit_bytes = static_cast<size_t>(queueLimitMb) * 1024u * 1024u;
  }

  int receiveBufferKb = 0;
  if (try_get_env_int("BACKEND_SENSOR_RECEIVE_BUFFER_KB", &receiveBufferKb) && receiveBufferKb > 0) {
    receiveBufferKb = std::clamp(receiveBufferKb, 64, 4096);
    cfg->sensor_receive_buffer_bytes = static_cast<size_t>(receiveBufferKb) * 1024u;
  }
}

bool resolve_console_enabled(const BackendMainOptions& options) {
  if (options.consoleEnabled.has_value()) return options.consoleEnabled.value() && stdin_is_interactive();

  bool envConsole = false;
  if (try_get_env_bool("BACKEND_ENABLE_CONSOLE", &envConsole)) {
    return envConsole && stdin_is_interactive();
  }
  return false;
}

sb::Logger::ConsoleLevel parse_console_log_level_value(const std::string& raw) {
  const std::string value = lowercase_copy(trim_ascii_whitespace(raw));
  if (value == "info") return sb::Logger::ConsoleLevel::Info;
  if (value == "warn" || value == "warning") return sb::Logger::ConsoleLevel::Warn;
  if (value == "error") return sb::Logger::ConsoleLevel::Error;
  if (value == "none" || value == "off" || value == "silent") return sb::Logger::ConsoleLevel::None;
  return sb::Logger::ConsoleLevel::Info;
}

sb::Logger::ConsoleLevel resolve_console_log_level(const BackendMainOptions& options) {
  std::string envLevel;
  if (try_get_env_string("BACKEND_CONSOLE_LOG_LEVEL", &envLevel) && !envLevel.empty()) {
    return parse_console_log_level_value(envLevel);
  }

  if (options.serviceMode) return sb::Logger::ConsoleLevel::Error;
  if (options.consoleEnabled.has_value() && !options.consoleEnabled.value()) {
    return sb::Logger::ConsoleLevel::Error;
  }
  return sb::Logger::ConsoleLevel::Info;
}

std::string json_string_or(const simple_json::Value& object, const std::string& key, const std::string& fallback = "-") {
  if (!object.is_object() || !object.contains(key)) return fallback;
  const simple_json::Value& value = object[key];
  if (value.is_string()) return value.as_string();
  if (value.is_bool()) return bool_to_string(value.as_bool());
  if (value.is_number()) return std::to_string(static_cast<long long>(value.as_number()));
  return fallback;
}

long long json_int_or(const simple_json::Value& object, const std::string& key, long long fallback = 0) {
  if (!object.is_object() || !object.contains(key)) return fallback;
  const simple_json::Value& value = object[key];
  if (!value.is_number()) return fallback;
  return static_cast<long long>(value.as_number());
}

std::string format_devices_summary(const simple_json::Value& devicesValue) {
  if (!devicesValue.is_object()) return "Devices: -";

  std::ostringstream oss;
  oss << "Devices: total " << json_int_or(devicesValue, "total_count")
      << ", sensors " << json_int_or(devicesValue, "sensor_count")
      << ", uwb " << json_int_or(devicesValue, "uwb_count");
  return oss.str();
}

std::string format_device_list(const simple_json::Value& devicesValue, const std::string& key, const char* title) {
  if (!devicesValue.is_object() || !devicesValue.contains(key)) {
    return std::string(title) + ": none";
  }
  const simple_json::Value& arrayValue = devicesValue[key];
  if (!arrayValue.is_array() || arrayValue.as_array().empty()) {
    return std::string(title) + ": none";
  }

  std::ostringstream oss;
  oss << title << ':';
  for (const simple_json::Value& entry : arrayValue.as_array()) {
    if (!entry.is_object()) continue;
    const std::string ip = json_string_or(entry, "ip");
    const std::string uuid = json_string_or(entry, "uuid6", json_string_or(entry, "uuid", "-"));
    oss << "\n  - IP=" << ip << ", UUID=" << uuid;
  }
  return oss.str();
}

std::string format_console_status_text(const std::string& statusJson) {
  try {
    const simple_json::Value root = simple_json::parse(statusJson);
    if (!root.is_object()) return statusJson;

    const simple_json::Value emptyObject = simple_json::object();
    const simple_json::Value& devices = root.contains("devices") ? root["devices"] : emptyObject;

    std::ostringstream oss;
    oss << "Backend Status\n"
      << "  Name: " << json_string_or(root, "backend") << '\n'
      << "  Started At: " << json_string_or(root, "started_at") << '\n'
      << "  Uptime: " << json_int_or(root, "uptime_sec") << " sec\n"
      << "  Stopping: " << (json_string_or(root, "stopping", "false") == "true" ? "yes" : "no") << '\n'
      << "  Control Listen: " << json_string_or(root, "control_bind_ip") << ':' << json_int_or(root, "control_port") << '\n'
      << "  Sensors Listen: " << json_string_or(root, "sensors_bind_ip") << ':' << json_int_or(root, "sensors_port") << '\n'
      << "  UWB Listen: " << json_string_or(root, "uwb_bind_ip") << ':' << json_int_or(root, "uwb_port") << '\n'
      << "  Auto UUID: " << (json_string_or(root, "auto_uuid_on_connect", "false") == "true" ? "on" : "off") << '\n'
      << "  Auto NTP: " << (json_string_or(root, "auto_ntp_after_uuid", "false") == "true" ? "on" : "off") << '\n'
      << "  Auto Status Poll: " << (json_string_or(root, "auto_sta_status_poll", "false") == "true" ? "on" : "off") << '\n'
      << "  NTP Initial Delay: " << json_int_or(root, "ntp_initial_delay_ms") << " ms\n"
      << "  Retry Interval: " << json_int_or(root, "retry_interval_ms") << " ms\n"
      << "  Max UUID Retries: " << json_int_or(root, "max_uuid_retries") << '\n'
      << "  Max NTP Retries: " << json_int_or(root, "max_ntp_retries") << '\n'
        << "  " << format_devices_summary(devices) << '\n'
      << format_device_list(devices, "sensors", "  Sensors") << '\n'
      << format_device_list(devices, "uwb", "  UWB");
    return oss.str();
  } catch (...) {
    return statusJson;
  }
}

void request_backend_stop(const char* source);

void print_backend_console_help() {
  std::cout << "backend console commands: help, status, status json, quit" << std::endl;
}

void backend_console_loop(SplitBackendServer* server) {
  if (!server) return;
  print_backend_console_help();

  std::string line;
  while (std::getline(std::cin, line)) {
    line = trim_ascii_whitespace(lowercase_copy(line));
    if (line.empty()) continue;

    if (line == "help" || line == "?") {
      print_backend_console_help();
      continue;
    }
    if (line == "status") {
      std::cout << format_console_status_text(server->console_status_json()) << std::endl;
      continue;
    }
    if (line == "status json") {
      std::cout << server->console_status_json() << std::endl;
      continue;
    }
    if (line == "quit" || line == "exit" || line == "stop") {
      request_backend_stop("stdin");
      break;
    }

    std::cout << "unknown command: " << line << std::endl;
    print_backend_console_help();
  }
}

std::atomic<SplitBackendServer*> g_backend_server{nullptr};
std::atomic<bool> g_backend_stop_requested{false};

void request_backend_stop(const char* source) {
  SplitBackendServer* server = g_backend_server.load();
  if (!server) return;
  bool expected = false;
  if (!g_backend_stop_requested.compare_exchange_strong(expected, true)) return;
  sb::Logger::warn(std::string("backend stop requested by ") + (source ? source : "unknown"));
  server->stop();
}

#ifdef _WIN32
BOOL WINAPI backend_console_ctrl_handler(DWORD ctrlType) {
  switch (ctrlType) {
    case CTRL_C_EVENT:
      request_backend_stop("CTRL_C_EVENT");
      return TRUE;
    case CTRL_BREAK_EVENT:
      request_backend_stop("CTRL_BREAK_EVENT");
      return TRUE;
    case CTRL_CLOSE_EVENT:
      request_backend_stop("CTRL_CLOSE_EVENT");
      return TRUE;
    case CTRL_SHUTDOWN_EVENT:
      request_backend_stop("CTRL_SHUTDOWN_EVENT");
      return TRUE;
    default:
      return FALSE;
  }
}
#else
void backend_signal_handler(int sig) {
  switch (sig) {
    case SIGINT:
      request_backend_stop("SIGINT");
      break;
    case SIGTERM:
      request_backend_stop("SIGTERM");
      break;
    default:
      request_backend_stop("signal");
      break;
  }
}
#endif

}

int main(int argc, char* argv[]){
  try {
  BackendMainOptions options;
  std::string optionError;
  if (!parse_backend_options(argc, argv, &options, &optionError)) {
    print_backend_usage(std::cerr, argc > 0 ? argv[0] : "backend");
    if (!optionError.empty()) {
      std::cerr << optionError << std::endl;
    }
    return static_cast<int>(BackendExitCode::InvalidArguments);
  }
  if (options.showHelp) {
    print_backend_usage(std::cout, argc > 0 ? argv[0] : "backend");
    return static_cast<int>(BackendExitCode::Ok);
  }

  if (!options.envFilePath.empty()) {
    std::string envError;
    if (!load_env_file(options.envFilePath, &envError)) {
      std::cerr << envError << std::endl;
      return static_cast<int>(BackendExitCode::InvalidConfig);
    }
  }

  if (options.logDir.empty()) {
    try_get_env_string("BACKEND_LOG_DIR", &options.logDir);
  }

  sb::Logger::init(options.logDir.empty() ? "logs/backend" : options.logDir);
  sb::Logger::set_console_level(resolve_console_log_level(options));
  sb::Logger::info("backend starting...");
  BackendConfigSB cfg;
  cfg.control_bind_ip = "0.0.0.0";
  cfg.sensors_bind_ip = "0.0.0.0";
  cfg.uwb_bind_ip = "0.0.0.0";

  apply_backend_env_overrides(&cfg);
  const std::string configSummary = summarize_backend_config(cfg);
  sb::Logger::info(std::string("config: ") + configSummary);
  if (options.printConfig) {
    std::cout << configSummary << std::endl;
  }
  if (options.checkConfigOnly) {
    sb::Logger::info("backend config check passed");
    return static_cast<int>(BackendExitCode::Ok);
  }

  SplitBackendServer server(cfg);
  g_backend_server.store(&server);
#ifdef _WIN32
  SetConsoleCtrlHandler(backend_console_ctrl_handler, TRUE);
#else
  std::signal(SIGINT, backend_signal_handler);
  std::signal(SIGTERM, backend_signal_handler);
#endif

  if (resolve_console_enabled(options)) {
    std::thread(backend_console_loop, &server).detach();
  }

  server.run();
  g_backend_server.store(nullptr);
  return static_cast<int>(BackendExitCode::Ok);
  } catch (const std::exception& e) {
    sb::Logger::exception("main", e);
    return static_cast<int>(BackendExitCode::FatalException);
  } catch (...) {
    sb::Logger::error("main: unknown fatal exception");
    return static_cast<int>(BackendExitCode::FatalUnknown);
  }
}
