#pragma once
#include "TunnelNetwork.h"
#include "TunnelForced.h"
#include "TunnelPlanar.h"
#include <QSet>

namespace tunnel_geometry {
struct SideLine {
  QPointF centre, tangent;
  QStringList anchors;
  bool valid = false, inferred = false;
};

struct Section {
  QString mode, id;
  double heading = 0;
  QPointF forward{0,1}, across{1,0};
  SideLine walls[2];
  QString from; // Optional UUID boundary of a manually defined section.
  QStringList manualKeys[2]; // Identities only. Refit from this batch, never old coordinates.

  // Intersect the wall with the cross-section through the measured point.
  // This preserves measured chainage, including global Y at the entrance.
  QPointF project(int side, QPointF raw) const {
    const auto& line=walls[side];
    return line.centre + line.tangent *
        (QPointF::dotProduct(raw-line.centre,forward)/QPointF::dotProduct(line.tangent,forward));
  }
};

}

namespace tunnel_network {
using Links = QMap<QString,int>;
using Stations = QMap<QString,Station>;

struct SurveyNode {
  QPointF current;
  QPointF first;
  double height;
  qint64 fixedAt;
  bool initial, confirmed;
  QJsonObject survey;
};
struct NetworkPreview {
  QMap<QString,QJsonObject> surveys;
  QMap<QString,QJsonObject> liveSurveys;
  QMap<QString,tunnel_network::Result> results;
  QMap<QString,QString> skipped;
  QString startupIssue;
  QMap<QString,QStringList> firstReferences;
  QJsonArray initializations;
  QSet<QString> participants;
  QMap<QString,QString> review;
  QMap<QString,int> usedCounts;
  bool autoApply() const {
    return review.isEmpty() && !liveSurveys.isEmpty() &&
        std::all_of(liveSurveys.cbegin(),liveSurveys.cend(),
                    [](const auto& record){return record["first_fix"].toBool();});
  }
  // Fresh fits always have an initial estimate, even for existing stations.
  // The untouched project snapshot determines whether this is a replacement.
  bool autoApply(const QMap<QString,SurveyNode>& project) const {
    if (!autoApply()) return false;
    for (auto it=liveSurveys.cbegin();it!=liveSurveys.cend();++it) {
      const auto node=project.constFind(it.key());
      if (node==project.cend() || node->initial || node->confirmed || it->value("wall_fallback").toBool())
        return false;
    }
    return true;
  }
  QJsonArray iterations;
  QJsonArray observations;
};

struct CheckedRound {
  QVector<tunnel_planar::RangeObservation> ranges;
  QStringList anchors;
  QMap<int,QString> rejected;
  QPointF point;
  double residual = 0;
  QJsonObject equations;
  bool solved = false;
};

struct Measurement {
  QMap<QString,SurveyNode> nodes;
  QString batch, calibration, epoch;
  tunnel_geometry::Section section;
  double repeatLimit = 0;
  double limit = 0;
  qint64 fixedMs = 0;
  int rounds = 0;
  bool freeCoordinates = true;
  bool sequentialOnly = false;
  tunnel_forced::Config forced;
  void orderForced(QStringList& keys) const;
  tunnel_forced::Sites batchSites(const Stations& stations) const;
  qint64 started = 0;
  QMap<QString,QString> skipped;
  QVector<Pair> pairs;
  QVector<QVector<double>> distances;
  QMap<QPair<int,int>,QJsonObject> original;
  QMap<QString,Links> links;
  QMap<QPair<int,int>,QString> exclusions;
  void useFixedControlsOnly();
  CheckedRound checkRound(const QString& key, int round,
      const Stations& stations) const;
  bool needsBridge(const QString& key, const Stations& stations) const;
  bool initializeStation(const QString& key, Stations& stations, NetworkPreview& preview) const;
  NetworkPreview solve(const QMap<QString,QJsonObject>& recovered = {}) const;
private:
  NetworkPreview fitNetwork(Stations stations, NetworkPreview preview) const;
  void fillMissing(Stations& stations, NetworkPreview& preview) const;
};

} // namespace tunnel_network
