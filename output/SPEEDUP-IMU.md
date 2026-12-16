# 机器狗 UWB 与 IMU 融合定位优化版

2026-12-16 · `speedup-imu` · 基于 `imu` 提交 `c3a767d`

本分支保存 speedup 优化版的 Windows 上位机、后端、配套固件源码和测试。适用于一台装有 IMU 的机器狗标签配合普通 UWB 基站。机器狗行走由操作员控制，联调时不要用待验位置控制运动。

**模块 ID 的适配固件仍待硬件工程师交付。** 目前仅有硬件方反馈，尚未用新版固件验证模块识别、数据连续性和定位精度。下列回放结果不能作为实机验收结论。

## 1. 启动与现场操作

1. 先启动 `build-mingw/bin/backend/backend.exe`，再启动 `build-mingw/bin/ui/ui_form_app.exe`。使用同一套程序，检查设备在线、身份无冲突、角色为机器狗。初次联调建议保持 100 Hz 和标准测距。
2. 核对至少三台在线且不共线的参考站坐标和标签高度。先用 UWB 单次定位核对起点，记录静止时的坐标波动。只有一台标签、没有基站时，可以测试采集、标定和相对转向，无法验证 UWB 纠偏。
3. 打开「IMU 标定」。点击「使用当前有效 UWB 位置」取最近不足 3 秒的有效位置。实时定位已开启时可以等待下一次有效结果，取到一次后自动结束等待。也可手填标签中心的已知坐标，单位为米。
4. 在高级设置中选择实际朝向狗头的前向参考轴。航向以地图 +X 为 0°，逆时针为正。若 X 表示隧道宽度、Y 表示长度，所选参考轴与狗头都朝 +Y 时填 90°。自动选轴只选择水平参考，无法识别狗头。静止标定期间避免移动或缓慢转动。
5. 点击「开始 / 重新静止标定」，持续静止 5 秒。通过后保持不动，核对起点与航向，勾选「已确认起点和参考轴的地图航向」，点击「开始融合定位」。按钮仍为灰色时检查是否仍在等待取点、IMU 回执或最新样本。
6. 启动后保持实时定位，关闭纯 IMU DEBUG。沿 +Y 走 5 米，停 15 秒，再原路返回。正常移动不用重复点击融合。若启动前已挪动机器狗，重新确认起点后再标定。

### 如何判断融合是否工作

查看地图「定位点详情」里的最近实测、上次融合校正和显示点时间。**校正时间持续前移**才说明 UWB 正在参与纠偏。单看箭头、坐标刷新或橙色纯 IMU 轨迹无法判断。

| 界面状态 | 含义与处理 |
| --- | --- |
| 起点推算 · 等待首次校正 | 当前从起点推算。检查参考站、几何条件、残差和测距耗时 |
| 融合推算 | 已融合过 UWB。继续观察后续校正时间是否推进 |
| 仅 UWB 实测 | 显示近期独立 UWB 坐标，有效期 3 秒。检查 IMU 状态 |
| 等待 IMU 补齐 | 上位机收样滞后。先观察补齐情况，避免反复重启标定 |
| 位置过期 · 保留末次位置 | 地图保留最后可信点。记录超时、IMU 等待或不确定度提示，不能把该点当作当前位置 |
| 需重新标定 | 检查设备重启、连接切换、采样断流和饱和情况。设备稳定后重新核对位置、航向并静止标定 |

## 2. 相对原版的变化

| 部分 | 优化版行为 | 代码 |
| --- | --- | --- |
| IMU 连续性 | 主机超过 500 ms 未收到新样本时暂停可信推算。设备时间线仍连续且积压追到 200 ms 以内可恢复。接收或积压超过 2 秒、时间线重置、严重缺样或传感器饱和仍会中断 | [RobotNavigation.cpp](../source/host/ui_form_app/src/RobotNavigation.cpp) |
| 短缺样与静止 | 运行中对孤立缺一帧做受限积分并增加不确定度。连续缺样和静止标定阶段采用更严格的检查。联合使用重力、角速度、持续加速度及 UWB 位移，降低静止漂移和往返误判 | [导航测试](../source/host/ui_form_app/test/robot_navigation_test.cpp) |
| 测距时间 | 取最终解算采用的各站收包时间均值，缺少完整时间时取整轮中点。定时跟踪观测最多回放 10 秒，其他观测最多 5 秒，等待 IMU 补齐的队列最多保留 2 秒 | [TunnelPages.cpp](../source/host/ui_form_app/src/TunnelPages.cpp) |
| 可信推算 | 从起点或上次校正的观测时刻计时。`Navigation/predictionMs` 默认 10000 ms，可设 0～10000，0 关闭推算。水平不确定度达到 3 米时也会暂停可信推算。回放旧观测不会把它标为刚刚测得 | [NavigationDialog.cpp](../source/host/ui_form_app/src/NavigationDialog.cpp) |
| OTA | 区分传输、尾包确认和烧录。尾包未确认时允许超时释放，迟到回执不能影响新任务。实板烧录需另行验收 | [ota.cpp](../source/host/board_build_package/src/ota.cpp) |

