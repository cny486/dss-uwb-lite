// IncrementalSolver.cpp —— 增量热启动解算状态机实现（去 Qt 版）。
// 逻辑照抄 MainWindow 的 onRangeSampleReceived / maybeTriggerIncrementalSolve /
// buildNoisyDistanceMatrixFromTcp / launchSolve / onComputeFinished，去掉 Qt/线程/标定。

#include "uwb/IncrementalSolver.h"

#include "uwb/UwbSolver.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace uwb {

IncrementalSolver::AddrPair IncrementalSolver::normalizedAddrPair(uint32_t a, uint32_t b) {
    if (a <= b) {
        return {a, b};
    }
    return {b, a};
}

void IncrementalSolver::setConfig(const ConstraintConfig& cfg,
                                  const std::vector<Vec3>& stations,
                                  const std::vector<uint32_t>& stationAddrs) {
    if (stations.size() != stationAddrs.size()) {
        throw std::invalid_argument(
            "IncrementalSolver::setConfig: stations 与 stationAddrs 长度不一致");
    }

    config_       = cfg;
    stations_     = stations;
    stationAddrs_ = stationAddrs;
    stationCount_ = static_cast<int>(stations.size());

    // 重置全部运行时状态，重新建立基站地址 -> nodeIndex 映射（0..N-1）。
    addrToNodeIndex_.clear();
    rangeSamples_.clear();
    currentSolutionByAddr_.clear();
    currentBatchTags_.clear();
    hasWarmState_ = false;
    latest_ = SolveResult{};
    hasResult_ = false;

    for (int i = 0; i < stationCount_; ++i) {
        addrToNodeIndex_[stationAddrs[static_cast<size_t>(i)]] = i;
    }
}

void IncrementalSolver::reconfigureConstraint(const ConstraintConfig& cfg) {
    config_ = cfg;
    // 测距样本仍然属于当前会话，可以直接复用；旧坐标不能作为新约束的初值。
    currentSolutionByAddr_.clear();
    currentBatchTags_.clear();
    hasWarmState_ = false;
    latest_ = SolveResult{};
    hasResult_ = false;
}

void IncrementalSolver::ensureTagMapping(uint32_t addr) {
    if (addrToNodeIndex_.find(addr) != addrToNodeIndex_.end()) {
        return;
    }
    // 照抄 ensureDynamicTagMapping：nextNodeIndex = max(stationCount, 已有max+1)。
    int nextNodeIndex = stationCount_;
    for (const auto& entry : addrToNodeIndex_) {
        nextNodeIndex = std::max(nextNodeIndex, entry.second + 1);
    }
    addrToNodeIndex_[addr] = nextNodeIndex;
}

bool IncrementalSolver::feedRange(uint32_t a, uint32_t b, double meters) {
    // ---- 样本累积（照抄 onRangeSampleReceived） ----
    ensureTagMapping(a);
    ensureTagMapping(b);

    const AddrPair key = normalizedAddrPair(a, b);
    auto& samples = rangeSamples_[key];
    samples.push_back(meters);
    while (static_cast<int>(samples.size()) > kMaxSamplesPerPair) {
        samples.pop_front();
    }

    // ---- 批次触发判定（照抄 maybeTriggerIncrementalSolve） ----
    auto nodeIndexOf = [this](uint32_t addr) -> int {
        const auto it = addrToNodeIndex_.find(addr);
        return (it != addrToNodeIndex_.end()) ? it->second : -1;
    };
    const int idxA = nodeIndexOf(a);
    const int idxB = nodeIndexOf(b);
    const bool aIsStation = (idxA >= 0 && idxA < stationCount_);
    const bool bIsStation = (idxB >= 0 && idxB < stationCount_);

    uint32_t slaveAddr = 0;
    if (aIsStation && !bIsStation && idxB >= 0) {
        slaveAddr = b;
    } else if (bIsStation && !aIsStation && idxA >= 0) {
        slaveAddr = a;
    } else {
        return false;  // 基站-基站 / 从机-从机 / 未映射：不计入批次
    }

    currentBatchTags_.insert(slaveAddr);
    if (static_cast<int>(currentBatchTags_.size()) < kBatchSize) {
        return false;  // 本批尚未凑满
    }

    // 凑满一批：发起增量解算。数据暂时不足时保留本批地址，
    // 后续补到的测距会继续触发尝试；只有成功出解才消费本批。
    SolveResult out;
    const bool solved = runBatch(/*incremental=*/true, out);
    if (solved) {
        currentBatchTags_.clear();
    }
    return solved;
}

