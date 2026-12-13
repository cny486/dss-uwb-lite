#pragma once

#include <QPointF>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

class QCustomPlot;
class QPushButton;
class QWidget;

struct PositionXyEntry {
  QString uuid6;
  double x = 0.0;
  double y = 0.0;
};

struct PositionXyPageData {
  QString filePath;
  QVector<PositionXyEntry> entries;
  bool hasSrc = false;
  QPointF srcCoord;
  QStringList warnings;
};

QString loadPositionXyCsv(const QString& filePath, PositionXyPageData* outData);
QCustomPlot* ensurePositionXyPlot(QWidget* page, QPushButton* chooseButton, QPushButton* drawButton, QPushButton* resetButton);
void renderPositionXyPlot(QCustomPlot* plot, const PositionXyPageData& data, const QSet<QString>& connectedUuids = {});
void updatePositionXyPlotConnectionState(QCustomPlot* plot, const PositionXyPageData& data, const QSet<QString>& connectedUuids, bool resetAxes = false);
