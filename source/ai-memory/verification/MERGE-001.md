# MERGE-001｜合并验证 2026-12-17

本地 new e5b0023 合入 68a1f10。IMU-001、IMU-002 场景复核，非现场验收。6 个冲突文件已解决。保留统一频率、批量发送及确认停传解锁，整合队列保护、可选 FIFO、导航和隧道逻辑。

- 构建：分别对 ../build/uwb_station_lite_{firmware,backend,ui} 执行 cmake --build 对应目录 -j 4，通过。交付 output 三个二进制与构建逐字节一致，flash_args 和三项配套镜像一致。DSS.bin SHA256 ad802f842d34bba91caf2560ac0a38469fffa07a4b1e7e69e7baf2bbdae181f1。
- Qt CTest：独立复跑先缺 DLL、后缺 offscreen；使用交付 UI 运行库及 Qt 6.9.1 SDK plugins，QT_QPA_PLATFORM=offscreen ctest --test-dir ../build/uwb_station_lite_ui --output-on-failure，9/9。FIFO 轮询和中断仅语法检查，实板默认关闭。
- 两板分别获授权，分区表比对、原应用备份及校验后仅写活动槽，verify_flash 通过，启动 ELF 前缀 02071a4db。第一板 ota_0 两个 I2C 地址无应答，六档状态 2；第二板 ota_1 经热点接新后端，六档起停均状态 0，已停传并关闭临时后端。备份见上层 build/merge001/{original.bin,com24/original.bin}，仅本机。

|设置 Hz|帧数|实收帧/s|序号不连续次数|
|---:|---:|---:|---:|
|1|12|1.000|0|
|100|1226|99.995|0|
|200|2468|199.995|0|
|500|6140|499.909|1|
|1000|12276|998.898|14|
|2000|21438|1744.115|3075|

每档约 12.5 秒，(帧数−1)/首末设备时间差，缺口次数非缺帧总数。2000 Hz 约 87.2%，[ISSUE-001](../issues/ISSUE-001.md) 仍未解决。不能等同于独立传感器采样率。

上层 build/imu001-merge001com24-*.jsonl 经 build/merge001/sim/live.sh 回放，六档均 Ready → Running，旧应答保持锁定、成功 0 Hz 解锁。模拟时钟按设备时间推进、应答注入，使用实际导航算法和提取的控件逻辑；另有六档理想输入模拟通过。非完整 GUI 实机操作，不覆盖网络到达抖动、多站实测、运动精度、长稳或 OTA 升级。默认 git diff --check HEAD 报远端既有 CRLF，按 cr-at-eol 检查通过。
