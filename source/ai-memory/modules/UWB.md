# UWB-002 · 全业务常驻单站测距

替代下文 UWB-001 的可选模式。Qt 统一使用 ResidentRound.inc 的 measureResidentPair，按计划逐组传入主从端、信道和标定状态；TUN-002 将配对标定从 N=1 改为 N=5，旧距离点仍排 5 个 N=1 请求，普通 N/F/T 使用工作区参数。后端 resident.inc 仅在角色与信道匹配时复用，切工程、标定或取消时尝试释放，返回报表所需双端地址、时间、代次及距离。固件仅允许 V2 发起测距，保留非测距控制。详见[协议](../../RANGING.md)及[验证](../verification/UWB-002.md)。

## UWB-001 · 历史基线

入口为 Qt FusionPages.inc 中默认关闭的 Fusion/resident，优先于旧快轮；TunnelPages.cpp 及 ResidentRound.inc 负责逐站等待、推进补测与原有融合报表，单独设备对、标定仍走旧路径。周期下限 200 ms，不保证有效定位频率。每站 T 为固件总时限，不等于 Qt 的冷启动看门狗。

后端 resident.inc 按实际请求惰性确认主从，校验工程代次、身份、连接和短地址。已确认的推进站下一次被选为参考时才配置从机，不是在确认按钮按下时立即切换。旧业务使缓存失效，下一次 V2 使用前重新确认。V2_RESULT 通过原信道 4 补偿入口一次。协议见 [RANGING](../../RANGING.md)。

固件 main/uwb_v2.inc 经 DW 事件循环处理，source/common/uwb_v2.h 提供编解码、统计和分级恢复。普通热轮不重新初始化。时间戳进入 Qt 时仍按接收时刻，不是空口绝对时间。见[验证](../verification/UWB-001.md)。
