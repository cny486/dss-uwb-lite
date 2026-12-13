#include "uwb/DistanceCalibration.h"

#include <algorithm>
#include <cmath>
#include <set>

namespace uwb {

namespace {

// 与原 MainWindow::isSampleFresh 等价：窗口 < 0 表示永久有效。
bool isSampleFresh(int64_t nowMs, int64_t sampleTimestampMs, int64_t windowMs) {
    if (windowMs < 0) {
        return true;
    }
    return (nowMs - sampleTimestampMs) <= windowMs;
}

}  // namespace

BiasResult computeBias(const std::vector<RangeSampleLite>& originPeerSamples,
                       double knownDist,
                       int64_t nowMs,
                       const BiasOptions& opts) {
    BiasResult result;

    // 1) 新鲜度过滤 + 剔除非正距离（对应原 computeOriginPeerMeasuredDistance 的收集阶段）。
    std::vector<double> windowed;
    windowed.reserve(originPeerSamples.size());
    for (const auto& s : originPeerSamples) {
        if (!isSampleFresh(nowMs, s.timestampMs, opts.freshnessWindowMs)) {
            continue;
        }
        if (s.distanceMeters > 0.0) {
            windowed.push_back(s.distanceMeters);
        }
    }

    if (static_cast<int>(windowed.size()) < opts.minSamples) {
        result.error = "有效样本不足，请让该档设备与起点设备充分互测。当前样本="
                     + std::to_string(windowed.size());
        return result;
    }

    // 2) 均值/标准差 → 3σ 异常值剔除（与原实现逐行等价）。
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
        const double threshold = opts.outlierSigma * stddev;
        for (double d : windowed) {
            if (std::abs(d - mean) <= threshold) {
                filtered.push_back(d);
            }
        }
    }

    if (filtered.empty()) {
        result.error = "起点互测样本在异常值剔除后为空，请重新采集。";
        return result;
    }

    // 3) 中位数作为实测距离（与原实现一致）。
    std::sort(filtered.begin(), filtered.end());
    const size_t n = filtered.size();
    const double measured = (n % 2 == 0)
        ? (filtered[n / 2 - 1] + filtered[n / 2]) * 0.5
        : filtered[n / 2];

    if (!(measured > 0.0)) {
        result.error = "实测距离非正，标定无效。";
        return result;
    }

    // 4) bias = 已知距离 - 实测距离（对应原 bias = knownDist - measuredDist）。
    result.ok           = true;
    result.measuredDist = measured;
    result.bias         = knownDist - measured;
    result.sampleCount  = static_cast<int>(n);
    return result;
}

double resolveBias(const BiasTable& table,
                   double measuredDistanceMeters,
                   uint32_t channel) {
    // 1) 选表：先 table[channel]，为空则回退 table[0]（与原实现一致）。
    static const std::map<double, double> kEmpty;
    const std::map<double, double>* biasMap = &kEmpty;

    const auto chanIt = table.find(channel);
    if (chanIt != table.end() && !chanIt->second.empty()) {
        biasMap = &chanIt->second;
    } else {
        const auto fallback = table.find(0);
        if (fallback != table.end() && !fallback->second.empty()) {
            biasMap = &fallback->second;
        }
    }
    if (biasMap->empty()) {
        return 0.0;
    }

    // 2) 按测得距离线性插值（与原 resolveCalibrationBiasForDistance 逐行等价）。
    auto upperOrEqual = biasMap->lower_bound(measuredDistanceMeters);
    if (upperOrEqual == biasMap->begin()) {
        return upperOrEqual->second;             // 低于（或等于）最小档
    }
    if (upperOrEqual == biasMap->end()) {
        return std::prev(upperOrEqual)->second;  // 高于最大档
    }
    const auto lower = std::prev(upperOrEqual);
    const double span = upperOrEqual->first - lower->first;
    if (span <= 0.0) {
        return lower->second;                    // 档位重合，防除零
    }
    const double t = (measuredDistanceMeters - lower->first) / span;
    return lower->second + t * (upperOrEqual->second - lower->second);
}

}  // namespace uwb