IncrementalSolver::AveragedDistanceMap IncrementalSolver::buildAveragedDistances() const {
    AveragedDistanceMap averagedDistanceByAddrPair;
    for (const auto& entry : rangeSamples_) {
        if (entry.second.empty()) {
            continue;
        }

        std::vector<double> windowed;
        windowed.reserve(entry.second.size());
        for (double d : entry.second) {
            // 无时间窗过滤（永久有效）、无标定修正（归喂入层）。仅保留有限正值。
            if (std::isfinite(d) && d > 0.0) {
                windowed.push_back(d);
            }
        }
        if (static_cast<int>(windowed.size()) < kMinSamplesPerPair) {
            continue;
        }

        double mean = 0.0;
        for (double d : windowed) {
            mean += d;
        }
        mean /= static_cast<double>(windowed.size());

        double var = 0.0;
        for (double d : windowed) {
            const double diff = d - mean;
            var += diff * diff;
        }
        var /= static_cast<double>(windowed.size());
        const double stddev = std::sqrt(var);

        std::vector<double> filtered;
        filtered.reserve(windowed.size());
        if (stddev < 1e-12) {
            filtered = windowed;
        } else {
            const double threshold = kOutlierSigma * stddev;
            for (double d : windowed) {
                if (std::abs(d - mean) <= threshold) {
                    filtered.push_back(d);
                }
            }
        }
        if (filtered.empty()) {
            continue;
        }

        std::sort(filtered.begin(), filtered.end());
        const size_t fSize = filtered.size();
        const double median = (fSize % 2 == 0)
            ? (filtered[fSize / 2 - 1] + filtered[fSize / 2]) * 0.5
            : filtered[fSize / 2];
        averagedDistanceByAddrPair[entry.first] = median;
    }
    return averagedDistanceByAddrPair;
}

RangeParticipationReport IncrementalSolver::rangeParticipationReport(int minTags) const {
    RangeParticipationReport report;
    report.stationCount = stationCount_;
    report.minimumTagCount = std::max(0, minTags);
    // In a z-fixed planar solve, three non-collinear anchors determine a tag.
    // Keep the stricter four-anchor gate for free/3D constraints, where a
    // fourth independent range removes the remaining ambiguity.
    const int minimumAnchors = config_.mode == SurfaceMode::Plane ? 3 : kMinAnchorsPerTag;
    report.requiredAnchorRangeCount = std::min(minimumAnchors, stationCount_);

    const AveragedDistanceMap averagedDistanceByAddrPair = buildAveragedDistances();
    auto nodeIndexOf = [this](uint32_t addr) -> int {
        const auto it = addrToNodeIndex_.find(addr);
        return (it != addrToNodeIndex_.end()) ? it->second : -1;
    };
    auto isStationAddr = [&nodeIndexOf, this](uint32_t addr) {
        const int index = nodeIndexOf(addr);
        return index >= 0 && index < stationCount_;
    };

    std::set<uint32_t> eligibleAddrs;
    report.devices.reserve(addrToNodeIndex_.size());
    for (const auto& mapping : addrToNodeIndex_) {
        const uint32_t addr = mapping.first;
        if (mapping.second < stationCount_) {
            continue;
        }

        RangeParticipation item;
        item.addr = addr;
        item.requiredAnchorRangeCount = report.requiredAnchorRangeCount;
        for (const auto& edge : averagedDistanceByAddrPair) {
            if (edge.first.first != addr && edge.first.second != addr) {
                continue;
            }
            ++item.effectiveRangeCount;
            const uint32_t other = edge.first.first == addr ? edge.first.second : edge.first.first;
            if (isStationAddr(other)) {
                ++item.effectiveAnchorRangeCount;
            }
        }
        if (item.effectiveRangeCount > 0) {
            ++report.observedTagCount;
        }
        item.meetsRequirement = item.effectiveAnchorRangeCount >= report.requiredAnchorRangeCount;
        if (item.meetsRequirement) {
            eligibleAddrs.insert(addr);
            ++report.eligibleTagCount;
        }
        report.devices.push_back(item);
    }

    std::sort(report.devices.begin(), report.devices.end(), [this](const auto& lhs, const auto& rhs) {
        const auto left = addrToNodeIndex_.find(lhs.addr);
        const auto right = addrToNodeIndex_.find(rhs.addr);
        const int leftIndex = left == addrToNodeIndex_.end() ? std::numeric_limits<int>::max() : left->second;
        const int rightIndex = right == addrToNodeIndex_.end() ? std::numeric_limits<int>::max() : right->second;
        if (leftIndex != rightIndex) {
            return leftIndex < rightIndex;
        }
        return lhs.addr < rhs.addr;
    });

    report.minimumTagCountSatisfied = report.eligibleTagCount >= report.minimumTagCount;
    for (auto& item : report.devices) {
        item.includedInSolve = report.minimumTagCountSatisfied && item.meetsRequirement;
        if (!item.includedInSolve) {
            continue;
        }
        for (const auto& edge : averagedDistanceByAddrPair) {
            if (edge.first.first != item.addr && edge.first.second != item.addr) {
                continue;
            }
            const uint32_t other = edge.first.first == item.addr ? edge.first.second : edge.first.first;
            if (isStationAddr(other) || eligibleAddrs.count(other) > 0) {
                ++item.solveRangeCount;
                if (isStationAddr(other)) {
                    ++item.solveAnchorRangeCount;
                }
            }
        }
    }

    std::ostringstream summary;
    summary << "基站 " << report.stationCount << " 个；单台从机至少需要 "
            << report.requiredAnchorRangeCount << " 条有效基站测距；"
            << "已发现从机 " << report.observedTagCount << " 台，达到单台要求 "
            << report.eligibleTagCount << " 台；全局至少需要 "
            << report.minimumTagCount << " 台达到要求。";
    if (!report.minimumTagCountSatisfied) {
        summary << "当前不能完整出图。";
    } else if (report.eligibleTagCount < report.observedTagCount) {
        summary << "当前只能部分出图，仍有 "
                << (report.observedTagCount - report.eligibleTagCount)
                << " 台从机未达到单台门槛。";
    } else {
        summary << "当前已发现从机均满足完整出图门槛。";
    }
    report.summary = summary.str();
    return report;
}

