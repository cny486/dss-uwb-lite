#pragma once
#include <map>
#include <string>
#include <vector>

// Cmd 模板：
// category: UI 中显示的分类名，用于按功能分组和排序
// name: 英文指令名（如 "AT+NTP"），用于逻辑查找与匹配
// raw:  实际发送的模板字符串（如 "AT+NTP 0"）
// desc: 中文说明，用于在 UI 下拉框中显示
struct CmdTemplate {
	std::string category;
	std::string name;
	std::string raw;
	std::string desc; // 可为空；为空则显示 name
};

extern const std::vector<CmdTemplate> cmd_templates;
