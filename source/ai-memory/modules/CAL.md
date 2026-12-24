# CAL-001 · 基站距离补偿

CAL-003 在 FusionRows.inc 的共用采集流程中，用参考间距减去本组滤波后的实测间距。绝对值超过 1 米时标记补偿超限、停止并提示核对初始基站编号和坐标。该组不写入有效测距，可重试。见[验证](../verification/CAL-003.md)。

CAL-002 更新下列 CAL-001 记录。配对标定可选 1–10 轮，默认 10 轮，保留已保存的轮数。FusionRows.inc 与 RangePanel.h 提供曲线设置、留一验证、参数锁定与上下限。前后端共用 common/RangeModel.h，按通道保留分段插值、强制线性或 Log 和越界策略。distance_profile.inc、project_scope.inc 校验并持久化。无原始距离的旧点须重新采集才可拟合。见[验证](../verification/CAL-002.md)。

关联 [BASE-007](../BASELINE.md) 和 [需求](../REQUIREMENTS.md)，操作见 [标定](../../PAGES.md)。

- Qt 的 FusionRows.inc 过滤已确认的在线初始站，读取 position 和 height，按毫米配对排序，采集、重试和手动补点共用 FusionPair.inc。FusionPages.inc 将 positioning/calibrationRounds 与推进轮数分开持久化。FusionCurve.inc 独立显示预览或已应用曲线。
- 采样仅使用 AppWindow.cpp 中 fusionSampling_ 分支缓存的 raw_distance。预览与后端共享 host/common/DistanceProfile.h。每对去首尾极值各一个取均值，同距至少三对时以中位数为中心，绝对偏差阈值取 3 × 1.4826 × MAD，至少 1 mm，保留组等权平均。3–30 轮和剔除阈值是实现选择，需现场复核。
- 后端 distance_profile.inc 按工程代次、成员、通道、原始样本核对整批，按参考间距覆盖或补充。backend.cpp 用 query_meters 查补偿，旧数据继续用 actual_meters。project_scope.inc 和 FusionProject.inc 保留快照、版本校验。自由模式用后端本机缓存。新旧程序应配套更新。
- 实测边界见 [验证记录](../verification/CAL-001.md)。后续更新其他 Qt 功能时应保留标定入口与接口。
