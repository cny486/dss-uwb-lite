#pragma once

// UwbSolveInput.h —— 解算输入类型（含 Eigen 依赖）。
//
// 从 UwbSolveTypes.h 拆出：SolveInput 因承载 Eigen::MatrixXd 距离矩阵而必须依赖 Eigen，
// 而对外（view 层 UwbView.h）不应泄漏 Eigen（见交接文档 §10）。
// 故把"含 Eigen 的输入"单独放此头，令 UwbSolveTypes.h 保持纯标准 C++、可安全对外暴露。
//
// 使用方：core 内部（UwbSolver / IncrementalSolver）与云端服务；view 层不 include 本头。

#include "uwb/UwbSolveTypes.h"

#include <Eigen/Dense>
#include <cstdint>
#include <map>
#include <vector>

namespace uwb {

// 解算输入，对应 MainWindow::runSimulation 的参数集合。
struct SolveInput {
    // 已知基站真实坐标（世界系，固定不优化）。顺序即节点前 anchorCount 个。
    std::vector<Vec3> stationTruth;

    // 对称 NxN 距离矩阵，对角线为 0；无效/缺失的边填 0（或负值）。
    // 行/列顺序：前 stationTruth.size() 行为基站，其后为从机，与 orderedNodeAddrs 对齐。
    Eigen::MatrixXd distanceMatrix;

    // 节点地址表，长度 == N。前 anchorCount 个为基站地址，其后为从机地址。
    // 热启动按此表把从机行与 warmStart 的 key 对上。
    std::vector<uint32_t> orderedNodeAddrs;

    ConstraintConfig constraint;

    // 热启动初值：从机地址 -> 上一批解坐标。命中者用其热启动，未命中走冷启动。
    std::map<uint32_t, Vec3> warmStart;

    int optimizeIterations = 100;   // 表面约束优化最大迭代（全量收尾用大值，增量批用小值）
    int minTags = 2;                // 最少从机数，低于此报错
};

}  // namespace uwb
