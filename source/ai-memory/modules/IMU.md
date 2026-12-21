# IMU｜当前实现（2026-12-18）

[BASE-013](../BASELINE.md) → [IMU-001、IMU-002、MERGE-001](../REQUIREMENTS.md)。路径相对 source/，Qt 路径前缀为 host/ui_form_app/。

- `firmware/main/imu.c:36–60,249–309,420–445` 保留 1–2000 Hz、同频请求不重启和[定时槽位](../decisions/ADR-001.md)。快照读取连续三次失败才停传；批量入队预留 16 项，拥塞丢弃按样本统计。可选 FIFO 默认关闭，仅芯片 ID 0x68 且 1000/Hz 为 1–256 整数时使用，否则恢复快照分频；FIFO 失步或溢出直接停止。
- `src/TunnelPages.cpp:959–987,1647–1652` 设备页设频，标定、就绪、运行或中断时禁止调频，仍可停传。`src/NavigationDialog.cpp:150` 每次开始标定重新取 selectedHz，不缓存窗口初始值。
- `include/RobotNavigation.h:51–54`、`src/RobotNavigation.cpp:154–235` 按设备时间统计实测频率，低频放宽启动及运行新鲜度，高于 200 Hz 接受有界短缺口。标定至少 5 秒且样本数不低于 rate×4，另检振动及轴向。保留积压恢复、回放修正及 UWB 回退。高频回放上限为 12×rate+2 个快照，实际内存及吞吐待验。
- `src/AppWindow.cpp:14676–14688` 等待主动停传时成功返回 0 Hz 调用 `src/NavigationDialog.cpp:40–48` 释放会话，仅撤销融合代开的跟踪；其他错误或频率异常进入中断处理。

## IMU-014 · Fusion 11

- 新副本默认开启自动回退。firmware/main/imu.c 识别 IMUC 频率位 16，回读配置，IMUW 表示 ±16 g，IMUD 表示 ±8 g。host/board_build_package/src/transport.cpp 输出逐帧量程。NavigationDialog.cpp 与 AppWindow.cpp 在旧固件拒绝参数时重试一次普通请求。
- src/RobotNavigation.cpp 保留校准和陀螺仪严格检查。运行中 100 Hz 及以上孤立加速度饱和时只插补受影响的轴，增加不确定度。两帧连续饱和使本段失效并保留标定，0.5 秒内三帧时中断。TunnelPages.cpp 以灰色虚线箭头展示等待新定位时的历史航向，后续 UWB 点不继承航向。

## IMU-013 · Fusion 10 独立测试版

- CMake 选项 UWB_IMU_FAILOVER 默认关闭。启用时 RobotNavigation 将主机接收和积压容限调为 10 秒，保留设备时序保护及 UWB 回放队列原限值。进入中断状态后仅接纳故障后新测距，3 秒过期，隐藏航向。
- 实时无效位移、分段低可信停车或运动段失效时继续维护姿态，使用 UWB 更新显示。原静止双观测流程重建位置和速度，保留偏置，恢复启动时的纠偏开关。DEBUG 仍显示独立惯性对照。TunnelPages.cpp 启动缺少的跟踪，恢复后仅停止临时代开的跟踪。见[验证](../verification/IMU-013.md)。

## IMU-012 · 完整版 Fusion 09 分段累计（更新 IMU-007、008）

- `include/SegmentIntegrator.h` 仅在分段模式将强振、过大漂移修正或高末速改为低可信提示。保留静止检测、冲击处理、零末速修正、忽略微振与数据故障保护。实时模式延续原判定。
- `src/RobotNavigation.cpp` 停车累计并写日志，`src/TunnelPages.cpp` 绘制累计轨迹。低可信状态延续到纠偏，纯 IMU 对照独立累计。普通终点纠偏保持原限值。低可信点与 UWB 相距超过 0.75 m 时，复用静止双观测恢复，限定每轮残差与两轮位置差各不超过 0.25 m、年龄不超过 3 秒，起步或缺口清除配对。替换末点，不增加段数。见[验证](../verification/IMU-012.md)。

## IMU-011 · 极简版当前算法

标定前后可预选 A/B/D，纯 IMU 启动继承选择，融合启动默认 E。SegmentIntegrator.h 对连续冲击后姿态与重力不符的稳定窗口单独复核，RobotNavigation.cpp 保留被拒绝段进入静止前的位置估计并标明距离不可信，PlanarFilter.h 不用该末速反推零偏。见[停车验证](../verification/IMU-011-stop.md)。

host/ui_form_app_minimal/ 下，include/Measurement.h 保留整窗 A/B/C，SegmentIntegrator.h 对 D 做自适应起停、匀速保护、段内修正与零速约束，PlanarFilter.h 和 src/RobotNavigation.cpp 维护 E 独立位置、速度和水平残偏，按时标回放最近 5 秒。IMU-010 单帧保护仍有效，旧版位置纠偏逻辑已替换。