bool IncrementalSolver::buildDistanceMatrix(Eigen::MatrixXd& matrix,
                                            std::vector<uint32_t>& orderedNodeAddrs,
                                            std::string& errorMessage,
                                            int minTags) const {
    matrix.resize(0, 0);
    orderedNodeAddrs.clear();
    errorMessage.clear();

    // ---- 每对边聚合：3σ 剔除 + 中位数（与 rangeParticipationReport 完全一致） ----
    const AveragedDistanceMap averagedDistanceByAddrPair = buildAveragedDistances();

    if (averagedDistanceByAddrPair.empty()) {
        std::ostringstream oss;
        oss << "尚未收到足够的测距数据（每条边至少 " << kMinSamplesPerPair << " 条，当前时间窗=永久）。";
        errorMessage = oss.str();
        return false;
    }

    // 基站地址在纯库中由 setConfig 明确给定且唯一，无需反查映射/查重（原软件的
    // findMappedAddrByNodeIndex + 唯一性校验在此天然满足）。

    auto hasAveragedEdge = [&averagedDistanceByAddrPair](uint32_t addrA, uint32_t addrB) {
        const auto it = averagedDistanceByAddrPair.find(normalizedAddrPair(addrA, addrB));
        return it != averagedDistanceByAddrPair.end() && it->second > 0.0;
    };

    // ---- 候选从机：nodeIndex >= stationCount 且有有效边（照抄候选收集+去重） ----
    std::vector<std::pair<int, uint32_t>> candidateTags;
    for (const auto& entry : addrToNodeIndex_) {
        const int nodeIndex = entry.second;
        if (nodeIndex < stationCount_) {
            continue;
        }
        bool hasFreshPair = false;
        for (const auto& pairEntry : averagedDistanceByAddrPair) {
            if (pairEntry.first.first == entry.first || pairEntry.first.second == entry.first) {
                hasFreshPair = true;
                break;
            }
        }
        if (!hasFreshPair) {
            continue;
        }
        candidateTags.push_back({nodeIndex, entry.first});
    }

    std::sort(candidateTags.begin(), candidateTags.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs.first != rhs.first) {
            return lhs.first < rhs.first;
        }
        return lhs.second < rhs.second;
    });

    // 每个 nodeIndex 仅保留一个地址（取最大地址，照抄原 rbegin 去重逻辑）。
    std::vector<uint32_t> uniqueCandidateTags;
    uniqueCandidateTags.reserve(candidateTags.size());
    int lastNodeIndex = std::numeric_limits<int>::min();
    for (auto it = candidateTags.rbegin(); it != candidateTags.rend(); ++it) {
        if (it->first == lastNodeIndex) {
            continue;
        }
        lastNodeIndex = it->first;
        uniqueCandidateTags.push_back(it->second);
    }
    std::reverse(uniqueCandidateTags.begin(), uniqueCandidateTags.end());

    // ---- 入选门槛：平面至少 3 个、其他模式至少 4 个有效基站边 ----
    const int candidateCount = static_cast<int>(uniqueCandidateTags.size());
    const int minimumAnchors = config_.mode == SurfaceMode::Plane ? 3 : kMinAnchorsPerTag;
    const int requiredAnchorLinks = std::min(minimumAnchors, stationCount_);
    std::vector<uint32_t> bestTags;
    bestTags.reserve(uniqueCandidateTags.size());
    for (uint32_t candidateAddr : uniqueCandidateTags) {
        int anchorLinks = 0;
        for (uint32_t stationAddr : stationAddrs_) {
            if (hasAveragedEdge(stationAddr, candidateAddr)) {
                ++anchorLinks;
            }
        }
        if (anchorLinks >= requiredAnchorLinks) {
            bestTags.push_back(candidateAddr);
        }
    }

    if (bestTags.size() < static_cast<size_t>(minTags)) {
        std::ostringstream oss;
        oss << "自动识别失败：可用从机数不足 " << minTags
            << "（需与至少 " << requiredAnchorLinks << " 个基站有有效测距）。候选从机数=" << candidateCount << "。";
        errorMessage = oss.str();
        return false;
    }

    // ---- 组装节点顺序 + 对称距离矩阵（缺失填 0，优化器自动跳过） ----
    orderedNodeAddrs.reserve(static_cast<size_t>(stationCount_) + bestTags.size());
    orderedNodeAddrs.insert(orderedNodeAddrs.end(), stationAddrs_.begin(), stationAddrs_.end());
    orderedNodeAddrs.insert(orderedNodeAddrs.end(), bestTags.begin(), bestTags.end());

    const int numNodes = static_cast<int>(orderedNodeAddrs.size());
    matrix = Eigen::MatrixXd::Zero(numNodes, numNodes);
    for (int i = 0; i < numNodes; ++i) {
        for (int j = i + 1; j < numNodes; ++j) {
            const auto it = averagedDistanceByAddrPair.find(
                normalizedAddrPair(orderedNodeAddrs[static_cast<size_t>(i)],
                                   orderedNodeAddrs[static_cast<size_t>(j)]));
            if (it != averagedDistanceByAddrPair.end() && it->second > 0.0) {
                matrix(i, j) = it->second;
                matrix(j, i) = it->second;
            }
        }
    }
    return true;
}

