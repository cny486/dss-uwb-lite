# UWB Station Lite 项目开发与交付规范

适用于 `uwb_station_lite/` 及其子目录。继续遵守仓库根目录的 `AGENTS.md`。下列路径除特别注明外均相对 Lite 项目根目录。

## 开发路径

- 固件：`source/firmware/`；上位机后端：`source/host/board_build_package/`；Qt 界面：`source/host/ui_form_app/`。以现有工作区源码为开发基线，不从历史交付包或压缩包还原覆盖源码。
- 构建缓存、中间文件、临时日志和备份放在仓库根目录的 `build/` 下，优先复用 `uwb_station_lite_firmware/`、`uwb_station_lite_backend/`、`uwb_station_lite_ui/` 三个构建目录。

## 默认交付路径与覆盖规则

除非用户明确另有说明，所有最终交付产物统一放在 `output/`，按固定路径覆盖同名旧产物，不按日期、版本或功能另建交付目录。不得默认交付到 `artifacts/`、`output/speedup/` 或其他历史目录。

| 产物 | 固定路径 |
| --- | --- |
| 上位机启动入口 | `output/Start-UWB.cmd`、`output/Start-UWB.ps1` |
| 后端 | `output/bin/backend/backend.exe` |
| Qt 界面 | `output/bin/ui/ui_form_app.exe` |
| 运行库和插件 | `output/bin/` 下对应程序的运行目录，保持加载路径有效 |
| 固件应用镜像 | `output/firmware/DSS.bin` |
| 串口烧录配套文件 | `output/firmware/` 下按烧录参数文件保留相对目录结构 |

- 只覆盖本次成功构建且属于交付范围的产物及必要依赖。禁止清空整个 `output/`，不得覆盖用户配置、标定数据、现场记录或无关文件。
- 交付前核对目标文件与构建结果一致；上位机检查启动脚本实际引用的程序和运行库，固件检查镜像与烧录参数是否匹配。若文件被占用或覆盖失败，明确报告，不得改投其他目录后声称交付成功。

## AI 项目记忆管理

执行项目任务前，必须读取
source/ai-memory/AGENTS.md，
并遵循其中的项目记忆管理规范。

涉及开发、修改、修复、重构等任务时：

1. 开发前读取相关项目记忆。
2. 识别并登记有效用户需求。
3. 检查历史需求和项目约束。
4. 根据需求执行开发及验证。
5. 开发结束后更新项目记忆和交接记录。

纯咨询、只读分析不修改项目记忆。
Git 提交、推送和发布仍须用户明确授权。
