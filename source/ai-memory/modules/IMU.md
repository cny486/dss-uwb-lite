# IMU｜当前实现（2026-12-17）

[BASE-013](../BASELINE.md) → [IMU-001、IMU-002、MERGE-001](../REQUIREMENTS.md)。路径相对 source/，Qt 路径前缀为 host/ui_form_app/。

- `firmware/main/imu.c:36–60,249–309,420–445` 保留 1–2000 Hz、同频请求不重启和[定时槽位](../decisions/ADR-001.md)。快照读取连续三次失败才停传；批量入队预留 16 项，拥塞丢弃按样本统计。可选 FIFO 默认关闭，仅芯片 ID 0x68 且 1000/Hz 为 1–256 整数时使用，否则恢复快照分频；FIFO 失步或溢出直接停止。
- `src/TunnelPages.cpp:959–987,1647–1652` 设备页设频，标定、就绪、运行或中断时禁止调频，仍可停传。`src/NavigationDialog.cpp:150` 每次开始标定重新取 selectedHz，不缓存窗口初始值。
- `include/RobotNavigation.h:51–54`、`src/RobotNavigation.cpp:154–235` 按设备时间统计实测频率，低频放宽启动及运行新鲜度，高于 200 Hz 接受有界短缺口。标定至少 5 秒且样本数不低于 rate×4，另检振动及轴向。保留积压恢复、回放修正及 UWB 回退。高频回放上限为 12×rate+2 个快照，实际内存及吞吐待验。
- `src/AppWindow.cpp:14676–14688` 等待主动停传时成功返回 0 Hz 调用 `src/NavigationDialog.cpp:40–48` 释放会话，仅撤销融合代开的跟踪；其他错误或频率异常进入中断处理。

## IMU-005 · 搬动后停车

`include/SegmentIntegrator.h:12–43,72–90,125–136,251–260` 原始数据按约 100 ms 分块，角速超过 0.08 rad/s 的累计转动量超过 0.12 rad 且稳定至少 0.85 s 时补充停车证据，允许绕过末速比例门槛；无明显转动仍走原判定。实时模式分段失败后保留检测，分段模式无效位移仍中断。`src/RobotNavigation.cpp:47–84,282–290` 重力校正不直接改变位置，停车倾角约束随历史回放。转动后匀速仍可能误判。[验证](../verification/IMU-005.md)。

## IMU-004 · 自适应静止与短缺口（覆盖下述 IMU-003 缺样规则）

`include/SegmentIntegrator.h:23–65,205–220` 使用标定三轴 RMS、55 ms 低通和静止窗口约束，短缺口累计按每秒 50 ms 衰减，超过 35 ms 拒绝；小于 5 mm 且峰速低于 0.035 m/s 不提交。`src/RobotNavigation.cpp:68–74,271–285,320–322` 20 Hz 以上含 20 Hz，共享静止判定并记录到回放帧，停车速度清零，停止惯性位置传播。分段检测失效时实时回到原约束。[现场验证](../verification/IMU-004.md)。

## IMU-003 · 双模式

- `src/NavigationDialog.cpp:71–78,167–232` 默认实时，独立 UWB 选项；分段至少 20 Hz。`src/TunnelPages.cpp:1182–1185` 纯 IMU 不随 UWB 跟踪关闭。
- `include/SegmentIntegrator.h:38–92,124–200` 预留 0.5 秒，静止至少 0.8 秒和 8 帧，双端零偏与重力约束，线性去除终速残差。疑似匀速继续等待；含预缓存和确认在内超过 20 秒、缺样或异常拒绝提交。
- `src/RobotNavigation.cpp:275–293,476–526` 实时/分段并行，分段只在结算时可用最近 500 ms 内已接受且距离 ≤0.75 m 的 UWB 点等权纠偏，不重复叠加。纯 IMU DEBUG 独立轨迹。[模拟验证](../verification/IMU-003.md)。

[原验证报告](../verification/IMU-001.md) · [吞吐问题](../issues/ISSUE-001.md)。历史实测不能替代合并后的实板验证。
