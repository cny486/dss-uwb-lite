#pragma once
#include "TunnelSurvey.h"
#include <optional>

namespace tunnel_route {
// Station keys are the complete project identifiers. A null optional differs from zero.
// Unknown requests automatic classification. Unassigned explicitly opts out of
// both tracks, without excluding this station from ranging.
enum Side { Unknown=-1, Left=0, Right=1, Unassigned=2 };
struct Turn {
    QString name, start, left, right, exit;
    int direction=0; // -1 left, 0 unknown, +1 right
    bool enabled=true;
    std::optional<QPointF> centre;
    std::optional<double> angle, radius;
};
struct Config {
    bool detect=true, pause=true;
    double snap=0.5, alert=1.0;
    QVector<Turn> turns;
};
struct Sample {
    QPointF point;
    int side=Unknown;
    bool initial=false, valid=true;
};
struct Decision {
    tunnel_geometry::Section section;
    int side=Unknown, turn=-1; // zero-based index in Config, -1 before first turn
    double deviation=0; // signed transverse distance to own side
    bool hasDeviation=false, trend=false, suspect=false, exitReady=false;
    QString suggestedStart, warning;
};
using Samples=QMap<QString, Sample>;
using Decisions=QMap<QString, Decision>;
Decisions analyze(const Config& config, const tunnel_geometry::Section& base, const Samples& samples);
} // namespace tunnel_route
