#pragma once

// IncrementalSolver.h —— 增量热启动解算状态机（去 Qt 版）。
//
// 抽自原 MainWindow 的增量批次逻辑（onRangeSampleReceived / maybeTriggerIncrementalSolve /
// buildNoisyDistanceMatrixFromTcp / launchSolve / onComputeFinished）。
//
// 定位：厚 Solver。调用方（本地 UI / 云端服务）只喂原始测距 feedRange(a, b, meters)，
// 库内完成：样本累积 → 3σ 剔除 + 中位数聚合 → 从机自动识别 → 距离矩阵构建 →
// 组热启动初值 → 调 runSolve → 回填常驻解。满 kBatchSize 台从机自动触发一次增量解算。
//
// 与原软件差异（有意为之）：
//  - 无 QThread，全同步（核心库不引线程，见交接文档 §4）。
//  - 无时间窗过滤：原 kSampleTimeWindowMs = -1（永久有效），时间戳本就不参与过滤，
//    故纯库不引入时钟依赖，样本不带时间戳。
//  - 无标定查表：ch/标定修正归喂入层（见 P1 结论，SolveInput 不含 channel）。
//  - 无 Qt 日志：诊断信息进 SolveResult::log。

#include "uwb/UwbSolveInput.h"   // 私有方法签名用 Eigen::MatrixXd + SolveInput，需含 Eigen

#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace uwb {

class IncrementalSolver {
public:
    IncrementalSolver() = default;

    // 设约束配置 + 基站真值 + 基站地址。
    // 建立基站 addr -> nodeIndex 映射（nodeIndex 依 stationAddrs 顺序 0..N-1，即 < stationCount）。
    // stations 与 stationAddrs 必须等长；否则抛 std::invalid_argument。
    // 会重置样本 / 常驻解 / 批次状态（保留新配置）。
    void setConfig(const ConstraintConfig& cfg,
                   const std::vector<Vec3>& stations,
                   const std::vector<uint32_t>& stationAddrs);

    // 只切换约束参数：保留已累积的测距和地址映射，
    // 使旧解/热启动失效，供调用方立即按新模式重新全量解算。
    void reconfigureConstraint(const ConstraintConfig& cfg);

    // 喂一条测距（对称，内部按 normalizedAddrPair 归一）。distance 单位米。
    // 未知地址自动分配递增 nodeIndex（从机，nodeIndex >= stationCount）。
    // 若该边"恰好一端是基站"，则把另一端从机计入本批；满 kBatchSize 台触发一次增量解算。
    // 返回 true = 本次调用触发并成功产生了新解（可用 latest() 取）。
    bool feedRange(uint32_t a, uint32_t b, double meters);

    // 检查当前已接受测距的参与情况。可在尚未成功出图时调用，用于定位缺少测距的设备。
    // 统计基于每对地址聚合后的有效边；默认按当前解算链路的最少 2 台从机判断全局门槛。
    RangeParticipationReport rangeParticipationReport(int minTags = 2) const;

    bool hasResult() const { return hasResult_; }        // 是否已有可用解
    const SolveResult& latest() const { return latest_; } // 最近一次解（hasResult_ 为假时内容无意义）

    // 全量收尾：对当前全部累积样本跑满迭代（optimizeIterations = 100）。
    // 成功出解返回结果并更新 latest_/常驻解；数据不足则返回空 SolveResult（log 记原因），
    // 不改动已有的 latest_/常驻解。
    SolveResult finalizeFull();

    // 清空样本 / 常驻解 / 批次 / 从机映射（保留基站映射与 config）。
    void reset();

private:
    // ---- 常量（对齐原软件） ----
    static constexpr int    kBatchSize        = 6;    // 原 kIncrementalBatchSize
    static constexpr int    kIncIters         = 5;    // 原 kIncrementalIterations
    static constexpr int    kFullIters        = 100;  // 全量收尾迭代
    static constexpr int    kMaxSamplesPerPair = 120; // 原 kMaxSamplesPerPair
    static constexpr int    kMinSamplesPerPair = 1;   // 原 kMinSamplesPerPair
    static constexpr double kOutlierSigma      = 3.0; // 原 kOutlierSigma
    static constexpr int    kMinAnchorsPerTag  = 4;   // 原 kMinAnchorsPerTag

    using AddrPair = std::pair<uint32_t, uint32_t>;
    using AveragedDistanceMap = std::map<AddrPair, double>;

    // 小址在前（照抄 MainWindow::normalizedAddrPair）。
    static AddrPair normalizedAddrPair(uint32_t a, uint32_t b);

    // 未映射地址分配 nodeIndex（照抄 ensureDynamicTagMapping）。
    void ensureTagMapping(uint32_t addr);

    // 聚合 + 从机识别 + 建阵（照抄 buildNoisyDistanceMatrixFromTcp 去 Qt/标定版）。
    // 成功填 matrix/orderedNodeAddrs 返回 true；数据不足返回 false 并写 errorMessage。
    bool buildDistanceMatrix(Eigen::MatrixXd& matrix,
                             std::vector<uint32_t>& orderedNodeAddrs,
                             std::string& errorMessage,
                             int minTags) const;

    // 对当前样本做与建阵完全一致的正值过滤、3σ 剔除和中位数聚合。
    AveragedDistanceMap buildAveragedDistances() const;

    // 同步解算一批（照抄 launchSolve + onComputeFinished 去 Qt/线程版）。
    // incremental=true 用 kIncIters，false 用 kFullIters。
    // 成功出解返回 true 并更新 latest_/常驻解；数据不足返回 false（out 写空/原因）。
    // 批次是否清空由 feedRange 根据成功与否决定。
    bool runBatch(bool incremental, SolveResult& out);

    // ---- 配置 ----
    ConstraintConfig      config_;
    std::vector<Vec3>     stations_;
    std::vector<uint32_t> stationAddrs_;   // 基站地址，按 setConfig 顺序（== nodeIndex 0..N-1）
    int                   stationCount_ = 0;

    // ---- 状态 ----
    std::map<uint32_t, int>              addrToNodeIndex_;      // 基站 setConfig 建立，从机 feed 时分配
    std::map<AddrPair, std::deque<double>> rangeSamples_;      // 每对最多 kMaxSamplesPerPair，超则丢头
    std::map<uint32_t, Vec3>             currentSolutionByAddr_; // 常驻解（热启动初值）
    std::set<uint32_t>                   currentBatchTags_;    // 本批已计入的从机去重集
    bool                                 hasWarmState_ = false;

    SolveResult latest_;
    bool        hasResult_ = false;
};

}  // namespace uwb
