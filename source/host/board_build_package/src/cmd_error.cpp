#include <vector>
#include <string>
#include <array>
#include <cstring>
#include <cstdint>
#include "cmd_error.h"

// 告警映射：设备以 ERR0 19B 上报，后端解析 raw 键并映射到中文说明
const std::vector<CmdError> cmd_Error = {
    {"ERR0", "GAIN 0", "i2c修改阻值失败"},
    {"ERR0", "FILE 0", "sd卡挂载失败"},
    {"ERR0", "FILE 1", "sd卡写入失败"},
    {"ERR0", "DATA 0", "ADC convert num = 0，1220读数失败"},
    {"ERR0", "PPS 1",  "主机在红外触发阶段受到干扰，退出PPS"},
    {"ERR0", "PPS 2",  "从机在红外触发阶段受到干扰，退出从机状态"},
    {"ERR0", "PPS 3",  "从机在接收主机时间包时受到干扰，退出从机状态"},
    {"ERR0", "UWB 0",  "uwb接收错误"},
    {"ERR0", "DATA 255", "UWB 专用版未启用采样"},
    {"ERR0", "REC 255", "UWB 专用版未启用录盘"},
    {"ERR0", "GPS 255", "UWB 专用版未启用 GPS"},
    {"ERR0", "FILE 255", "UWB 专用版未启用业务文件操作"},
    {"ERR0", "RM 255", "UWB 专用版未启用业务文件操作"},
    {"ERR0", "ADS 255", "UWB 专用版未启用采样"},
    {"ERR0", "SR 255", "UWB 专用版未启用采样"},
    {"ERR0", "GAIN 255", "UWB 专用版未启用采样"},
    {"ERR0", "OFST 255", "UWB 专用版未启用采样"},
    {"ERR0", "TEST 255", "UWB 专用版未启用采样同步测试"},
};

// 生成 19 字节模板：头 4B ERRx + 4B CMD + 8B 小端参数 + 3B 尾
static std::array<unsigned char, 19> make_template(const std::string& cmd, uint64_t val, bool errNull, const char tail[3]){
    std::array<unsigned char, 19> out{};
    // ERR0 或 ERR\0
    out[0] = 'E'; out[1] = 'R'; out[2] = 'R'; out[3] = errNull ? 0x00 : '0';
    // 命令 4 字节，不足补空格
    for (int i=0;i<4;++i){ char c = (i < (int)cmd.size()) ? cmd[i] : 0x00; out[4+i] = (unsigned char)c; }
    // 参数 8 字节小端
    for (int t=0;t<8;++t){ out[8+t] = (unsigned char)((val >> (8*t)) & 0xFF); }
    // 结尾支持 EST、EAT 或 EOE
    out[16] = (unsigned char)tail[0]; out[17] = (unsigned char)tail[1]; out[18] = (unsigned char)tail[2];
    return out;
}

// 将 rawKey（如 "FILE 1"）拆解成 CMD 与数值
static bool parse_raw_key(const std::string& rawKey, std::string& cmd, uint64_t& val){
    cmd.clear(); val = 0ULL;
    if (rawKey.empty()) return false;
    // 简单分割：第一个空格之前为命令，之后为十进制数值
    size_t p = rawKey.find(' ');
    if (p == std::string::npos){ cmd = rawKey; val = 0ULL; return true; }
    cmd = rawKey.substr(0, p);
    try{
        val = (uint64_t)std::stoull(rawKey.substr(p+1));
    }catch(...){ val = 0ULL; }
    return true;
}

static std::string find_desc(const std::string& name, const std::string& rawKey){
    for (const auto& ce : cmd_Error){
        if (ce.name == name && ce.raw == rawKey) return ce.desc;
    }
    return std::string();
}

/*
static bool match_err0_uwb_zero_frame_bytes(const unsigned char* b, int n, std::string& outRawKey, std::string& outDesc){
    if (!b || n < 75) return false;
    for (int i = 0; i + 75 <= n; ++i){
        if (!(b[i + 0] == 'E' && b[i + 1] == 'R' && b[i + 2] == 'R' && (b[i + 3] == '0' || b[i + 3] == 0x00))) continue;

        int pos = i + 4;
        if (pos < n && b[pos] == 0x00) ++pos;
        if (pos + 4 + 64 + 3 > n) continue;

        if (!(b[pos + 0] == 'U' && b[pos + 1] == 'W' && b[pos + 2] == 'B' && (b[pos + 3] == '0' || b[pos + 3] == 0x00))) continue;
        pos += 4;
        if (pos < n && b[pos] == 0x00) ++pos;
        if (pos + 64 + 3 > n) continue;

        bool allZero = true;
        for (int k = 0; k < 64; ++k){
            if (b[pos + k] != 0x00){
                allZero = false;
                break;
            }
        }
        if (!allZero) continue;

        pos += 64;
        if (!(b[pos + 0] == 'E' && b[pos + 1] == 'O' && b[pos + 2] == 'E')) continue;

        outRawKey = "UWB 0";
        outDesc = find_desc("ERR0", outRawKey);
        if (outDesc.empty()) outDesc = "uwb接收错误";
        return true;
    }
    return false;
}
*/

bool match_err0_frame_bytes(const unsigned char* b, int n, std::string& outRawKey, std::string& outDesc){
    if (!b || n < 19) return false;
    // 预生成所有模板（4 组合）并进行滑窗匹配
    struct Tmpl { std::array<unsigned char,19> bytes; const CmdError* src; };
    std::vector<Tmpl> tmpls; tmpls.reserve(cmd_Error.size()*6);
    static const char tail_est[3] = {'E', 'S', 'T'};
    static const char tail_eat[3] = {'E', 'A', 'T'};
    static const char tail_eoe[3] = {'E', 'O', 'E'};
    for (const auto& ce : cmd_Error){
        if (ce.name != "ERR0") continue;
        std::string cmd; uint64_t val = 0ULL; if (!parse_raw_key(ce.raw, cmd, val)) continue;
        // 六种组合：ERR0/ERR\0 × EST/EAT/EOE
        Tmpl t1; t1.bytes = make_template(cmd, val, false, tail_est); t1.src = &ce; tmpls.push_back(t1);
        Tmpl t2; t2.bytes = make_template(cmd, val, false, tail_eat); t2.src = &ce; tmpls.push_back(t2);
        Tmpl t3; t3.bytes = make_template(cmd, val, false, tail_eoe); t3.src = &ce; tmpls.push_back(t3);
        Tmpl t4; t4.bytes = make_template(cmd, val, true , tail_est); t4.src = &ce; tmpls.push_back(t4);
        Tmpl t5; t5.bytes = make_template(cmd, val, true , tail_eat); t5.src = &ce; tmpls.push_back(t5);
        Tmpl t6; t6.bytes = make_template(cmd, val, true , tail_eoe); t6.src = &ce; tmpls.push_back(t6);
    }
    // 滑窗匹配
    for (int i=0; i + 19 <= n; ++i){
        for (const auto& t : tmpls){
            if (std::memcmp(b + i, t.bytes.data(), 19) == 0){
                outRawKey = t.src->raw;
                outDesc   = t.src->desc;
                return true;
            }
        }
    }
    return false;
}
