#pragma once
#include <functional>
#include <string>

namespace sb {

class Logger {
public:
  enum class ConsoleLevel {
    Info = 0,
    Warn = 1,
    Error = 2,
    None = 3,
  };

  // 初始化日志目录（默认 logs/backend）
  static void init(const std::string& dir = "logs/backend");
  static void set_console_level(ConsoleLevel level);
  static void set_error_handler(std::function<void(const std::string&, const std::string&)> handler);

  static void info(const std::string& msg, bool flushFile = false);
  static void warn(const std::string& msg);
  static void error(const std::string& msg);
  static void exception(const std::string& where, const std::exception& e);

private:
  static void write_line(const char* level, const std::string& msg, bool flushFile = false);
  static std::string now_datetime(); // YYYY-MM-DD HH:MM:SS
  static std::string today_date();   // YYYYMMDD
};

}
