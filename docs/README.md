# DSS UWB Lite · 双分支使用与实现指南

> 当前分支为 `speedup-imu`。请先阅读[机器狗 UWB 与 IMU 融合定位优化版](../output/SPEEDUP-IMU.md)，了解构建、标定、断流恢复和新版固件复测方法。下文保留原有分支的使用说明。

本仓库面向隧道内基站布设和机器狗定位。**第一次使用先按标准模式跑通两台测距，再布设参考站，最后开启跟踪。** 设备回传的是距离，位置由上位机结合工程内的站点坐标求出；单对设备测距成功不等于可以定位。

- [上位机逐页操作：入口、条件、反馈、结果保存](../source/PAGES.md)
- [测距联调：标准与快速帧、超时、失败和完整时序](../source/RANGING.md)
- 源码：[ESP-IDF 固件](../source/firmware/) · [C++ Backend](../source/host/board_build_package/) · [Qt 前端](../source/host/ui_form_app/)。这是源码仓库，不含本地交付包、烧录工具或现场日志。

## 选择分支

| 现场问题 | master：标准版 | speedup：在标准版上增加快轮 |
| --- | --- | --- |
| 怎么选 | 基线、混用旧设备、复现标准行为 | 机器狗连续跟踪希望缩短逐站等待时使用；需配套前端、Backend 和固件 |
| 如何进入 | 标准测距 | 默认仍为标准；实时跟踪打开快速选项，参与连接通过能力查询才进入快轮 |
| 每对设备做什么 | 发起端最多 20 次，接收端收满 7 个结果，去掉最大、最小各一个，余下 5 个求均值 | N=1/3/5/7，默认 3。1 直接取值，3 取中位数，5/7 去掉两端各一个取均值；不满 N 不出部分结果 |
| 怎么判定成功 | 等待标准距离回报 | 按连接、尝试号和阶段匹配，基站的有效 RESULT 才代表成功。机器狗 DONE 只说明空口计数已满 |
| 哪些不变 | 双机、标定、单次定位、推进站三轮确认和普通跟踪 | 左列仍走标准路径。快轮没有降低几何或残差门槛，也不承诺固定刷新率 |

