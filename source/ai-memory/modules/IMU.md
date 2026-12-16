# IMU｜当前实现（2026-12-16）

[BASE-013](../BASELINE.md) → [IMU-001](../REQUIREMENTS.md)；new，950a0a5 之后的本地修改，并非该提交内的实现。以下路径相对 source/。

- 固件 `firmware/main/imu.c:131–224`：同频请求不重置周期；[周期定时](../decisions/ADR-001.md)跳过错过的时隙，不补造数据。连续三次读取失败停传并返回 IO 错误。
- Qt 路径前缀 `host/ui_form_app/`。`src/TunnelPages.cpp:713–724,1236–1245` 设备页设频，`src/NavigationDialog.cpp:60–90` 取 selectedHz 供标定使用。`include/RobotNavigation.h:36–40` 的 active 只含 Running、Interrupted，不能据此断言所有标定阶段都锁频。
- `src/RobotNavigation.cpp:88–104,124–136,152–157`：按设备时间统计频率，低频放宽新鲜度，高频允许短缺口；静止标定至少 5 秒且样本数量不低于 rate×4，另检振动及轴向。融合逐帧处理。通过标定不等于满速。

- [IMU-002](../REQUIREMENTS.md)：`host/ui_form_app/src/AppWindow.cpp:14630–14638` 等待停传时收到成功 0 Hz 应答，走 `host/ui_form_app/src/NavigationDialog.cpp:26–34` 的 stopNavigation，解除运行或中断会话锁，只撤销融合代开的跟踪。普通断流保留中断状态。

[验证报告](../verification/IMU-001.md) · [吞吐问题](../issues/ISSUE-001.md)。下次触及采样或融合时重新核对频率来源、时间戳和实测覆盖率。