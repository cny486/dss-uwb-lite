# 交接快照｜2026-12-16

状态以[台账](REQUIREMENTS.md)为准。分支 new，起点 950a0a5。IMU 源码已提交为 d3cf65a，记忆升级与 DOC-006 同批保存，未推送。[迭代前原文](history/pre-DOC-005.md)仅供追溯，不沿用其中的旧同步状态和授权。

## MERGE-001 · 合并 speedup-imu

new e5b0023 合入 68a1f10，6 文件冲突已解决。三端构建、9 项测试及第二板六档采集回放见[验证](verification/MERGE-001.md)。2000 Hz 实收约 1744 帧/s，仍按 ISSUE-001 跟踪。后续需完整 GUI 和多站运动验证，未经新授权不继续操作设备。仅本地，未推送。

## WEB-001 · 本地进度看板

从记忆目录双击 dashboard/Start.cmd，或执行 `node dashboard/build.cjs` 后打开 dashboard/progress.html。生成结果为本地快照，不入库；修改文档或提交后重新生成。历史事件来自台账提交，当前详情以工作区为准。换机需 Node.js 18+，缺少 Git 历史时仅按文档日期查看。未推送。

## IMU-002 · 停传解锁

已更新 Qt 交付程序，[实板和回放](verification/IMU-002.md)通过，未推送。下一步同窗口标定、开始融合、停止上传，确认已停止后改频重标定；无成功应答时不判定解锁成功。

## DOC-006 · 本地自动提交

根规范已记录用户长期授权。每次修改任务完成后检查并自动提交本任务改动，核对提交号和剩余差异；不自动推送。换机前核实未推送提交并单独确认推送授权。

## DOC-005 · 记忆管理迭代

- 完成：更新规则、指南和台账，拆分 IMU 事实、决策、问题和证据；保留历史基线。
- 检查：`node source/ai-memory/check.cjs` 检查 10 份当前文档、6 项需求、2 项交接，0 项结构错误；`git diff --check HEAD` 通过。`git diff HEAD -- source/firmware source/host | sha256sum` 前后一致。纯记忆维护，不重新构建或刷机。
- 下一步：独立会话只读恢复，检查能否区分历史基线、本地改动和未验收项。DOC-001、DOC-003 的跨会话验证可一并进行。

## IMU-001 · MPU6050

- 完成：[设备页统一设频及融合处理](modules/IMU.md)，采样改[周期定时](decisions/ADR-001.md)。
- 证据：[四档静止回放与数据指纹](verification/IMU-001.md)。上轮已更新 output 固件与 UI，临时后端已关闭。旧应用备份在上层 build，不能随仓库恢复。
- 剩余：[2000 Hz 吞吐不足](issues/ISSUE-001.md)，GUI、运动和长稳未验。先确认满速定义与容差；未经新授权不操作设备。
