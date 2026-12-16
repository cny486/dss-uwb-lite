#pragma once
#include <QJsonArray>
#include <QMap>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QVector>

namespace tunnel_network {
struct Station {
    QPointF original, tangent;
    double height = 0;
    bool fixed = false;
};
struct Range {
    QString target, reference;
    double distance;
};
struct Result {
    QPointF position;
    double before = 0, after = 0;
    bool accepted = false;
    QString reason;
    bool ambiguous = false, changedBranch = false;
    QPointF alternative;
};
struct Pair {
    QString first, second;
};
QVector<Pair> firstFixPairs(const QStringList& ordered, const QMap<QString,Station>& known);
QVector<Pair> nearbyPairs(const QMap<QString,Station>& stations);
QMap<QString,Result> optimize(const QMap<QString,Station>& stations, const QVector<Range>& ranges,
                              double limit, QJsonArray* iterations = nullptr,
                              bool checkBends = false);
}
