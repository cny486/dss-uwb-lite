#include <string>
#include <vector>

#include "cmd_templates.h"

// 约定：name 用于内部匹配，raw 是 UI 生成 19 字节 AT 帧时使用的模板，
// desc 用于 UI 展示。这里仅保留 CURRENT_AT_COMMANDS.md 中当前固件可执行、
// 且适合直接从指令选择窗口发送的命令。
const std::vector<CmdTemplate> cmd_templates = {
    {"", "", "", "请选择AT指令"},

    // 查询类
    {"查询类", "AT+UUID", "AT+UUID 0", "查询设备UUID"},
    {"查询类", "AT+BAT",  "AT+BAT 0",  "查询电池电压"},
    {"查询类", "AT+STA",  "AT+STA 0",  "查询设备状态"},
    {"查询类", "AT+CDRF", "AT+CDRF 0", "查询CPU漂移状态"},
    {"查询类", "AT+GAIN", "AT+GAIN 5", "查询当前二级增益"},
    //{"查询类", "AT+OTA",  "AT+OTA 0",  "查询固件版本"},
    //{"查询类", "AT+CFG",  "AT+CFG 0",  "查询设备配置"},

    // 网络与采样
    {"网络与采样", "AT+WIFI", "AT+WIFI 0",  "关闭Wi-Fi"},
    {"网络与采样", "AT+WIFI", "AT+WIFI 11", "开启Wi-Fi"},
    {"网络与采样", "AT+TCP",  "AT+TCP 0",   "关闭TCP连接"},
    {"网络与采样", "AT+TCP",  "AT+TCP 1",   "重新连接TCP"},
    {"网络与采样", "AT+DATA", "AT+DATA 0",  "停止采样"},
    {"网络与采样", "AT+DATA", "AT+DATA 1",  "开始采样"},
    {"网络与采样", "AT+DATA", "AT+DATA 2",  "停止实时TCP数据输出"},
    {"网络与采样", "AT+DATA", "AT+DATA 3",  "开始实时TCP数据输出"},
    {"网络与采样", "AT+REC",  "AT+REC 0",   "停止SD卡采样记录"},
    {"网络与采样", "AT+REC",  "AT+REC 1",   "开始SD卡采样记录"},

    // 配置与文件
    {"配置与文件", "AT+CFG",  "AT+CFG 1",  "将当前配置保存到SD卡"},
    {"配置与文件", "AT+CFG",  "AT+CFG 2",  "从SD卡加载设备配置"},
    {"配置与文件", "AT+CFG",  "AT+CFG 3",  "查询设备状态（CFG兼容入口）"},
    {"配置与文件", "AT+FILE", "AT+FILE 0", "危险：删除全部SD卡数据文件"},
    // UI 会把 0x1FFF 展开成固件要求的 0x1FFFFFFFFFFFFFFF。
    {"配置与文件", "AT+FILE", "AT+FILE 0x1FFF", "上传全部SD卡历史数据文件"},
    {"配置与文件", "SD_UPLOAD_MANIFEST", "SD_UPLOAD_MANIFEST", "SD Manifest 协议上传"},
    {"电源管理", "AT+SLPC", "AT+SLPC 0", "取消持久化自动睡眠"},
    {"电源管理", "AT+IRWK", "AT+IRWK 1", "开启红外唤醒"},
    {"电源管理", "AT+IRWK", "AT+IRWK 0", "关闭红外唤醒"},

    /*
    // 采样率
    {"采样率", "AT+SR", "AT+SR 0", "设置采样率为2000 SPS"},
    {"采样率", "AT+SR", "AT+SR 1", "设置采样率为1200 SPS"},
    {"采样率", "AT+SR", "AT+SR 2", "设置采样率为660 SPS"},
    {"采样率", "AT+SR", "AT+SR 3", "设置采样率为350 SPS"},
    {"采样率", "AT+SR", "AT+SR 4", "设置采样率为180 SPS"},
    {"采样率", "AT+SR", "AT+SR 5", "设置采样率为90 SPS"},
    {"采样率", "AT+SR", "AT+SR 6", "设置采样率为40 SPS"},
    */

    // 授时与同步测试
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 15", "允许全部授时来源（默认）"},
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 0", "禁止全部来源修改设备时间"},
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 1", "仅允许NTP授时"},
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 2", "仅允许RMT授时"},
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 4", "仅允许UWB授时"},
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 8", "仅允许GPS授时"},
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 14", "允许RMT/UWB/GPS，禁止NTP授时"},
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 13", "允许NTP/UWB/GPS，禁止RMT授时"},
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 11", "允许NTP/RMT/GPS，禁止UWB授时"},
    {"授时来源过滤", "AT+TSRC", "AT+TSRC 7", "允许NTP/RMT/UWB，禁止GPS授时"},
    {"授时与同步", "AT+NTP",  "AT+NTP 0",  "发起一次TCP NTP授时"},
    {"授时与同步", "AT+GPS",  "AT+GPS 0",  "关闭GPS/PPS"},
    {"授时与同步", "AT+GPS",  "AT+GPS 1",  "开启GPS/PPS（同时退出同步测试）"},
    {"授时与同步", "AT+TEST", "AT+TEST 0", "退出时间同步测试"},
    {"授时与同步", "AT+TEST", "AT+TEST 1", "进入时间同步测试（同时停用GPS）"},
    {"授时与同步", "AT+PPS",  "AT+PPS 0",  "禁用PPS/RMT"},
    {"授时与同步", "AT+PPS",  "AT+PPS 1",  "PPS/RMT仅处理控制命令"},
    {"授时与同步", "AT+PPS",  "AT+PPS 2",  "PPS/RMT从机：接收授时帧"},
    {"授时与同步", "AT+PPS",  "AT+PPS 3",  "PPS/RMT主机：发送授时帧"},

    // UWB：角色、地址和信道组合命令由 UWB 控制面板动态编码。
    {"UWB", "AT+UWB",  "AT+UWB 0",          "关闭UWB"},
    {"UWB", "AT+UWB",  "AT+UWB 0x00010000", "复位UWB并进入空闲模式"},
    {"UWB", "AT+BROD", "AT+BROD 1",         "启动UWB授时广播（每5秒一次）"},
    {"UWB", "AT+BROD", "AT+BROD 2",         "停止UWB授时广播"},
    {"UWB", "AT+BROD", "AT+BROD 3",         "UWB广播：从机删除全部SD数据"},
    {"UWB", "AT+BROD", "AT+BROD 4",         "UWB广播：从机开始采样"},
    {"UWB", "AT+BROD", "AT+BROD 5",         "UWB广播：从机二级增益设为40"},
    {"UWB", "AT+BROD", "AT+BROD 6",         "UWB广播：从机二级增益设为20"},
    {"UWB", "AT+BROD", "AT+BROD 7",         "UWB广播：开启Wi-Fi"},
    {"UWB", "AT+BROD", "AT+BROD 8",         "UWB广播：关闭Wi-Fi"},
    {"UWB", "AT+BROD", "AT+BROD 9",         "UWB广播：重启TCP"},
    {"UWB", "AT+BROD", "AT+BROD 10",        "UWB广播：关闭TCP"},

    // 本地控制
    {"本地控制", "AT+LED", "AT+LED 0", "双灯闪烁"},
    {"本地控制", "AT+LED", "AT+LED 1", "LED1连续闪烁三次"},
    {"本地控制", "AT+LED", "AT+LED 2", "LED2连续闪烁三次"},
    {"本地控制", "AT+LED", "AT+LED 3", "LED2快速闪烁三次"},
    {"本地控制", "AT+RST", "AT+RST 0", "危险：立即重启设备"},
    {"本地控制", "AT+RST", "AT+RST 1", "高危：恢复出厂并删除全部数据"},

    // 当前固件不支持或仅有占位行为，保留注释便于追溯旧版 UI。
    // {"AT+AVG",  "AT+AVG 0",          "旧版：请求平均值（当前固件不识别）"},
    // {"AT+BROD", "AT+BROD 0",         "旧版：广播上一条指令（当前参数无效）"},
    // {"AT+DATA", "AT+DATA 4",         "占位：当前不会写入SD卡，请使用REC 1"},
    // {"AT+DATA", "AT+DATA 5",         "旧版：停止写SD卡，请使用REC 0"},
    // {"AT+SLEP", "AT+SLEP 0",         "兼容旧版：当前运行周期立即睡眠"},
    // {"AT+PPS",  "AT+PPS 4..17",      "当前固件不支持"},
    // {"AT+UWB",  "AT+UWB 1/2",        "旧编码错误：命令码应写入para的bits16..31"},
    // {"AT+BROD", "AT+BROD 7..10",     "硬件端新增 Wi-Fi/TCP 广播控制"},
};
