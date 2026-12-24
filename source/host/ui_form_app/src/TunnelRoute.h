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
struct WidthStep {
    QString start;
    double width=0, tolerance=0;
};
struct Config {
    bool detect=true, pause=true;
    double snap=0.5, alert=1.0;
    QVector<Turn> turns;
    bool widthEnabled=false, lineEnabled=false, previewPending=false;
    double width=0, tolerance=0;
    QVector<WidthStep> widths;
    // Width boundaries are independent of turn detection and include the start station.
    WidthStep widthFor(const QString& key) const {
        WidthStep active{{},width,tolerance};
        const auto serial=key.right(6).toUpper();
        for(const auto& step:widths) {
            if(step.start.right(6).toUpper()>serial) break;
            active=step;
        }
        return active;
    }
    QString modeName() const {
        if (widthEnabled) return lineEnabled ? QStringLiteral("宽度约束 + 直线约束") : QStringLiteral("宽度约束");
        return lineEnabled ? QStringLiteral("直线约束") : QStringLiteral("自由定位");
    }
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
    tunnel_network::WidthBand band;
    QString widthPause;
    bool sideConflict=false, beforeSideStart=false;
    QString status(const Config& cfg) const;
    bool canSnap(const Config& cfg) const;
    QString rejection(QPointF raw,QPointF candidate,bool snapped,double before,double after,double limit) const;
    QJsonObject record(const Config& cfg,QPointF raw,QPointF candidate,bool snapped,
                       double before,double after,const QString& fallback) const;
};
using Samples=QMap<QString, Sample>;
using Decisions=QMap<QString, Decision>;
Decisions analyze(const Config& config, const tunnel_geometry::Section& base, const Samples& samples);
} // namespace tunnel_route
