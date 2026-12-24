# 实时定位图

## MAP-002 · 点位编号

[TunnelPages.cpp](../../host/ui_form_app/src/TunnelPages.cpp) 的 renderTunnelMap 在每个文字项的 deviceKey 属性保留完整标识。[FusionOperations.inc](../../host/ui_form_app/src/FusionOperations.inc) 重绘及点选均读此属性，只有图上首行和宽度计算对 DSS-UWB-B、DSS-UWB-D 两类六位编号使用后缀。其他标识原样显示。

## MAP-001 · 平板缩放

- [FusionOperations.inc](../../host/ui_form_app/src/FusionOperations.inc) 的 installFusionOperations 把控件放在实时平面图下方，测距状态和 IMU 按钮仍在绘图区，扫码状态在下方。历史图、实验图与三维图不共用这个控件。
- [TunnelMapZoom.h](../../host/ui_form_app/src/TunnelMapZoom.h) 用 44 个逻辑像素高的滑轨接收单指操作。相对上一次全图范围，滑杆每 100 单位倍率翻倍，范围 0.125 至 64 倍，加减键每次 25 单位。滚轮联动，平移保留倍率。按坐标区实际像素统一两轴米数比例，窗口变化时从全图范围重算。
- [TunnelPages.cpp](../../host/ui_form_app/src/TunnelPages.cpp) 的 renderTunnelMap 在首次有点或业务要求适配时调用 fit。常规刷新保留视野。“适应全图”只重算当前可见图形和轨迹的范围，恢复 100%。单轴所有点重合时以 5 米为初始跨度，两轴沿用最小 2 米及 1.25 倍留白。空图回到原点。不改定位数据。
