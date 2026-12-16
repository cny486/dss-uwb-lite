# 项目卡｜UWB Station Lite

2026-12-16 初查。本目录向上两级是 Lite Git 根目录。下列证据路径相对 Lite 根目录，`../` 为本机外层工程，不是 Lite 仓库的一部分。换机若缺少原规范或说明，保留本卡约束，先核实缺失依据。这里只记录开发导航，不代表当前设备或交付包已验证。

## 目标和边界

按 `README.md:1–17`，Lite 用于隧道内初始基站、推进基站与机器狗之间的 UWB 测距定位，包含 Wi-Fi、红外、闪灯与 OTA。说明标注 V1.1-UWB.1，不等于已核实的现场版本。不要把原项目的 ADS1220 业务采样、GPS 启动和业务录盘作为 Lite 的默认需求。

## 按任务查源码

| 涉及范围 | 实现入口与证据 | 上层 build 下优先复用的目录 |
|---|---|---|
| ESP32-S3 固件 | `source/firmware/CMakeLists.txt:7` → DSS | `uwb_station_lite_firmware/` |
| C++ 后端 | `source/host/board_build_package/CMakeLists.txt:13` → backend | `uwb_station_lite_backend/` |
| Qt 界面 | `source/host/ui_form_app/CMakeLists.txt:125` → ui_form_app | `uwb_station_lite_ui/` |

修改界面文案先查 Qt；若涉及数据来源，追到后端，再判断是否涉及固件。构建前确认本机工具链和缓存对应的源码目录，版本待核实。

## 约束与决策依据

- `../AGENTS.md:3–11,68–86`：先声明行为；Git 写操作需明确要求；默认不新增回归测试，不运行项目 Python 测试。按改动使用已有非 Python 检查、适用构建和实板验证。
- `AGENTS.md:5–24`：开发以当前 source 为准，不从压缩包覆盖。构建缓存放上层 build，不清空 output，不覆盖标定和现场数据。
- **差异 D-01**：`README.md:36–42` 写的是 artifacts 交付布局；现行 Lite 规范明确指定 output。新交付按规范使用 `output/Start-UWB.cmd` 和 `output/firmware/DSS.bin` 等固定位置；旧包使用说明与当前开发交付不是同一依据。未改原说明，实际包内容需另验。
