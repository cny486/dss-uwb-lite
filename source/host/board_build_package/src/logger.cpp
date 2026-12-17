#include "logger.h"
#include <mutex>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <utility>

namespace sb {

static std::mutex g_log_mtx;
static std::string g_log_dir = "logs/backend";
static std::string g_log_date;
static std::ofstream g_log_stream;
static Logger::ConsoleLevel g_console_level = Logger::ConsoleLevel::Info;
static std::function<void(const std::string&, const std::string&)> g_error_handler;
static std::chrono::steady_clock::time_point g_last_file_flush;

static void reopen_log_file_if_needed_locked(const std::string& date){
  std::error_code ec;
  std::filesystem::create_directories(g_log_dir, ec);
  if (g_log_stream.is_open() && g_log_date == date) return;
  if (g_log_stream.is_open()) {
    g_log_stream.flush();
    g_log_stream.close();
  }
  const std::string file = g_log_dir + "/app-" + date + ".log";
  g_log_stream.open(file, std::ios::app);
  if (g_log_stream.is_open()) g_log_date = date;
}

void Logger::init(const std::string& dir){
  std::lock_guard<std::mutex> lk(g_log_mtx);
  g_log_dir = dir.empty()? std::string("logs/backend") : dir;
  std::error_code ec; std::filesystem::create_directories(g_log_dir, ec);
  reopen_log_file_if_needed_locked(today_date());
  // 确保通过管道启动时 stdout/stderr 及时刷新
  std::ios::sync_with_stdio(false);
  g_last_file_flush = std::chrono::steady_clock::now();
}

void Logger::set_console_level(ConsoleLevel level) {
  std::lock_guard<std::mutex> lk(g_log_mtx);
  g_console_level = level;
}

void Logger::set_error_handler(std::function<void(const std::string&, const std::string&)> handler) {
  std::lock_guard<std::mutex> lk(g_log_mtx);
  g_error_handler = std::move(handler);
}

static void notify_error_handler(const std::string& level, const std::string& message) {
  std::function<void(const std::string&, const std::string&)> handler;
  {
    std::lock_guard<std::mutex> lk(g_log_mtx);
    handler = g_error_handler;
  }
  if (handler) handler(level, message);
}

std::string Logger::now_datetime(){
  using namespace std::chrono;
  auto tp = system_clock::now();
  std::time_t t = system_clock::to_time_t(tp);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  std::ostringstream oss; oss<< std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
  return oss.str();
}

std::string Logger::today_date(){
  using namespace std::chrono;
  auto tp = system_clock::now();
  std::time_t t = system_clock::to_time_t(tp);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  std::ostringstream oss; oss<< std::put_time(&tm, "%Y%m%d");
  return oss.str();
}

void Logger::write_line(const char* level, const std::string& msg, bool flushFile){
  std::lock_guard<std::mutex> lk(g_log_mtx);
  reopen_log_file_if_needed_locked(today_date());
  if (!g_log_stream.is_open()) return;
  g_log_stream << Logger::now_datetime() << " [" << level << "] " << msg << "\n";
  const auto now = std::chrono::steady_clock::now();
  const bool urgent = std::string(level) != "INFO";
  if (flushFile || urgent || now - g_last_file_flush >= std::chrono::seconds(1)) {
    g_log_stream.flush();
    g_last_file_flush = now;
  }
}

void Logger::info(const std::string& msg, bool flushFile){
  write_line("INFO", msg, flushFile);
  std::lock_guard<std::mutex> lk(g_log_mtx);
  if (g_console_level > ConsoleLevel::Info) return;
  std::cout << Logger::now_datetime() << " [INFO] " << msg << "\n";
  std::cout.flush();
}

void Logger::warn(const std::string& msg){
  write_line("WARN", msg);
  std::lock_guard<std::mutex> lk(g_log_mtx);
  if (g_console_level > ConsoleLevel::Warn) return;
  std::cout << Logger::now_datetime() << " [WARN] " << msg << "\n";
  std::cout.flush();
}

void Logger::error(const std::string& msg){
  write_line("ERROR", msg);
  notify_error_handler("ERROR", msg);
  std::lock_guard<std::mutex> lk(g_log_mtx);
  if (g_console_level > ConsoleLevel::Error) return;
  std::cerr << Logger::now_datetime() << " [ERROR] " << msg << "\n";
  std::cerr.flush();
}

void Logger::exception(const std::string& where, const std::exception& e){
  std::ostringstream oss; oss << where << ": " << e.what();
  const auto line = oss.str();
  write_line("EXCEPTION", line);
  notify_error_handler("EXCEPTION", line);
  std::lock_guard<std::mutex> lk(g_log_mtx);
  if (g_console_level > ConsoleLevel::Error) return;
  std::cerr << Logger::now_datetime() << " [EXCEPTION] " << line << "\n";
  std::cerr.flush();
}

}
