#pragma once
#include <algorithm>
#include <cmath>

// QCustomPlot's default readability strategy used by the Lite map.
struct TunnelMapTicks {
    double step;
    int divisions;
    static TunnelMapTicks forSpan(double span) {
        const double rough = span / (5.0 + 1e-10);
        if (!(rough > 0) || !std::isfinite(rough)) return {1,5};
        const double magnitude = std::pow(10.0,std::floor(std::log10(rough)));
        const double mantissa = rough / magnitude;
        double best = 1;
        for (double value : {2.0,2.5,5.0,10.0})
            if (std::abs(value-mantissa) < std::abs(best-mantissa)) best = value;
        return {best*magnitude, best == 2 ? 4 : 5};
    }
};