bool IncrementalSolver::runBatch(bool incremental, SolveResult& out) {
    out = SolveResult{};

    Eigen::MatrixXd matrix;
    std::vector<uint32_t> orderedNodeAddrs;
    std::string errorMessage;
    if (!buildDistanceMatrix(matrix, orderedNodeAddrs, errorMessage, /*minTags=*/2)) {
        out.rangeReport = rangeParticipationReport(/*minTags=*/2);
        out.log = errorMessage + "\n" + out.rangeReport.summary;
        return false;  // 增量阶段数据不足是常态，静默等下一批
    }

    SolveInput in;
    in.stationTruth      = stations_;
    in.distanceMatrix    = std::move(matrix);
    in.orderedNodeAddrs  = orderedNodeAddrs;
    in.constraint        = config_;
    in.warmStart         = currentSolutionByAddr_;   // 热启动：常驻解作初值
    in.optimizeIterations = incremental ? kIncIters : kFullIters;
    in.minTags           = 2;

    SolveResult result = runSolve(in);
    result.rangeReport = rangeParticipationReport(/*minTags=*/2);
    if (!result.rangeReport.summary.empty()) {
        result.log += "\n--- 测距参与度检查 ---\n" + result.rangeReport.summary;
    }

    // ---- 回填常驻解（照抄 onComputeFinished：orderedNodeAddrs 前 stationCount 为基站） ----
    const int tagCount = std::min(static_cast<int>(result.tags.size()),
                                  std::max(0, static_cast<int>(orderedNodeAddrs.size()) - stationCount_));
    for (int i = 0; i < tagCount; ++i) {
        const uint32_t tagAddr = orderedNodeAddrs[static_cast<size_t>(stationCount_ + i)];
        currentSolutionByAddr_[tagAddr] = result.tags[static_cast<size_t>(i)];
    }
    hasWarmState_ = !currentSolutionByAddr_.empty();

    latest_    = result;
    hasResult_ = true;
    out        = std::move(result);
    return true;
}

SolveResult IncrementalSolver::finalizeFull() {
    SolveResult out;
    runBatch(/*incremental=*/false, out);  // 失败时 out 为空并带原因 log/report
    if (out.rangeReport.devices.empty()) {
        out.rangeReport = rangeParticipationReport(/*minTags=*/2);
    }
    // 全量收尾不消费批次去重集（对齐原软件：手动出图不清 currentBatchTags_ 语义由触发处管）。
    return out;
}

void IncrementalSolver::reset() {
    rangeSamples_.clear();
    currentSolutionByAddr_.clear();
    currentBatchTags_.clear();
    hasWarmState_ = false;
    latest_ = SolveResult{};
    hasResult_ = false;

    // 保留基站映射，清除从机动态映射。
    addrToNodeIndex_.clear();
    for (int i = 0; i < stationCount_; ++i) {
        addrToNodeIndex_[stationAddrs_[static_cast<size_t>(i)]] = i;
    }
}

}  // namespace uwb