include/DynamicCalibration.h 在两站基线用稳定端点对照独立积分，最后一趟留出。CalibrationStore.h 按设备保存版本和启用索引。src/NavigationDialog.cpp、DynamicPanel.inc、DynamicRefresh.inc、TunnelPages.cpp 负责分步标定、测距和轨迹选择。见[方案](../decisions/ADR-002.md)、[实录及模拟](../verification/IMU-011.md)、使用说明（历史路径 `output/IMU-Minimal/使用说明.md`，本副本未附带）。

## IMU-010 · 极简版可选融合（历史基线）

2026-12-18 现场补充：极简版 RobotNavigation::sample 在运行时仅为 200 Hz、序号跨 2、设备间隔 7500–12500 μs 且距上次间隔异常至少 25 ms 的孤立缺样授权。Measurement.h 中 Trial 默认严格检查，获准时用两端实测值与完整时间间隔积分，成功后记录。适用于纯 IMU 与融合。标定、就绪缺样仍重置或失效。见 test/imu_gap_test.cpp。

在 host/ui_form_app_minimal/src/NavigationDialog.cpp 分开启动。TunnelPages.cpp 调度跟踪并以紫色虚线区分位置重建。RobotNavigation.cpp 维护最近 5 秒按主机时间对齐的 B 位置，按测量时刻插值并保留后续位移，纯 IMU 积分和姿态不回写。有效残差上限 0.25 m，小偏差修正 60%，超过 0.75 m 连续三组独立且满足运动一致性条件后重建位置。阈值为实验设置。保留 600 点和最后航向，结束时不以 C 替换融合结果。未增加自动停车或速度估计纠偏。见[验证](../verification/IMU-010.md)。

## IMU-009 · 实验副本

独立源码 host/ui_form_app_minimal，沿用设备会话、IMUC、IMUS、IMUD 与地图。NavigationDialog.cpp 手动划定窗口，RobotNavigation.cpp 从开始前 5 秒标定并使用设备微秒间隔。Measurement.h 按陀螺中点姿态扣重力，水平加速度二维独立随机游走滤波，Q=0.02×dt，R 取标定三轴平均方差且至少 0.0004。B 为滤波后积分，C 终点为 B 减末速度乘时长的一半。轨迹同步修正，完全隔离 UWB 观测。参数仅供实验，见[验证](../verification/IMU-009.md)。

## IMU-008 · 分段短移（更新 IMU-007 的分段分支）

- `include/SegmentIntegrator.h` 保留 0.2 秒预缓存。分段模式分别累计连续加速 120 ms、连续转动 40 ms，明显平稳加速或强信号可提前触发。仅在轻扰动期间持续满足速度和转角上限，且约 1 秒后原始与修正位移都很小时撤销疑似起步。保留缺样、强振和 20 秒超时保护。
- `solve/beforeImpact` 全段解算姿态并扣除重力。仅分段模式且已有转动及静止证据，检查短时集中冲击、冲击前水平加减速和冲击后净速度及位移。必要时跳过独立拾取冲击。符合条件才在有效窗口积分及按末速修正，仍执行原异常检查。持续摩擦和中途再移动的识别有局限，见[验证](../verification/IMU-008.md)。
- `src/RobotNavigation.cpp` 在确认起步期间也检查最后运动时刻，避免迟到的 UWB 修改旧停车点。分段失效后保留首次拒绝增量，`src/TunnelPages.cpp` 在本地平面图用橙色虚线显示，恢复时清除。后续候选只记录，不累计。实时融合不裁剪冲击。

## IMU-007 · 手持启停与无效位移（更新 IMU-003 至 IMU-006）

- `include/SegmentIntegrator.h` 的 `feed` 用 0.2 秒预缓存、55 ms 低通均值与均方根判断起步。一般连续 40 ms 确认，强运动或明显超出标定噪声的连续加速度可提前触发。静止仍检查整窗离散度和末速比例，补充约 100 ms 分块的重力方向证据。转向证据和强振拒绝有独立处理。
- `solve` 记录 35 ms 低通残差 RMS 和水平末速修正量。强振超过 1.5 m/s² 且修正量超过 8 cm 和结果距离的 35%，或修正超过 50 cm 和结果距离的 75%，或停车末速超过 0.65 m/s 时，不提交该段。疑似匀速优先等待减速，强振且修正过大时直接拒绝。阈值来自当前软件试验，实际误拒率待测。无距离缩放或强制直行。
- `include/RobotNavigation.h`、`src/RobotNavigation.cpp` 的 `sample/predict` 处理无效段。分段保留旧终点，实时撤回未确认轨迹，保留该段已接纳的 UWB 点或起步点。旧点标失效，停止后续坐标累加。分段硬故障仍中断。实时模式纯 IMU 分段超时且段内有 3 秒内可用 UWB 推算时，保留实时融合，独立对照失效。原始丢帧、饱和及链路中断保护不变。
- `drain/apply` 恢复条件为同一静止期内两轮独立 UWB，首个测距晚于静止边界，第二轮首个测距晚于前一观测时间，间隔至少 100 ms 且在原配对窗口内，单次年龄 ≤3 s、残差与两点间距均 ≤0.25 m。IMU 时间需追至观测到达时间。重新运动或缺样清候选。恢复只重建融合坐标。`src/NavigationDialog.cpp` 对纯 IMU 对照缺段明确提示。详见[回放与验证](../verification/IMU-007.md)。

