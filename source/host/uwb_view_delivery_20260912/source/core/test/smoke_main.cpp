// uwb_solver_core 独立编译自检：
//  - 不链接 Qt，仅依赖 uwb_solver_core + Eigen。
//  - 构造一个已知桥面场景（基站真值 + 从机真值 -> 反算完整距离矩阵），
//    喂进 runSolve，验证解算出的从机坐标与真值足够接近。
//  - 同时验证热启动路径可跑通。

#include "uwb/UwbSolver.h"
#include "UwbStaticNetworkManager.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

using uwb::ConstraintConfig;
using uwb::SolveInput;
using uwb::SolveResult;
using uwb::SurfaceMode;
using uwb::Vec3;

namespace {

double dist(const Vec3& a, const Vec3& b) {
    const double dx = a.x - b.x;
    const double dy = a.y - b.y;
    const double dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

int failures = 0;

void check(bool cond, const std::string& msg) {
    std::cout << (cond ? "[ OK ] " : "[FAIL] ") << msg << '\n';
    if (!cond) ++failures;
}

}  // namespace

int main() {
    std::cout << "=== uwb_solver_core smoke test ===\n";

    // ---- 场景：3 个基站（>=3 走 umeyama 对齐分支）+ 3 个从机，平面约束 ----
    // 基站构成一个直角三角形，从机悬在 z=H 的平面上（与 Plane 约束一致）。
    const double H = 5.0;
    std::vector<Vec3> stations = {
        {0.0, 0.0, 0.0},
        {8.0, 0.0, 0.0},
        {0.0, 6.0, 0.0},
    };
    std::vector<Vec3> tagsTruth = {
        {2.0, 1.0, H},
        {5.0, 2.0, H},
        {3.0, 4.0, H},
    };

    std::vector<Vec3> allNodes = stations;
    allNodes.insert(allNodes.end(), tagsTruth.begin(), tagsTruth.end());
    const int N = static_cast<int>(allNodes.size());

    // 由真值反算完整对称距离矩阵（无噪声，验证算法正确性而非抗噪）
    Eigen::MatrixXd D = Eigen::MatrixXd::Zero(N, N);
    for (int i = 0; i < N; ++i) {
        for (int j = i + 1; j < N; ++j) {
            const double d = dist(allNodes[i], allNodes[j]);
            D(i, j) = d;
            D(j, i) = d;
        }
    }

    std::vector<uint32_t> addrs = {1001, 1002, 1003, 2001, 2002, 2003};

    ConstraintConfig cfg;
    cfg.mode = SurfaceMode::Plane;   // 平面约束：z = H
    cfg.surfaceH = H;
    cfg.surfaceSigma = 0.003;
    cfg.modeText = "平面";

    SolveInput in;
    in.stationTruth = stations;
    in.distanceMatrix = D;
    in.orderedNodeAddrs = addrs;
    in.constraint = cfg;
    in.optimizeIterations = 100;
    in.minTags = 2;

    try {
        const SolveResult r = runSolve(in);

        check(r.tags.size() == tagsTruth.size(), "从机数量正确");
        check(r.tagAddrs.size() == tagsTruth.size(), "从机地址数量正确");
        check(!r.log.empty(), "日志非空");

        // 每台从机解算坐标与真值误差应很小（无噪声、完整矩阵）
        double maxErr = 0.0;
        for (size_t i = 0; i < r.tags.size() && i < tagsTruth.size(); ++i) {
            const double e = dist(r.tags[i], tagsTruth[i]);
            maxErr = std::max(maxErr, e);
            std::cout << "  tag " << i
                      << " solved=(" << r.tags[i].x << ", " << r.tags[i].y << ", " << r.tags[i].z << ")"
                      << " truth=(" << tagsTruth[i].x << ", " << tagsTruth[i].y << ", " << tagsTruth[i].z << ")"
                      << " err=" << e << " m"
                      << " addr=" << r.tagAddrs[i] << '\n';
        }
        check(maxErr < 1e-3, "从机坐标与真值误差 < 1mm (max=" + std::to_string(maxErr) + ")");

        // ---- 热启动路径：用真值当初值再跑一遍，应仍收敛且不劣化 ----
        SolveInput in2 = in;
        for (size_t i = 0; i < tagsTruth.size(); ++i) {
            in2.warmStart[addrs[3 + i]] = tagsTruth[i];
        }
        in2.optimizeIterations = 5;  // 增量批的少迭代
        const SolveResult r2 = runSolve(in2);
        double maxErr2 = 0.0;
        for (size_t i = 0; i < r2.tags.size() && i < tagsTruth.size(); ++i) {
            maxErr2 = std::max(maxErr2, dist(r2.tags[i], tagsTruth[i]));
        }
        check(maxErr2 < 1e-3, "热启动+少迭代坐标误差 < 1mm (max=" + std::to_string(maxErr2) + ")");

    } catch (const std::exception& e) {
        std::cout << "[FAIL] runSolve 抛出异常: " << e.what() << '\n';
        ++failures;
    }

    // Arch antenna phase centers are 2.5 cm inward, while the solver output
    // must be the physical installation point on the nominal arch surface.
    {
        constexpr double archH = 3.0;
        constexpr double archR = 3.0;
        constexpr double antennaInset = 0.025;
        constexpr double theta = 0.60;
        const Eigen::Vector3d installationPoint(
            archR * std::sin(theta), 1.25, archR * std::cos(theta));
        const Eigen::Vector3d phaseCenter(
            (archR - antennaInset) * std::sin(theta), 1.25,
            (archR - antennaInset) * std::cos(theta));

        const std::vector<Eigen::Vector3d> anchors = {
            {-3.0, -1.5, 0.0},
            { 3.0, -1.5, 0.0},
            {-2.0,  4.0, 0.0},
            { 2.0,  4.0, 0.0},
        };
        Eigen::MatrixXd archDistances = Eigen::MatrixXd::Zero(5, 5);
        for (int a = 0; a < static_cast<int>(anchors.size()); ++a) {
            const double d = (anchors[static_cast<size_t>(a)] - phaseCenter).norm();
            archDistances(a, 4) = d;
            archDistances(4, a) = d;
        }

        Eigen::MatrixXd phaseEstimate(1, 3);
        phaseEstimate.row(0) = installationPoint.transpose();
        UwbStaticNetworkManager manager(archH, archR, 0.0);
        manager.optimizeSlavesOnBridge(
            phaseEstimate, anchors, archDistances,
            0.01, 0.001, 100, 1e-8,
            UwbStaticNetworkManager::SurfaceConstraintMode::Arch);

        const double archOutputError =
            (phaseEstimate.row(0).transpose() - installationPoint).norm();
        check(archOutputError < 1e-4,
              "拱形 2.5cm 内缩天线中心测距输出回真实安装点 (err="
                  + std::to_string(archOutputError) + ")");
    }

    std::cout << "=== " << (failures == 0 ? "ALL PASSED" : "FAILED") << " ===\n";
    return failures == 0 ? 0 : 1;
}
