// IncrementalSolver 自检：
//  - 验证"喂测距 → 满 6 台从机自动触发一次增量解算 → 出解"。
//  - 验证第二批复用同样从机地址时热启动生效、少迭代仍收敛。
//  - 验证 finalizeFull() 全量收尾出解。
//  - 不链接 Qt，仅依赖 uwb_solver_core + Eigen。

#include "uwb/IncrementalSolver.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

using uwb::ConstraintConfig;
using uwb::IncrementalSolver;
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

// 找到某从机地址在结果中的解算坐标；找不到返回 false。
bool findTag(const SolveResult& r, uint32_t addr, Vec3& out) {
    for (size_t i = 0; i < r.tagAddrs.size() && i < r.tags.size(); ++i) {
        if (r.tagAddrs[i] == addr) {
            out = r.tags[i];
            return true;
        }
    }
    return false;
}

}  // namespace

int main() {
    std::cout << "=== IncrementalSolver smoke test ===\n";

    // ---- 场景：4 基站（requiredAnchorLinks = min(4,4)=4，从机需连满 4 基站）+ 6 从机，平面约束 ----
    const double H = 5.0;
    std::vector<Vec3> stations = {
        {0.0, 0.0, 0.0},
        {8.0, 0.0, 0.0},
        {0.0, 6.0, 0.0},
        {8.0, 6.0, 0.0},
    };
    std::vector<uint32_t> stationAddrs = {1001, 1002, 1003, 1004};

    // 6 台从机悬在 z=H 平面。
    std::vector<uint32_t> tagAddrs = {2001, 2002, 2003, 2004, 2005, 2006};
    std::vector<Vec3> tagTruth = {
        {2.0, 1.0, H}, {5.0, 2.0, H}, {3.0, 4.0, H},
        {6.0, 4.0, H}, {1.5, 3.0, H}, {4.5, 5.0, H},
    };

    ConstraintConfig cfg;
    cfg.mode = SurfaceMode::Plane;
    cfg.surfaceH = H;
    cfg.surfaceSigma = 0.003;
    cfg.modeText = "平面";

    IncrementalSolver solver;
    solver.setConfig(cfg, stations, stationAddrs);
    check(!solver.hasResult(), "初始无解");

    // 喂一条 基站<->从机 边（真值反算距离，无噪声）。返回 feedRange 是否触发出解。
    auto feedStationTag = [&](int stationIdx, int tagIdx) -> bool {
        const double d = dist(stations[static_cast<size_t>(stationIdx)],
                              tagTruth[static_cast<size_t>(tagIdx)]);
        return solver.feedRange(stationAddrs[static_cast<size_t>(stationIdx)],
                                tagAddrs[static_cast<size_t>(tagIdx)], d);
    };

    // ---- 第一批：先把前 5 台各连满 4 基站（不触发，distinct<6）；
    //      再喂第 6 台的第一条基站边 -> distinct 达 6 -> 触发一次增量解算。 ----
    bool triggeredOnSixth = false;
    for (int t = 0; t < 5; ++t) {
        for (int s = 0; s < 4; ++s) {
            const bool fired = feedStationTag(s, t);
            check(!fired, "前 5 台累积期间不应触发");
        }
    }
    // 第 6 台第一条边：此刻 currentBatchTags_ 凑满 6 -> 触发。
    triggeredOnSixth = feedStationTag(0, 5);
    check(triggeredOnSixth, "第 6 台首条基站边触发增量解算");
    check(solver.hasResult(), "触发后有解");
    // 补齐第 6 台剩余基站边（触发后本批已清空，不再触发；仅积累样本供下一批）。
    for (int s = 1; s < 4; ++s) {
        feedStationTag(s, 5);
    }

    // 触发那一批：前 5 台连满 4 基站者应入选，解算精度应很高（无噪声）。
    {
        const SolveResult& r = solver.latest();
        check(r.tags.size() >= 5, "首批至少解出 5 台从机 (size="
                                      + std::to_string(r.tags.size()) + ")");
        double maxErr = 0.0;
        int matched = 0;
        for (int t = 0; t < 5; ++t) {
            Vec3 solved;
            if (findTag(r, tagAddrs[static_cast<size_t>(t)], solved)) {
                ++matched;
                maxErr = std::max(maxErr, dist(solved, tagTruth[static_cast<size_t>(t)]));
            }
        }
        check(matched == 5, "首批 5 台从机地址均命中结果");
        check(maxErr < 1e-3, "首批从机坐标误差 < 1mm (max=" + std::to_string(maxErr) + ")");
    }

    // ---- 第二批：6 台从机此刻均已连满 4 基站（样本累积自第一批）。
    //      再喂 6 台各一条基站边即可重新凑满一批触发；热启动应命中已有常驻解。 ----
    // 注意：首批触发后补喂的第 6 台(2006)剩余基站边已把 2006 重新计入批次去重集
    //（对齐原逻辑：currentBatchTags_ 跨 feed 累积，仅在触发时清空），故第二批批次
    // 起始已含 {2006}，再喂 2001..2005 到第 5 台即凑满 6 触发。此处只验证"恰好触发一次"。
    int secondBatchFireCount = 0;
    for (int t = 0; t < 6; ++t) {
        if (feedStationTag(1, t)) {  // 用基站1的边逐台计入
            ++secondBatchFireCount;
        }
    }
    check(secondBatchFireCount == 1, "第二批凑满 6 台恰好触发一次（热启动路径），实际="
                                         + std::to_string(secondBatchFireCount));
    {
        const SolveResult& r = solver.latest();
        check(r.tags.size() == 6, "第二批解出全部 6 台从机 (size="
                                      + std::to_string(r.tags.size()) + ")");
        double maxErr = 0.0;
        for (int t = 0; t < 6; ++t) {
            Vec3 solved;
            if (findTag(r, tagAddrs[static_cast<size_t>(t)], solved)) {
                maxErr = std::max(maxErr, dist(solved, tagTruth[static_cast<size_t>(t)]));
            }
        }
        check(maxErr < 1e-3, "第二批（热启动+少迭代）从机坐标误差 < 1mm (max="
                                 + std::to_string(maxErr) + ")");
    }

    // ---- 全量收尾：对全部累积样本跑满迭代，应解出全部 6 台且精度高。 ----
    {
        const SolveResult r = solver.finalizeFull();
        check(r.tags.size() == 6, "finalizeFull 解出全部 6 台 (size="
                                      + std::to_string(r.tags.size()) + ")");
        double maxErr = 0.0;
        for (int t = 0; t < 6; ++t) {
            Vec3 solved;
            if (findTag(r, tagAddrs[static_cast<size_t>(t)], solved)) {
                maxErr = std::max(maxErr, dist(solved, tagTruth[static_cast<size_t>(t)]));
            }
        }
        check(maxErr < 1e-3, "finalizeFull 从机坐标误差 < 1mm (max="
                                 + std::to_string(maxErr) + ")");
    }

    // ---- 测距参与度报告：4 基站时每台从机必须有 4 条有效基站边。 ----
    IncrementalSolver reportSolver;
    reportSolver.setConfig(cfg, stations, stationAddrs);
    auto feedReportEdge = [&](int stationIdx, int tagIdx) {
        return reportSolver.feedRange(
            stationAddrs[static_cast<size_t>(stationIdx)],
            tagAddrs[static_cast<size_t>(tagIdx)],
            dist(stations[static_cast<size_t>(stationIdx)],
                 tagTruth[static_cast<size_t>(tagIdx)]));
    };
    for (int s = 0; s < 4; ++s) {
        feedReportEdge(s, 0); // 2001 满 4 条
    }
    for (int s = 0; s < 3; ++s) {
        feedReportEdge(s, 1); // 2002 故意缺 1 条
    }
    const auto reportBefore = reportSolver.rangeParticipationReport();
    const auto findParticipation = [](const uwb::RangeParticipationReport& report,
                                      uint32_t addr) -> const uwb::RangeParticipation* {
        for (const auto& device : report.devices) {
            if (device.addr == addr) {
                return &device;
            }
        }
        return nullptr;
    };
    const auto* completeTag = findParticipation(reportBefore, 2001);
    const auto* incompleteTag = findParticipation(reportBefore, 2002);
    check(reportBefore.requiredAnchorRangeCount == 3,
          "平面约束下，4 基站场景的单台门槛为 3 条基站边");
    check(reportBefore.eligibleTagCount == 2 && reportBefore.minimumTagCountSatisfied,
          "两台从机各有 3 条基站边时满足平面解算全局门槛");
    check(completeTag && completeTag->effectiveAnchorRangeCount == 4 &&
              completeTag->meetsRequirement && completeTag->includedInSolve,
          "2001 已达平面单台门槛并参与解算");
    check(incompleteTag && incompleteTag->effectiveAnchorRangeCount == 3 &&
              incompleteTag->meetsRequirement && incompleteTag->includedInSolve,
          "2002 的 3 条有效基站边满足平面定位要求");
    const SolveResult incompleteResult = reportSolver.finalizeFull();
    check(incompleteResult.rangeReport.minimumTagCountSatisfied,
          "平面门槛满足时解算结果携带通过的参与度报告");

    feedReportEdge(3, 1); // 补齐 2002 的第 4 条边
    const auto reportAfter = reportSolver.rangeParticipationReport();
    const auto* completedTag = findParticipation(reportAfter, 2002);
    check(reportAfter.eligibleTagCount == 2 && reportAfter.minimumTagCountSatisfied,
          "补齐后两台从机均达标并满足全局门槛");
    check(completedTag && completedTag->effectiveAnchorRangeCount == 4 &&
              completedTag->meetsRequirement && completedTag->includedInSolve,
          "2002 补齐后实际进入解算");

    // ---- reset 后应清空解与从机映射（基站映射保留） ----
    solver.reset();
    check(!solver.hasResult(), "reset 后无解");

    // ---- 首次凑满 6 台时数据不足：不应丢掉已记录的批次。 ----
    // 先给 6 台各喂 1 条基站边，第 6 条会尝试但无法出解；
    // 再只补齐前 2 台的其余 3 条基站边，应立即利用保留批次出解。
    IncrementalSolver retainedBatchSolver;
    retainedBatchSolver.setConfig(cfg, stations, stationAddrs);
    auto feedRetained = [&](int stationIdx, int tagIdx) -> bool {
        return retainedBatchSolver.feedRange(
            stationAddrs[static_cast<size_t>(stationIdx)],
            tagAddrs[static_cast<size_t>(tagIdx)],
            dist(stations[static_cast<size_t>(stationIdx)],
                 tagTruth[static_cast<size_t>(tagIdx)]));
    };
    for (int t = 0; t < 6; ++t) {
        check(!feedRetained(0, t), "数据不足时不应伪出解");
    }
    bool solvedAfterSupplement = false;
    for (int t = 0; t < 2; ++t) {
        for (int s = 1; s < 4; ++s) {
            solvedAfterSupplement = feedRetained(s, t) || solvedAfterSupplement;
        }
    }
    check(solvedAfterSupplement, "失败批次保留后，补齐 2 台数据即可出解");
    check(retainedBatchSolver.hasResult(), "补齐数据后已产生可用解");

    std::cout << "=== " << (failures == 0 ? "ALL PASSED" : "FAILED") << " ===\n";
    return failures == 0 ? 0 : 1;
}
