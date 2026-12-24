#pragma once
#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <stdexcept>
#include <vector>

namespace distance_profile {
constexpr int minRounds = 1, defaultRounds = 10, maxRounds = 10;
constexpr int legacyMaxRounds = 30;
inline int requiredRounds(int planned) { return std::min(planned,3); }
inline bool validBatch(double planned, std::size_t received) {
    return planned >= minRounds && planned <= maxRounds && planned == int(planned) &&
        received >= std::size_t(requiredRounds(int(planned))) && received <= std::size_t(planned);
}

inline double trimmedMean(std::vector<double> samples) {
    if (samples.empty() || samples.size() > legacyMaxRounds)
        throw std::invalid_argument("invalid sample count");
    for (double d : samples)
        if (!(d > 0 && d <= 1000)) throw std::invalid_argument("invalid raw distance");
    if (samples.size() <= 2)
        return std::accumulate(samples.begin(),samples.end(),0.0)/samples.size();
    std::sort(samples.begin(), samples.end());
    return std::accumulate(samples.begin()+1, samples.end()-1, 0.0) / (samples.size()-2);
}

struct Point {
    double measured;
    int used;
    int total;
};
using Groups = std::map<int, std::vector<double>>; // millimetres -> one estimate per pair
inline double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return (v[v.size()/2] + v[(v.size()-1)/2]) / 2;
}

// Give each pair equal weight. With fewer than three pairs there is no majority.
inline Point combine(const std::vector<double>& estimates) {
    if (estimates.empty()) throw std::invalid_argument("empty distance group");
    const double center = median(estimates);
    std::vector<double> deviations;
    for (double d : estimates) deviations.push_back(std::abs(d-center));
    const double limit = std::max(0.001, 3 * 1.4826 * median(deviations));
    int n = 0;
    double sum = 0;
    for (double d : estimates) {
        if (estimates.size() >= 3 && std::abs(d-center) > limit) continue;
        sum += d;
        ++n;
    }
    return {sum/n, n, int(estimates.size())};
}
}
