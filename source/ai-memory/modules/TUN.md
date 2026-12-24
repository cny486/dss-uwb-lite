# TUN-001 · 推进基站定位约束

TUN-008 更新 TUN-003/005/006/007。TunnelNetworkDialog.inc 标注自由批次，TunnelForcedEditor.inc 从同批有效重测结果取点，TunnelInference.h 按原点及初始站定向定宽，利用实站及后续点支持估计折线。TunnelEditor.h 与 TunnelPreview.h 用草稿联动实测预览，应用前不写入。TunnelPages.cpp 区分历史和新测提示。FusionProject.inc、FreeWorkspaceReset.h 仅在自由工作区清理指定的工程记录并重载，保留设备发现、标定与全局设置。见[验证](../verification/TUN-008.md)。

TUN-007 更新 TUN-002/006。TunnelEditor.h、TunnelForcedEditor.inc 用互斥开关和直接退出，关闭允许控制站失效，保留已保存的分段。TunnelSection.inc、FusionOperations.inc 暂停辅助设置并显示实际模式。TunnelRouteEditor.h、TunnelRouteSettings.h 按工程保存可选 width_steps。TunnelRoute.cpp 的 analyze 按目标 UUID 取包含起始站的宽度与偏差，单站、整网和联合优化共用。未设置分段沿用原宽度。只调整宽度区间，拐点仍由已有拐点设置管理。见[验证](../verification/TUN-007.md)。

CAL-002 在 TunnelNetworkDialog.inc 增加整网联合优化。ResidentRound.inc、TunnelSurvey.cpp 等保留原始观测及其布设信息。RangeJoint.cpp、RangeJointDialog.inc 在自由和强制模式下比较固定与有界浮动解，初始站与高度固定，推进沿用通道 4。历史重算需要与布设匹配的原始记录，排除重复与失效数据，旧工程强制模式缺原始记录需重测。确认后才应用，支持恢复。见[求解约束](../decisions/CAL-002.md)。

TUN-006 更新 TUN-002/005 的整网限制和分段界面。TunnelNetworkDialog.inc 允许强制模式下全部重新推进，历史重算仍受限。TunnelRemeasure.inc 与 TunnelSurvey.cpp 共用分段依赖顺序，按本批有效控制点计算，跳过待指定站和缺少交点的后续站。TunnelEditor.h 从上到下追加段，保留统一分配表和预览。TunnelPages.cpp 已确认推进站单独复测，确认才替换原坐标。FusionOperations.inc 清空前要求确认，保留初始站及设备配置，清除其余定位、工程测距与轨迹。见[验证](../verification/TUN-006.md)。

TUN-005：TunnelRemeasure.inc 仅在辅助约束开启时检查转弯。TunnelNetworkDialog.inc 实测自由模式按 freeJointFit 选择，默认 TunnelSurvey.cpp 直接使用逐站合格初算点；联合模式和历史重算仍可优化。TunnelEditor.h 以段选择器组织站与入口。推进和配对标定全局可选 1–10 轮。

TUN-004：转角 nextWidth 为下一段有效宽度，零或缺失沿用上一段。预览与求解共用 cornerOffset，采用有向角，左负右正。

TUN-003：TunnelEditor.h 和 TunnelPreview.h 共用草稿，按段示意绘制，段内非实测。TunnelForced.h 新增 segments，旧工程缺省时按原站号解析。TunnelPages.cpp 对明确标记为自由的推进站绕过几何求解并在确认时复核角色与配置。

TUN-002 独立入口：FusionOperations.inc 地图左下按钮 → TunnelForcedEditor.inc，工程 section/forcedV1，默认关闭。TunnelForced.h 用左侧两控制点、等宽和有向角确定分段轴；TunnelPages.cpp 逐站约束解算及确认复核。TunnelNetworkDialog.inc 在强制模式下阻止原整网求解和写回。关闭后恢复下述辅助路径。

以下文件相对 source/host/ui_form_app/src。FusionOperations.inc、FusionPages.inc 共用 TunnelSection.inc 的约束编辑区。TunnelRouteSettings.h 按工程保存 route/config，旧 Fusion/width 仅提供初值。应用使旧候选失效，首次整网预览标记随结果确认一并清除。

TunnelRoute.cpp 分段、判断侧别、局部拟合与复核。TunnelNetwork.cpp 在原斜距目标中增加超出闭区间的横向残差项。TunnelPages.cpp 单站固定参考，只调整测量目标，保存候选与最终选择。TunnelNetworkDialog.inc 过滤历史观测并预览。TunnelSurvey.cpp 与 TunnelRouteFit.cpp 先自由起算，再使用本批坐标判断各站宽度和贴线条件，复核失败保留合格自由解。沿用 UWB-002 测距与现有转弯提示。

## 现场待核对的取值

直段 30 m 内每侧至多 4 站，弯段 12 m 内每侧至多 2 站。对侧至少两站，纵向跨度至少 0.5 m，外推不超过跨度的 1.5 倍且直段至多 10 m、弯段至多 3 m。权重随方向分歧、外推和拟合偏差减小。残差须不超过工程限值且不超过自由解残差的 1.25 倍加 0.05 m。以上为软件初值，缺独立测量真值，见[验证](../verification/TUN-001.md)。
