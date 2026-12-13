#pragma once

// UwbSolver.h —— 去 Qt 版的 runSimulation。
// 输入距离矩阵 + 已知基站 + 约束配置，输出各从机世界坐标与诊断信息。
// 算法主体与原 MainWindow::runSimulation 完全一致（MDS/多边定位冷启动 +
// 表面约束 Gauss-Newton 优化 + 热启动），仅去除 Qt 类型依赖。

#include "uwb/UwbSolveInput.h"   // SolveInput（含 Eigen）；UwbSolveTypes.h 由它间接带入

namespace uwb {

// 同步解算。失败时抛 std::runtime_error / std::invalid_argument（沿用原实现的异常语义）。
SolveResult runSolve(const SolveInput& input);

}  // namespace uwb
