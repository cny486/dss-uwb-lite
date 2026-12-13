#pragma once
#include <string>
#include <vector>

// 告警模板（与 wave 保持一致）：
// name: 指令名（固定 "ERR0"）
// raw:  错误键（例如 "FILE 1"、"GAIN 0" 等）
// desc: 中文说明
struct CmdError {
  std::string name;
  std::string raw;
  std::string desc;
};

extern const std::vector<CmdError> cmd_Error;

// 字节级匹配：在缓冲区中查找 ERR0 告警子帧。
// 命中则返回 true，并输出 rawKey（例如 "GAIN 0"）与中文说明 desc。
// 当前支持两类格式：
// 1) 19 字节旧格式：
//    - 头部："ERR0" 或 "ERR\0"
//    - 结尾："EST" 或 "EAT"
//    - 命令：固定 4 字节（不足则以空格补齐），参数为 8 字节小端
// 2) UWB 接收错误新格式：
//    - "ERR0"/"ERR\0" 后可跟一个 0x00 分隔字节
//    - "UWB0"/"UWB\0" 后可跟一个 0x00 分隔字节
//    - para 为 64 字节，且全部为 0x00
//    - 尾部为 "EOE"
bool match_err0_frame_bytes(const unsigned char* b, int n, std::string& outRawKey, std::string& outDesc);