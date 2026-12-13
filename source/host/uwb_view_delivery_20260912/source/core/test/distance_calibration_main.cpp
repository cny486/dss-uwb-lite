// 独立自检：验证 uwb::computeBias 与原 UWB2 实现的等价性。
// 不链接 Qt。编译：见文件末尾说明或走 CMake 目标 uwb_calib_smoke。

#include "uwb/DistanceCalibration.h"

#include <cmath>
#include <cstdio>
#include <vector>

using uwb::BiasResult;
using uwb::RangeSampleLite;

static int g_failures = 0;

static void expectNear(const char* name, double got, double want, double eps = 1e-9) {
    if (std::abs(got - want) > eps) {
        std::printf("[FAIL] %s: got %.9f, want %.9f\n", name, got, want);
        ++g_failures;
    } else {
        std::printf("[ OK ] %s = %.6f\n", name, got);
    }
}

static void expectTrue(const char* name, bool cond) {
    if (!cond) {
        std::printf("[FAIL] %s: expected true\n", name);
        ++g_failures;
    } else {
        std::printf("[ OK ] %s\n", name);
    }
}

static std::vector<RangeSampleLite> mk(std::initializer_list<double> ds) {
    std::vector<RangeSampleLite> v;
    for (double d : ds) v.push_back({d, 0});
    return v;
}

int main() {
    // 用例1：奇数个样本、无异常值。中位数应为中间值，bias = known - median。
    {
        auto s = mk({4.90, 5.00, 5.10});  // median 5.00
        BiasResult r = uwb::computeBias(s, 5.0, 0);
        expectTrue("case1 ok", r.ok);
        expectNear("case1 measured", r.measuredDist, 5.00);
        expectNear("case1 bias", r.bias, 0.0);
        expectTrue("case1 sampleCount==3", r.sampleCount == 3);
    }

    // 用例2：偶数个样本、无异常值。中位数为中间两值均值。
    {
        auto s = mk({3.00, 3.10, 3.20, 3.30});  // median (3.10+3.20)/2 = 3.15
        BiasResult r = uwb::computeBias(s, 3.0, 0);
        expectTrue("case2 ok", r.ok);
        expectNear("case2 measured", r.measuredDist, 3.15);
        expectNear("case2 bias", r.bias, 3.0 - 3.15);
    }

    // 用例3：含明显离群点，3σ 应剔除后再取中位数。
    // 数据 {5.0,5.0,5.0,5.0,50.0}：mean=14, stddev≈18；阈值 3σ≈54，
    // 50 与 mean 差 36 < 54，按原算法【不会】被剔除 —— 验证与原实现同样"温和"。
    {
        auto s = mk({5.0, 5.0, 5.0, 5.0, 50.0});
        BiasResult r = uwb::computeBias(s, 5.0, 0);
        expectTrue("case3 ok", r.ok);
        // 5 个样本排序后中位数是第3个 = 5.0（离群点在尾部不影响中位数）
        expectNear("case3 measured(median robust)", r.measuredDist, 5.0);
    }

    // 用例4：能被 3σ 剔除的情形。{1,1,1,1,1,1,1,1,1,100}
    // 剔除 100 后剩 9 个 1，中位数 1。
    {
        std::vector<RangeSampleLite> s;
        for (int i = 0; i < 9; ++i) s.push_back({1.0, 0});
        s.push_back({100.0, 0});
        BiasResult r = uwb::computeBias(s, 1.0, 0);
        expectTrue("case4 ok", r.ok);
        expectNear("case4 measured", r.measuredDist, 1.0);
        expectTrue("case4 outlier removed (count==9)", r.sampleCount == 9);
    }

    // 用例5：样本不足（minSamples 默认 1，空集应失败）。
    {
        auto s = mk({});
        BiasResult r = uwb::computeBias(s, 5.0, 0);
        expectTrue("case5 empty -> not ok", !r.ok);
    }

    // 用例6：非正距离被过滤。
    {
        auto s = mk({-1.0, 0.0, 2.0});  // 只有 2.0 有效
        BiasResult r = uwb::computeBias(s, 2.0, 0);
        expectTrue("case6 ok", r.ok);
        expectNear("case6 measured", r.measuredDist, 2.0);
        expectTrue("case6 sampleCount==1", r.sampleCount == 1);
    }

    // 用例7：新鲜度窗口过滤。窗口 1000ms，now=5000，旧样本(ts=1000)应被丢弃。
    {
        std::vector<RangeSampleLite> s = {{9.0, 1000}, {5.0, 4800}, {5.0, 4900}};
        uwb::BiasOptions opts;
        opts.freshnessWindowMs = 1000;
        BiasResult r = uwb::computeBias(s, 5.0, /*nowMs=*/5000, opts);
        expectTrue("case7 ok", r.ok);
        expectNear("case7 measured(stale dropped)", r.measuredDist, 5.0);
        expectTrue("case7 sampleCount==2", r.sampleCount == 2);
    }

    // ===== resolveBias（消费端：按通道查表 + 距离插值）=====
    // 构造一张表：通道1 有 {2m:0.02, 5m:0.05, 8m:0.10}；通道0 有 {5m:0.99}。
    uwb::BiasTable table;
    table[1] = { {2.0, 0.02}, {5.0, 0.05}, {8.0, 0.10} };
    table[0] = { {5.0, 0.99} };

    // r1: 命中档位精确值。
    expectNear("resolveBias exact 5m ch1", uwb::resolveBias(table, 5.0, 1), 0.05);
    // r2: 中间插值，3.5m 在 2..5 之间，t=(3.5-2)/(5-2)=0.5 → 0.02+0.5*(0.05-0.02)=0.035。
    expectNear("resolveBias interp 3.5m ch1", uwb::resolveBias(table, 3.5, 1), 0.035);
    // r3: 低于最小档 → 取最小档 bias。
    expectNear("resolveBias below-min 1m ch1", uwb::resolveBias(table, 1.0, 1), 0.02);
    // r4: 高于最大档 → 取最大档 bias。
    expectNear("resolveBias above-max 20m ch1", uwb::resolveBias(table, 20.0, 1), 0.10);
    // r5: 通道2无表 → 回退通道0；通道0只有一档 5m:0.99，任何距离都取它。
    expectNear("resolveBias fallback ch0", uwb::resolveBias(table, 3.0, 2), 0.99);
    // r6: 空表 → 0。
    expectNear("resolveBias empty->0", uwb::resolveBias(uwb::BiasTable{}, 5.0, 1), 0.0);
    // r7: 修正闭环：measured + resolveBias。
    {
        const double measured = 3.5, corrected = measured + uwb::resolveBias(table, 3.5, 1);
        expectNear("resolveBias corrected 3.5m", corrected, 3.535);
    }

    if (g_failures == 0) {
        std::printf("\nALL PASSED\n");
        return 0;
    }
    std::printf("\n%d FAILURE(S)\n", g_failures);
    return 1;
}
