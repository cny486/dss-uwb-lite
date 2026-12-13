#pragma once
#include "uwb/UwbSolveTypes.h"
#include <optional>

// Missing statistics must remain unknown; a valid empty cloud report is a real zero.
inline std::optional<uwb::RangeParticipationReport> selectRangeDiagnosticsReport(
    const uwb::RangeParticipationReport& local, bool cloudActive,
    bool hasLatest, const uwb::RangeParticipationReport& cloud) {
    if (cloudActive || local.devices.empty()) {
        if (hasLatest && cloud.stationCount > 0) return cloud;
        return std::nullopt;
    }
    return local;
}