## IMU-006 · 安装角与停车位置（更新 IMU-003 的终点纠偏条件）

- `src/NavigationDialog.cpp` 和 `src/RobotNavigation.cpp` 的 `start`、`heading` 以狗头地图航向为输入和显示值。参考轴地图角等于狗头航向减去安装偏角。偏角为俯视从参考轴水平投影转到狗头的有符号角，逆时针为正，工作区按设备保存 `Navigation/<key>/mountingDeg`，默认 0°。改轴清零，改参数撤销确认。自动参考只选水平轴。
- `include/SegmentIntegrator.h`、`include/RobotNavigation.h` 和 `src/RobotNavigation.cpp` 的 `predict`、`sample`、`refineTrail` 在 ≥20 Hz 下记录起步、停稳、分段位移和段内 UWB 接纳状态。实时模式无校正段停车时用双端约束重算位移和轨迹，旋转到起步时融合航向。已校正段使用滤波零速约束。独立 IMU 对照不使用 UWB，保留转弯、侧移和倒退。轨迹采样按设备时间对齐，显示最多 600 点。
- `src/TunnelPages.cpp` 记录参与解算的最早测距接收时刻，时间缺失回退至轮次起点。`correctEndpoint` 在分段停车后等待合格 UWB，要求最早时间在该静止窗口内、IMU 已追到观测到达时刻、观测距今 ≤10 s，且符合原有回放及质量门槛。残差 ≤0.25 m、与终点相差 ≤0.75 m 时修正差值的一半，每个停车点最多一次。轻微振动取消后重新计算静止窗口。`src/FusionOperations.inc` 分段详情显示实际终点校正时间。见[软件验证及待验边界](../verification/IMU-006.md)。

## IMU-005 · 搬动后停车

`include/SegmentIntegrator.h:12–43,72–90,125–136,251–260` 原始数据按约 100 ms 分块，角速超过 0.08 rad/s 的累计转动量超过 0.12 rad 且稳定至少 0.85 s 时补充停车证据，允许绕过末速比例门槛；无明显转动仍走原判定。实时模式分段失败后保留检测，分段模式无效位移仍中断。`src/RobotNavigation.cpp:47–84,282–290` 重力校正不直接改变位置，停车倾角约束随历史回放。转动后匀速仍可能误判。[验证](../verification/IMU-005.md)。

## IMU-004 · 自适应静止与短缺口（覆盖下述 IMU-003 缺样规则）

`include/SegmentIntegrator.h:23–65,205–220` 使用标定三轴 RMS、55 ms 低通和静止窗口约束，短缺口累计按每秒 50 ms 衰减，超过 35 ms 拒绝；小于 5 mm 且峰速低于 0.035 m/s 不提交。`src/RobotNavigation.cpp:68–74,271–285,320–322` 20 Hz 以上含 20 Hz，共享静止判定并记录到回放帧，停车速度清零，停止惯性位置传播。分段检测失效时实时回到原约束。[现场验证](../verification/IMU-004.md)。

## IMU-003 · 双模式

- `src/NavigationDialog.cpp:71–78,167–232` 默认实时，独立 UWB 选项；分段至少 20 Hz。`src/TunnelPages.cpp:1182–1185` 纯 IMU 不随 UWB 跟踪关闭。
- `include/SegmentIntegrator.h:38–92,124–200` 预留 0.5 秒，静止至少 0.8 秒和 8 帧，双端零偏与重力约束，线性去除终速残差。疑似匀速继续等待；含预缓存和确认在内超过 20 秒、缺样或异常拒绝提交。
- `src/RobotNavigation.cpp:275–293,476–526` 实时/分段并行，分段只在结算时可用最近 500 ms 内已接受且距离 ≤0.75 m 的 UWB 点等权纠偏，不重复叠加。纯 IMU DEBUG 独立轨迹。[模拟验证](../verification/IMU-003.md)。

[原验证报告](../verification/IMU-001.md) · [吞吐问题](../issues/ISSUE-001.md)。历史实测不能替代合并后的实板验证。

IMU-011 补充　极简版 DynamicPanel.inc、DynamicRefresh.inc 默认取已知坐标固定端点，勾选中间停点后仅动态阶段使用已有补偿测距。CalibrationStore.h 保存参考方式和补偿快照。RobotNavigation::beginAfterCalibration 与 Trial::restartAtRest 保留静止标定、末端姿态和采样时序，重置轨迹与计时。见[验证](../verification/IMU-011-direct.md)。
