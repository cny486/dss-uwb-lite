# BL-001｜UWB Station Lite 接管时功能基线

2026-12-16 · 情况二 · 关联 [DOC-002](REQUIREMENTS.md)。已有源码和文档骨架，缺原始需求。此页是工作区静态快照，不是产品规格、验收报告或新增任务。所有条目的原始意图、历史选择理由及用户验收均未知。本次未编译、联机、烧录或实测。

## 快照边界

Lite 分支 `imu`，HEAD `c3a767dd9b65e87bfcbe813e7b0e1e493872cb2e`。下列四个文件建档前已有未提交修改。从 Lite 根执行 `git hash-object <路径>` 可比对；指纹不能恢复内容，仅检出 HEAD 不能复现现场。

| 路径 | 工作区 Git 对象指纹 |
|---|---|
| source/firmware/main/imu.c | 8daea1b9f8bc73bac4e82cec5951135a69993922 |
| source/host/board_build_package/src/transport.cpp | b3b71421b2b2e07561142166d54b6c01151a3132 |
| source/host/ui_form_app/src/NavigationDialog.cpp | 3bfbc6848b7ffc589ae4486f8b2326353f377199 |
| source/host/ui_form_app/src/TunnelPages.cpp | 7dd5f75d78cc8649c23779992e01a4d48aeb2581 |

## 功能索引

路径相对 Lite 根：F = `source/firmware/main/`，B = `source/host/board_build_package/`，Q = `source/host/ui_form_app/src/`。CODE 只表示核对过列出的源码片段，DOC 指根目录使用说明，不能代替实际运行结果。行号以快照为准。

| 编号 | 功能与证据 | 还不能确认什么 |
|---|---|---|
| BASE-001 | Wi-Fi · CODE F/main_code.c:239 调用 net_module_init；F/net_utils_ls.c:1505 配置 STA，462 有连接调用 | 现场接入与断线恢复 |
| BASE-002 | TCP · CODE F/tcp_transport.c:113 发起连接；B/include/backend.h:283–287 默认控制 54320、设备 55321、UWB 54322 | 实际监听参数、运行时走哪条连接路径 |
| BASE-003 | UUID · CODE Q/TunnelPages.cpp:1117,1154,1172 有修改请求、响应和确认入口；DOC README.md:44 要求同场末四位唯一 | 设备持久化、重连回读与冲突处理 |
| BASE-004 | 测距 · CODE F/main_code.c:243–252 初始化 DW1000 并投递复位事件；Q/TunnelPages.cpp:906,1628 选择设备对、发起目标测量 | 空口收发、异常重试及精度 |
| BASE-005 | 定位 · CODE Q/TunnelPages.cpp:117,1838 有平面解算定义和调用，输入含测距观测，输出位置及残差 | 几何退化场景、现场误差 |
| BASE-006 | 角色 · CODE Q/TunnelPages.cpp:520,568–569,843,877–886 有初始/推进基站选择、坐标提示及推进站确认 | 重连后角色和坐标是否保留 |
| BASE-007 | 标定 · CODE Q/AppWindow.cpp:7644,14732 有标定反馈窗口和后端结果展示 | 计算、保存及后续应用是否一致 |
| BASE-008 | OTA · CODE F/OTA.c:501,555,562 有准备写分区、选择启动分区和重启调用；DOC README.md:24 描述 SD 暂存 | 实际调用分支、升级与失败恢复 |
| BASE-009 | 红外 · CODE F/main_code.c:241 初始化 RMT，F/rmt.c:1155 有 NEC 发送；DOC README.md:5 描述唤醒 | 发送入口不能证明接收唤醒有效 |
| BASE-010 | 闪灯/重启 · CODE Q/AppWindow.cpp:16047 区分两类回执，F/control.c:1125 有重启调用 | 各命令到设备动作的完整对应 |
| BASE-011 | Qt · CODE source/host/ui_form_app/CMakeLists.txt:125,133,135 将隧道页和导航对话框列入目标；DOC README.md:15 描述四页 | 当前交付程序实际可见页面 |
| BASE-012 | USB 工具 · DOC README.md:23,29–32 描述固件与 UUID 写入、完整重烧覆盖 NVS；CODE F/main_code.c:159–162,265 有自检输出和任务 | 未核 USB 工具本身；离线检查不能证明烧录成功 |
| BASE-013 | IMU 与导航 · CODE 见下方跨端索引。旧说明未充分覆盖此分支 | 采样稳定性、标定和融合精度 |

## 跨端追踪示例：BASE-013

1. Qt：Q/NavigationDialog.cpp:6,23–27 有 requestImu 与标定/融合定位窗口入口。
2. 固件：F/tcp_protocol.c:209 把频率和连接代次交给 imu_request；F/imu.c:235–248 按需创建队列与任务，入队失败返回资源错误。
3. 后端：B/src/transport.cpp:1357 区分 imu_sample 与 imu_status；Qt 在 Q/AppWindow.cpp:14613–14620 处理，Q/TunnelPages.cpp:1201 有刷新入口。

这是查代码的顺序，不是完整链路实测。后续可核对重连前后样本归属；本条不是开发指令。

## 更新边界

接管时不因存在旧源码就认定业务启用，例如 F/main_code.c:207 的 ADC 类型赋值不能证明 Lite 开启了 ADS1220 采样。旧交付说明与现行规则的差异见[项目卡 D-01](PROJECT.md)。以后用需求编号关联 BASE，当前进展写[交接](HANDOFF.md)。纠错附日期和新证据；新版本另立基线，不用后续实现改写本次现场。
