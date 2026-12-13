#include "uwb/UwbSolver.h"

#include "UwbStaticNetworkManager.h"

#include <Eigen/Dense>
#include <Eigen/Geometry>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

// 本文件是 MainWindow::runSimulation 的去 Qt 版：
//  - QStringList + QStringLiteral(...).arg(...)  ->  std::vector<std::string> + std::ostringstream
//  - 结尾 toQtVector(Eigen::Vector3d)->QVector3D  ->  直接填 uwb::Vec3
//  - Qt 版 ConstraintConfig(含 QString/内部枚举)  ->  uwb::ConstraintConfig(枚举显式映射)
// 算法主体逐行照抄，未改动任何数值逻辑。

namespace uwb {

namespace {

// ---- 原 MainWindow.cpp 匿名命名空间中的常量（runSimulation 用到的子集） ----
constexpr double kRangeNoiseStd = 0.05;    // 5 cm 硬件测距白噪声
constexpr int    kMinSamplesPerPair = 1;   // 每条边至少样本数（仅日志展示用）
constexpr int    kMinStations = 2;

// ---- 原 MainWindow.cpp 匿名命名空间中的辅助函数 ----
bool isFiniteMatrix(const Eigen::MatrixXd& matrix) {
    return matrix.array().isFinite().all();
}

bool isFiniteEigenVector3(const Eigen::Vector3d& v) {
    return std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z());
}

// 复刻 Qt 的 QString::arg(value, 0, 'f', prec)：定点小数、指定精度。
std::string fixed(double value, int prec) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << value;
    return oss.str();
}

// uwb::SurfaceMode -> 内部枚举
UwbStaticNetworkManager::SurfaceConstraintMode toInternalMode(SurfaceMode mode) {
    switch (mode) {
        case SurfaceMode::Disabled: return UwbStaticNetworkManager::SurfaceConstraintMode::Disabled;
        case SurfaceMode::Plane:    return UwbStaticNetworkManager::SurfaceConstraintMode::Plane;
        case SurfaceMode::Arch:     return UwbStaticNetworkManager::SurfaceConstraintMode::Arch;
        case SurfaceMode::Wall:     return UwbStaticNetworkManager::SurfaceConstraintMode::Wall;
    }
    return UwbStaticNetworkManager::SurfaceConstraintMode::Arch;
}

}  // namespace

