# UWB-001 · 常驻单站测距

入口为 Qt FusionPages.inc 中默认关闭的 Fusion/resident，优先于旧快轮；TunnelPages.cpp 及 ResidentRound.inc 负责逐站等待、推进补测与原有融合报表，单独设备对、标定仍走旧路径。周期下限 200 ms，不保证有效定位频率。每站 T 为固件总时限，不等于 Qt 的冷启动看门狗。

后端 resident.inc 按实际请求惰性确认主从，校验工程代次、身份、连接和短地址。已确认的推进站下一次被选为参考时才配置从机，不是在确认按钮按下时立即切换。旧业务使缓存失效，下一次 V2 使用前重新确认。V2_RESULT 通过原信道 4 补偿入口一次。协议见 [RANGING](../../RANGING.md)。

固件 main/uwb_v2.inc 经 DW 事件循环处理，source/common/uwb_v2.h 提供编解码、统计和分级恢复。普通热轮不重新初始化。时间戳进入 Qt 时仍按接收时刻，不是空口绝对时间。见[验证](../verification/UWB-001.md)。