保留 speedup 的弯道定位、自动选站、重新推进、工程调试、仿真及标准和快速测距。扫码处理文件 `FusionScan.inc` 和 `FusionScanInput.inc` 沿用原实现。测距协议见[测距联调](../source/RANGING.md)，IMU 报文布局见[原版说明第 2 节](IMU融合定位功能与算法说明.md)。本分支的时限与恢复行为以上表和实际源码为准。

## 3. 模块 ID 与新版固件联调

当前[采集代码](../source/firmware/main/imu.c)在 I²C 地址 `0x68` 和 `0x69` 探测，接受的 `WHO_AM_I` 值为 `0x68` 和 `0x70`。总线地址、芯片识别值和 UWB 设备编号各有含义。先请硬件方明确此次反馈涉及哪种 ID，保留芯片型号、实读值、固件版本及启动日志。

[固件配置](../source/firmware/main/Kconfig.projbuild)中的 `DSS_IMU_FIFO` 默认关闭，当前仅对已确认的 `0x68` 路径启用 FIFO。中断引脚 `DSS_IMU_INT_GPIO` 默认 -1。核实芯片规格、量程、采样周期和实际接线后再决定是否启用。收到新固件源码时应逐项核对上述两个文件，避免覆盖硬件方的新适配。

| 复测顺序 | 记录内容 |
| --- | --- |
| 识别与上报 | 同一块板重新上电，记录固件版本、识别结果、IMUC 设定频率、IMUS 状态及 IMUD 序号和设备微秒时间。核对静止加速度模长接近 1 g，角速度可有零偏 |
| 固定位置 | 基站位置、天线高度及安装方向保持不变。纯 UWB 和融合各静止至少 60 秒，记录波动范围、校正次数和过期时长 |
| 往返与恢复 | 按第 1 节走同一路线。记录转向和到达标记的时刻、终点误差、短时遮挡后的恢复时间，以及是否要求重新标定 |
| 排查慢轮 | 工程调试中查看 `navigation_observation` 的 `age_ms`、`rmse_m`、`candidate`、`corrected_now` 和后续 `last_correction_ms`。本轮尚未纠偏可能仍在等 IMU 补齐，应结合后续记录判断 |

## 4. Windows 构建与测试

使用 CMake、Qt 6.9.1 MinGW 64 位和 MinGW 13.1。安装匹配的 Qt Widgets、Network、Concurrent、PrintSupport、OpenGL 和 Data Visualization 组件。按本机实际安装位置修改前两行，在仓库根目录用 PowerShell 执行。构建不会烧录板卡。

```powershell
$qt = 'D:/Qt/6.9.1/mingw_64'
$env:Path = "D:/Qt/Tools/mingw1310_64/bin;$qt/bin;$env:Path"
$out = "$($PWD.Path)/build-mingw/bin"
cmake -S source/host/board_build_package -B build-mingw/backend-project-debug -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release "-DBACKEND_OUTPUT_DIR:PATH=$out/backend"
cmake --build build-mingw/backend-project-debug --parallel 4
cmake -S source/host/ui_form_app -B build-mingw/ui-project-debug -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON "-DCMAKE_PREFIX_PATH=$qt" "-DUI_OUTPUT_BIN_ROOT:PATH=$out"
cmake --build build-mingw/ui-project-debug --parallel 4
ctest --test-dir build-mingw/ui-project-debug --output-on-failure
& "$qt/bin/windeployqt.exe" --release --compiler-runtime "$out/ui/ui_form_app.exe"
```

## 5. 软件验证与限制

9 组 CTest 全部通过，其中导航测试含 460 项检查。后端回环试验中，OTA 尾包未确认约 15 秒后超时，迟到确认未阻塞后续指令。实板 OTA、真实无线链路及新固件下的动态定位精度仍待现场确认。

回放使用约 631 秒的采样和测距时序，共 63098 帧 IMU、56 轮测距。缺少独立实测位置真值，以下使用合成 UWB 坐标。每 100 ms 检查一次显示点是否被程序标为有效，有效时间也包括起点推算和仅 UWB 实测。

| 回放条件 | 采纳的融合纠偏轮数 | 显示有效时间占比 |
| --- | --- | --- |
| 实录 IMU，假设静止 | 56 / 56 | 51.95% |
| 合成 8 米往返 | 54 / 56 | 41.85% |
| 实录 IMU 叠加模拟往返加速度 | 49 / 56 | 35.22% |

现场记录中相邻观测的时间间隔中位数约为 10.80 秒，观测到达时的年龄中位数约为 4.09 秒。即使某轮纠偏成功，下一轮到达前也可能已经超过 10 秒推算时限。**纠偏轮数、有效时间占比和真实定位精度应分别验收。**