SolveResult runSolve(const SolveInput& input) {
    using Mode = UwbStaticNetworkManager::SurfaceConstraintMode;

    // ---- 输入适配：uwb::Vec3 -> Eigen，取出 Qt 版 runSimulation 所需的形参 ----
    std::vector<Eigen::Vector3d> stationTruth;
    stationTruth.reserve(input.stationTruth.size());
    for (const auto& s : input.stationTruth) {
        stationTruth.emplace_back(s.x, s.y, s.z);
    }
    const Eigen::MatrixXd& noisyDistanceMatrix = input.distanceMatrix;
    const std::vector<uint32_t>& orderedNodeAddrs = input.orderedNodeAddrs;
    const ConstraintConfig& constraintConfig = input.constraint;
    const int minTags = input.minTags;
    const int optimizeIterations = input.optimizeIterations;

    std::map<uint32_t, Eigen::Vector3d> warmStartByAddr;
    for (const auto& kv : input.warmStart) {
        warmStartByAddr.emplace(kv.first, Eigen::Vector3d(kv.second.x, kv.second.y, kv.second.z));
    }

    const Mode constraintMode = toInternalMode(constraintConfig.mode);

    // ============ 以下为 runSimulation 主体的照抄 ============
    SolveResult result;
    const int anchorCount = static_cast<int>(stationTruth.size());
    if (anchorCount < kMinStations) {
        throw std::runtime_error("station count must be >= 2");
    }
    if (noisyDistanceMatrix.rows() != noisyDistanceMatrix.cols()) {
        throw std::runtime_error("distance matrix must be square");
    }
    if (!isFiniteMatrix(noisyDistanceMatrix)) {
        throw std::runtime_error("distance matrix contains NaN/Inf");
    }

    const int numNodes = static_cast<int>(noisyDistanceMatrix.rows());
    const int numTags = numNodes - anchorCount;

    if (numTags < minTags) {
        throw std::runtime_error("tag count must be >= " + std::to_string(minTags));
    }

    std::vector<std::string> inputStationLines;
    for (int i = 0; i < static_cast<int>(stationTruth.size()); ++i) {
        inputStationLines.push_back("输入已知基站 " + std::to_string(i) + " 坐标: ("
                                    + fixed(stationTruth[i].x(), 3) + ", "
                                    + fixed(stationTruth[i].y(), 3) + ", "
                                    + fixed(stationTruth[i].z(), 3) + ")");
    }

    struct ResidualStats {
        double rmse = 0.0;
        double meanAbs = 0.0;
        double maxAbs = 0.0;
        int pairCount = 0;
    };

    auto computeResidualStats = [&](const std::vector<Eigen::Vector3d>& nodes) {
        ResidualStats stats;
        double sumSq = 0.0;
        double sumAbs = 0.0;

        for (int i = 0; i < static_cast<int>(nodes.size()); ++i) {
            for (int j = i + 1; j < static_cast<int>(nodes.size()); ++j) {
                const double observed = noisyDistanceMatrix(i, j);
                if (observed <= 0.0) {
                    continue;
                }
                const double predicted = (nodes[i] - nodes[j]).norm();
                const double residual = predicted - observed;
                const double absResidual = std::abs(residual);
                sumSq += residual * residual;
                sumAbs += absResidual;
                stats.maxAbs = std::max(stats.maxAbs, absResidual);
                ++stats.pairCount;
            }
        }

        if (stats.pairCount > 0) {
            stats.rmse = std::sqrt(sumSq / static_cast<double>(stats.pairCount));
            stats.meanAbs = sumAbs / static_cast<double>(stats.pairCount);
        }
        return stats;
    };

    UwbStaticNetworkManager manager(constraintConfig.surfaceH,
                                    constraintConfig.surfaceA,
                                    constraintConfig.surfaceB);

    // 检查距离矩阵是否完整（所有节点对均有有效测距），决定走 MDS 还是 Multilateration
    bool distMatrixComplete = true;
    for (int i = 0; i < numNodes && distMatrixComplete; ++i) {
        for (int j = i + 1; j < numNodes && distMatrixComplete; ++j) {
            if (noisyDistanceMatrix(i, j) <= 0.0) {
                distMatrixComplete = false;
            }
        }
    }

    // 模块 1：MDS 骨架 + 基站约束坐标对齐，或 Multilateration 初值（稀疏测距时）
    Eigen::MatrixXd alignedCoords(numNodes, 3);
    for (int i = 0; i < anchorCount; ++i) {
        alignedCoords.row(i) = stationTruth[static_cast<size_t>(i)].transpose();
    }

    if (distMatrixComplete) {
        Eigen::MatrixXd relativeCoords = manager.computeRelativeCoordinatesWithGauge(noisyDistanceMatrix);
        if (!isFiniteMatrix(relativeCoords)) {
            throw std::runtime_error("MDS output contains NaN/Inf");
        }

        if (anchorCount >= 3) {
            Eigen::MatrixXd src(3, anchorCount);
            Eigen::MatrixXd dst(3, anchorCount);
            for (int i = 0; i < anchorCount; ++i) {
                src.col(i) = relativeCoords.row(i).transpose();
                dst.col(i) = stationTruth[static_cast<size_t>(i)];
            }
            const Eigen::Matrix4d transform = Eigen::umeyama(src, dst, false);
            if (!transform.array().isFinite().all()) {
                throw std::runtime_error("invalid alignment transform");
            }
            const Eigen::Matrix3d linear = transform.block<3, 3>(0, 0);
            const Eigen::Vector3d translation = transform.block<3, 1>(0, 3);
            for (int i = 0; i < numNodes; ++i) {
                const Eigen::Vector3d q = relativeCoords.row(i).transpose();
                const Eigen::Vector3d world = linear * q + translation;
                if (!isFiniteEigenVector3(world)) {
                    throw std::runtime_error("aligned coordinate contains NaN/Inf");
                }
                alignedCoords.row(i) = world.transpose();
            }
        } else {
            const Eigen::Vector3d p0World = stationTruth[0];
            const Eigen::Vector3d p1World = stationTruth[1];
            const Eigen::Vector3d axisWorld = (p1World - p0World).normalized();
            Eigen::Vector3d up(0.0, 0.0, 1.0);
            if (std::abs(axisWorld.dot(up)) > 0.99) {
                up = Eigen::Vector3d(0.0, 1.0, 0.0);
            }
            const Eigen::Vector3d sideWorld = (up - up.dot(axisWorld) * axisWorld).normalized();
            const Eigen::Vector3d normalWorld = axisWorld.cross(sideWorld);
            Eigen::Matrix3d rotation;
            rotation.row(0) = axisWorld.transpose();
            rotation.row(1) = sideWorld.transpose();
            rotation.row(2) = normalWorld.transpose();
            const Eigen::Vector3d q0 = relativeCoords.row(0).transpose();
            const Eigen::Vector3d q1 = relativeCoords.row(1).transpose();
            const double scale = (p1World - p0World).norm() / std::max((q1 - q0).norm(), 1e-9);
            if (!std::isfinite(scale) || scale <= 0.0) {
                throw std::runtime_error("invalid alignment scale");
            }
            for (int i = 0; i < numNodes; ++i) {
                const Eigen::Vector3d q = relativeCoords.row(i).transpose();
                const Eigen::Vector3d world = p0World + scale * rotation * (q - q0);
                if (!isFiniteEigenVector3(world)) {
                    throw std::runtime_error("aligned coordinate contains NaN/Inf");
                }
                alignedCoords.row(i) = world.transpose();
            }
        }
    } else {
        // 稀疏测距：每个从机独立 Multilateration，Gauss-Newton 非线性最小二乘
        for (int s = 0; s < numTags; ++s) {
            const int tagGlobalIdx = anchorCount + s;

            std::vector<int> validAnchors;
            std::vector<double> validDists;
            for (int a = 0; a < anchorCount; ++a) {
                const double d = noisyDistanceMatrix(a, tagGlobalIdx);
                if (d > 0.0) {
                    validAnchors.push_back(a);
                    validDists.push_back(d);
                }
            }

            Eigen::Vector3d p = Eigen::Vector3d::Zero();
            for (int idx : validAnchors) {
                p += stationTruth[static_cast<size_t>(idx)];
            }
            if (!validAnchors.empty()) {
                p /= static_cast<double>(validAnchors.size());
            }

            if (static_cast<int>(validAnchors.size()) < 3) {
                alignedCoords.row(tagGlobalIdx) = p.transpose();
                continue;
            }

            const int gnIter = 20;
            const int nv = static_cast<int>(validAnchors.size());
            for (int iter = 0; iter < gnIter; ++iter) {
                Eigen::MatrixXd J(nv, 3);
                Eigen::VectorXd r(nv);
                for (int k = 0; k < nv; ++k) {
                    const Eigen::Vector3d& ak = stationTruth[static_cast<size_t>(validAnchors[k])];
                    const Eigen::Vector3d diff = p - ak;
                    const double dist = diff.norm();
                    if (dist < 1e-9) {
                        r(k) = -validDists[k];
                        J.row(k).setZero();
                    } else {
                        r(k) = dist - validDists[k];
                        J.row(k) = (diff / dist).transpose();
                    }
                }
                Eigen::MatrixXd JTJ = J.transpose() * J;
                JTJ.diagonal().array() += 1e-6;
                const Eigen::Vector3d delta = -JTJ.ldlt().solve(J.transpose() * r);
                p += delta;
                if (delta.norm() < 1e-6) break;
            }
            alignedCoords.row(tagGlobalIdx) = p.transpose();
        }
        if (!isFiniteMatrix(alignedCoords)) {
            throw std::runtime_error("Multilateration produced NaN/Inf");
        }
    }

    Eigen::MatrixXd tagsInit(numTags, 3);
    for (int i = 0; i < numTags; ++i) {
        tagsInit.row(i) = alignedCoords.row(anchorCount + i);
    }

    // ---------- 热启动初值覆盖 ----------
    if (!warmStartByAddr.empty()) {
        int warmHit = 0;
        for (int i = 0; i < numTags; ++i) {
            const size_t addrIdx = static_cast<size_t>(anchorCount + i);
            if (addrIdx >= orderedNodeAddrs.size()) {
                break;
            }
            const auto it = warmStartByAddr.find(orderedNodeAddrs[addrIdx]);
            if (it != warmStartByAddr.end() && isFiniteEigenVector3(it->second)) {
                tagsInit.row(i) = it->second.transpose();
                ++warmHit;
            }
        }
        inputStationLines.push_back("热启动：" + std::to_string(warmHit) + "/" + std::to_string(numTags)
                                    + " 台从机沿用上一批解作为初值，其余走冷启动");
    }

    std::vector<Eigen::Vector3d> nodesAfterMds;
    nodesAfterMds.reserve(numNodes);
    for (int i = 0; i < numNodes; ++i) {
        nodesAfterMds.push_back(alignedCoords.row(i).transpose());
    }
    const ResidualStats module1Residual = computeResidualStats(nodesAfterMds);

    // 模块 2：表面约束优化
    if (constraintMode != Mode::Disabled) {
        std::vector<Mode> slaveModes;
        const bool autoGroup =
            (constraintMode == Mode::Arch)
            && (constraintConfig.wallProximity > 0.0);
        int wallCount = 0;
        if (autoGroup) {
            slaveModes.resize(numTags, Mode::Arch);
            for (int s = 0; s < numTags; ++s) {
                const double yInit = tagsInit(s, 1);
                if (std::abs(yInit - constraintConfig.wallY) < constraintConfig.wallProximity) {
                    slaveModes[s] = Mode::Wall;
                    ++wallCount;
                }
            }
        }
        result.wallSlaveCount = wallCount;
        result.archSlaveCount = autoGroup ? (numTags - wallCount) : 0;
        result.autoGroupingEnabled = autoGroup;

        manager.optimizeSlavesOnBridge(
            tagsInit,
            stationTruth,
            noisyDistanceMatrix,
            kRangeNoiseStd,
            constraintConfig.surfaceSigma,
            optimizeIterations,
            1e-6,
            constraintMode,
            constraintConfig.surfaceBandwidth,
            slaveModes,
            constraintConfig.wallY,
            constraintConfig.tunnelTiltDeg * (3.14159265358979323846 / 180.0));
        if (!isFiniteMatrix(tagsInit)) {
            throw std::runtime_error("surface constraint optimization produced NaN/Inf");
        }
    }

    // 以已知基站坐标 + 最终从机坐标重建节点列表
    std::vector<Eigen::Vector3d> nodesAfterOptimize;
    nodesAfterOptimize.reserve(numNodes);
    for (int i = 0; i < anchorCount; ++i) {
        nodesAfterOptimize.push_back(stationTruth[i]);
    }
    for (int i = 0; i < numTags; ++i) {
        nodesAfterOptimize.push_back(tagsInit.row(i).transpose());
    }
    const ResidualStats module2Residual = computeResidualStats(nodesAfterOptimize);

    std::vector<std::string> errorLines;
    std::vector<std::string> finalCoordinateLines;

    for (int i = 0; i < static_cast<int>(stationTruth.size()); ++i) {
        finalCoordinateLines.push_back("最终基站 " + std::to_string(i) + " 坐标: ("
                                       + fixed(stationTruth[i].x(), 3) + ", "
                                       + fixed(stationTruth[i].y(), 3) + ", "
                                       + fixed(stationTruth[i].z(), 3) + ")");
    }

    std::vector<double> fallbackResidualErrors;
    fallbackResidualErrors.reserve(static_cast<size_t>(numTags));
    std::vector<int> tagConnectionCounts;
    tagConnectionCounts.reserve(static_cast<size_t>(numTags));

    for (int i = 0; i < numTags; ++i) {
        const Eigen::Vector3d estimate = tagsInit.row(i).transpose();
        if (!isFiniteEigenVector3(estimate)) {
            throw std::runtime_error("tag estimate contains NaN/Inf");
        }

        const int nodeIndex = anchorCount + i;
        double sumAbsResidual = 0.0;
        double maxAbsResidual = 0.0;
        int residualCount = 0;
        for (int j = 0; j < numNodes; ++j) {
            if (j == nodeIndex) {
                continue;
            }
            const double observed = noisyDistanceMatrix(nodeIndex, j);
            if (observed <= 0.0) {
                continue;
            }
            const double predicted = (nodesAfterOptimize[nodeIndex] - nodesAfterOptimize[j]).norm();
            const double absResidual = std::abs(predicted - observed);
            sumAbsResidual += absResidual;
            maxAbsResidual = std::max(maxAbsResidual, absResidual);
            ++residualCount;
        }
        const double tagResidualMae = residualCount > 0
                                          ? sumAbsResidual / static_cast<double>(residualCount)
                                          : 0.0;

        const int referenceResidualCount = std::max(1, numNodes - 1);
        const double tagErrorForVisualization = std::isfinite(tagResidualMae)
                                                    ? tagResidualMae
                                                    : 0.0;
        fallbackResidualErrors.push_back(tagErrorForVisualization);
        tagConnectionCounts.push_back(residualCount);

        finalCoordinateLines.push_back("最终从机 " + std::to_string(i) + " 坐标: ("
                                       + fixed(estimate.x(), 3) + ", "
                                       + fixed(estimate.y(), 3) + ", "
                                       + fixed(estimate.z(), 3) + ")");

        errorLines.push_back("从机 " + std::to_string(i) + " | 解算=("
                             + fixed(estimate.x(), 3) + ", "
                             + fixed(estimate.y(), 3) + ", "
                             + fixed(estimate.z(), 3) + ") | 关联测距残差MAE="
                             + fixed(tagResidualMae, 6) + " m | 有效边数="
                             + std::to_string(residualCount) + "/"
                             + std::to_string(referenceResidualCount) + " | 误差圈半径="
                             + fixed(tagErrorForVisualization, 6) + " m | 关联测距最大残差="
                             + fixed(maxAbsResidual, 6) + " m");
    }

    result.tagErrors = fallbackResidualErrors;
    result.tagConnectionCounts = tagConnectionCounts;

    // 从机地址回填（对应输出 tagAddrs，供云端 coords 打包）
    result.tagAddrs.reserve(static_cast<size_t>(numTags));
    for (int i = 0; i < numTags; ++i) {
        const size_t addrIdx = static_cast<size_t>(anchorCount + i);
        result.tagAddrs.push_back(addrIdx < orderedNodeAddrs.size() ? orderedNodeAddrs[addrIdx] : 0u);
    }

    // ---- 组装日志（照抄原 lines 的拼接顺序与文字） ----
    std::ostringstream log;
    auto appendLine = [&](const std::string& s) { log << s << '\n'; };
    auto appendLines = [&](const std::vector<std::string>& v) {
        for (const auto& s : v) log << s << '\n';
    };

    appendLine("约束模式: " + constraintConfig.modeText);
    appendLine("约束参数: H=" + fixed(constraintConfig.surfaceH, 3)
               + ", a=" + fixed(constraintConfig.surfaceA, 3)
               + ", b=" + fixed(constraintConfig.surfaceB, 3)
               + ", surfaceSigma=" + fixed(constraintConfig.surfaceSigma, 6)
               + ", 倾角=" + fixed(constraintConfig.tunnelTiltDeg, 2) + "°");
    appendLine("节点规模: " + std::to_string(anchorCount) + " 个已知基站 + "
               + std::to_string(numTags) + " 个从机");
    if (result.autoGroupingEnabled) {
        appendLine("自动分组(C方案): 拱面从机=" + std::to_string(result.archSlaveCount)
                   + ", 墙面从机=" + std::to_string(result.wallSlaveCount)
                   + " (wallY=" + fixed(constraintConfig.wallY, 3)
                   + ", 阈值=" + fixed(constraintConfig.wallProximity, 3) + ")");
    } else {
        appendLine("自动分组(C方案): 未启用 (wallProximity="
                   + fixed(constraintConfig.wallProximity, 3) + ")");
    }
    appendLine("--- 输入的已知基站坐标 ---");
    appendLines(inputStationLines);
    appendLine("单次硬件测距白噪声: " + fixed(kRangeNoiseStd, 3) + " m");
    appendLine("每条边最少有效样本数: " + std::to_string(kMinSamplesPerPair));
    appendLine("模块一(MDS + 前2基站对齐) 测距残差RMSE: " + fixed(module1Residual.rmse, 6) + " m");
    appendLine("模块一(MDS + 前2基站对齐) 测距残差均值绝对值: " + fixed(module1Residual.meanAbs, 6) + " m");
    appendLine("模块一(MDS + 前2基站对齐) 测距最大残差: " + fixed(module1Residual.maxAbs, 6) + " m");
    appendLine("最终输出(模块二) 测距残差RMSE: " + fixed(module2Residual.rmse, 6) + " m");
    appendLine("最终输出(模块二) 测距残差均值绝对值: " + fixed(module2Residual.meanAbs, 6) + " m");
    appendLine("最终输出(模块二) 测距最大残差: " + fixed(module2Residual.maxAbs, 6) + " m");
    appendLine("--- 最终全部节点坐标 ---");
    appendLines(finalCoordinateLines);
    appendLine("--- 从机关联测距残差明细 ---");
    appendLines(errorLines);
    log << "结论: 在仅已知基站坐标与两两测距条件下，解算质量由测距残差与桥面约束残差共同衡量。";

    result.log = log.str();

    // ---- 结果坐标：Eigen -> Vec3（替代原 toQtVector） ----
    for (const auto& station : stationTruth) {
        result.stations.push_back(Vec3(station.x(), station.y(), station.z()));
    }
    for (int i = 0; i < numTags; ++i) {
        const Eigen::Vector3d t = tagsInit.row(i).transpose();
        result.tags.push_back(Vec3(t.x(), t.y(), t.z()));
    }

    return result;
}

}  // namespace uwb
