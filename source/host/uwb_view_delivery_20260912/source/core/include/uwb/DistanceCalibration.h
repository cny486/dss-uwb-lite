#pragma once

// DistanceCalibration.h —— 距离偏差(bias)标定的纯算法接口。
//
// 背景：把原 UWB2 独立软件"被控端"的 bias 计算逻辑
//（MainWindow::computeOriginPeerMeasuredDistance + bias = knownDist - measured）
// 抽成不依赖 Qt / 网络的纯函数，供宿主（如 1220）合并后本地直接调用，
// 取代原来的"发 AT+ 指令 → UWB2 算 → 回传 AT+UWB2"这条 TCP 往返。
//
// 设计约束（与 uwb_solver_core 一致）：只用标准 C++ 类型，无 Qt、无 Eigen、无网络。
// 算法与原实现严格等价：中位数 + 3σ 异常值剔除，bias = 已知距离 - 实测中位数。

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace uwb {

// 一条精简的测距样本：距离(米) + 采集时刻(ms)。
// timestampMs 仅在启用新鲜度窗口时使用；宿主若不做时间过滤可随意填。
struct RangeSampleLite {
    double  distanceMeters = 0.0;
    int64_t timestampMs    = 0;
};

// bias 计算参数。缺省值与原 UWB2 实现一致：
//  - outlierSigma = 3.0     （3σ 剔除阈值，对应原 kOutlierSigma）
//  - minSamples   = 1       （每条边最少有效样本数，对应原 kMinSamplesPerPair）
//  - freshnessWindowMs < 0  （不做时间过滤，对应原 kSampleTimeWindowMs = -1）
struct BiasOptions {
    double  outlierSigma      = 3.0;
    int     minSamples        = 1;
    int64_t freshnessWindowMs = -1;
};

// bias 计算结果。
struct BiasResult {
    bool        ok           = false;
    double      measuredDist = 0.0;  // 中位数 + 3σ 剔除后的实测距离(米)
    double      bias         = 0.0;  // knownDist - measuredDist
    int         sampleCount  = 0;    // 参与最终中位数的样本数(剔除后)
    std::string error;               // ok == false 时的原因
};

// 从"锚点↔某一档设备"的一组测距样本计算 bias。
//   originPeerSamples : 该档(origin↔peer)累积的测距样本。等价于原实现里
//                       rangeSamples[normalizedAddrPair(origin, peer)]。
//   knownDist         : 该档的已知真实距离(米)，即档位坐标。
//   nowMs             : 当前时刻(ms)，用于新鲜度过滤；opts.freshnessWindowMs<0 时忽略。
//   opts              : 算法参数，缺省与原 UWB2 实现一致。
// 返回：ok=true 时 bias/measuredDist/sampleCount 有效；否则看 error。
BiasResult computeBias(const std::vector<RangeSampleLite>& originPeerSamples,
                       double knownDist,
                       int64_t nowMs,
                       const BiasOptions& opts = BiasOptions{});

// ---- 消费端：把标定得到的 bias 表用回到实测距离上 ----
//
// bias 表结构：channel -> (参考距离档位[米] -> bias[米])。与原 UWB2 的
// distanceCalibrationBiasByReferenceMeters 同构。computeBias 产出的是单个 bias 值，
// 由调用方按 (channel, refDist) 填进此表；resolveBias 则按测得距离查表插值取回 bias。
using BiasTable = std::map<uint32_t, std::map<double, double>>;

// 按 (通道, 测得距离) 查 bias。逻辑与原 MainWindow::resolveCalibrationBiasForDistance 严格等价：
//   1) 先取 table[channel]；该通道为空则回退 table[0]；都为空返回 0。
//   2) 在该表的档位上按测得距离线性插值：
//        - 低于最小档 → 取最小档 bias；高于最大档 → 取最大档 bias；
//        - 中间 → 相邻两档线性插值，避免就近匹配的跳变。
// 用法：correctedDistance = measuredDistanceMeters + resolveBias(table, measuredDistanceMeters, channel);
double resolveBias(const BiasTable& table,
                   double measuredDistanceMeters,
                   uint32_t channel);

}  // namespace uwb