两分支共用此说明。标准源码基线为 `ebc9738`；下文行号按 speedup 定位，master 中同名函数可能前移。仅 speedup 有 [快轮状态机](https://github.com/cny486/dss-uwb-lite/blob/speedup/source/host/ui_form_app/src/FastRound.inc) 和 [最初方案](https://github.com/cny486/dss-uwb-lite/blob/speedup/source/SPEEDUP.md)，联调以实现和测距联调文档为准。

## 固件如何从上电走到一次测距

1. **恢复设备身份。** [main_code.c:167–230](../source/firmware/main/main_code.c#L167-L230) 先检查唤醒原因，再初始化 NVS、读取 UUID、装载持久参数。NVS 无可用页或版本不兼容时会擦除重建，出现这种启动日志后应重新核对编号。旧参数会迁移，过短的非零自动休眠延迟会被禁用。启动时采样、录盘均为关闭。
2. **初始化外设与任务。** [main_code.c:232–265](../source/firmware/main/main_code.c#L232-L265) 建立状态、SD、网络、LED 和 RMT 模块，注册 DW1000 事件并投递复位初始化，恢复休眠计划，再创建自检任务。启动完成事件不等于外设实测通过。[nvs.c:116 起](../source/firmware/main/nvs.c#L116) 解码设备身份，[uwb_dw1000.c:43–50](../source/firmware/main/uwb_dw1000.c#L43-L50) 设置授时广播角色；这和工程中「初始/推进」分工、一次测距中「发起/响应」是三个不同概念。
3. **设备主动连主机。** 默认目标 `192.168.137.201:55321`，不是让电脑去连接每台设备的这个端口。先确保设备所在网络能路由到主机且入站端口可用，再确认 Backend 监听。见 [网络默认值](../source/firmware/main/declaration_of_paramters.h#L10-L12) 和 [启动配置](../source/firmware/main/main_code.c#L69)。[tcp_transport.c:263–283](../source/firmware/main/tcp_transport.c#L263-L283) 分设接收、协议和应答发送任务；解析后的控制项从队列进入 `dss_control_task`。上位机应区分 TCP 在线、已识别 UUID、可参与当前工程和已有有效坐标。
4. **执行双边双向测距（DS‑TWR）。** 上位机先安排响应端，再启动发起端。空口依次为 POLL → RESP → FINAL，响应端用 FINAL 内发起方的三个时间戳和自身的三个时间戳计算距离，回送累计 DONE。这里的空口消息不是上位机要通过 TCP 逐个发送的命令。
5. **从时间戳得到米。** 发起端的往返时间 `Ra = 收 RESP − 发 POLL`，本机处理时间 `Da = 发 FINAL − 收 RESP`；响应端 `Rb = 收 FINAL − 发 RESP`、`Db = 发 RESP − 收 POLL`。用 32 位无符号差计算各时间段；飞行时间计数 `ToF = (Ra×Rb − Da×Db)/(Ra+Rb+Da+Db)`，取整数后乘 `DWT_TIME_UNITS × 299702547` 得米。标准路径在结果任务累积并去极值，见 [计数上限](../source/firmware/main/uwb_dw1000.c#L126-L128) 和 [计算与汇总](../source/firmware/main/uwb_dw1000.c#L1914-L2005)。
6. **反馈到页面。** Backend 从设备连接解包，将距离和来源交给 Qt；前端按本轮目标与参考站归集、应用距离校正和定位验收，更新站点或轨迹。排查时先看设备有没有成对结果，再看有效参考站数量、坐标与高度，最后看解算拒绝原因。不要把上一轮仍留在地图上的点当成本轮成功。

## speedup 改在哪里

- **固件**：[参数检查](https://github.com/cny486/dss-uwb-lite/blob/speedup/source/firmware/main/uwb_dw1000.h#L39-L48) 限定信道 4、非零编号和合法参数；[控制入口](https://github.com/cny486/dss-uwb-lite/blob/speedup/source/firmware/main/control.c#L380-L391) 区分能力查询与快轮任务。事件循环用 1 ms 定时器驱动检查，而不是每毫秒发一包。响应端开 RX 后才报 READY，核对对端地址、帧型和状态，只把有限正距离记作新样本。末次 DONE 留出发送时间；结束时比较 TCP 连接代次，避免旧任务向重连后的连接回报，然后停止活动并回到休止状态。见 [fast_end / fast_begin / fast_frame](https://github.com/cny486/dss-uwb-lite/blob/speedup/source/firmware/main/uwb_dw1000.c#L2047-L2165)。
- **Backend**：[工程范围检查](../source/host/board_build_package/src/project_scope.inc) 限制可发目标和指令，[发送通道](../source/host/board_build_package/src/uwb_channel.cpp) 复查连接，[接收解析](../source/host/board_build_package/src/transport.cpp) 把 `UFST` 与普通距离分流。只换固件不能让老界面自动启动快轮。
- **Qt**：每轮冻结参数和参与设备，能力不齐则整轮走标准路径；已经进入快轮后某站失败则清理并继续下一站，不把旧距离拼入当前尝试。快速调度扣除本轮耗时，超期也先清理再开始下一轮。因此提速来自较少的样本和有界的失败等待，而非并发占用同一台机器狗。现场耗时和精度需在相同布站、相同运动条件下比较，尚无实板对照结论。

## 维护与功能边界

| 操作 | 固件实际处理 | 现场如何判断 |
| --- | --- | --- |
| 找设备、改号、重启 | 控制任务分派 UUID、LED、RST 等操作，设备身份保存在 NVS | 先闪灯核对实物；改号等回读，重启等重新上线。完整 UUID 不同也要检查末四位是否冲突 |
| 红外唤醒 | [IRWK](../source/firmware/main/control.c#L1050-L1068)：0 关、1 开、2 查询；写入持久设置并回报当前状态 | 这是深睡唤醒开关，不是立即休眠。非法参数、保存失败分别返回错误 1、2 |
| OTA | [OTA_control](../source/firmware/main/control.c#L803-L879)：0 查版本；1–5 写 SD 上的 V1–V5 镜像；6–10 从对应文件执行升级。写入前有 [SD 容量检查](../source/firmware/main/control.c#L1178-L1186) | 必须有可写 SD。例：上传到 2 号槽并确认暂存，再对 2 号槽烧录（内部参数 7）。五个文件不是五个 Flash 应用分区；[升级逻辑](../source/firmware/main/OTA.c#L444) 选择下一应用分区。重连核对版本后才算更新完成 |
| 采样、录盘、GPS、业务文件 | [控制入口拦截表](../source/firmware/main/control.c#L1142-L1176)：DATA/REC 非零、GPS=1、FILE/RM/ADS/SR/GAIN/OFS/TEST 被拒绝并回 ERR 255 | DATA/REC=0 未被该表拦截。编译清单中有驱动并不表示 Lite 开放采集或业务文件管理；SD 暂存 OTA 与业务录盘不同 |

**建议验收顺序**：用两台唯一编号的设备测已知距离 → 建工程并给参考站录入同一坐标系的坐标 → 验证单次定位与推进站确认 → 开普通连续跟踪 → 在 speedup 开快速跟踪，并分别检查能力不齐、某站离线和用户停止后是否还调度新轮。每一步都以页面显示的本轮结果或设备回读为准。
