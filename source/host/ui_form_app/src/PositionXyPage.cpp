#include "PositionXyPage.h"

#include "AppWindow.h"
#include "SystemFilePlotHostPage.h"

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGuiApplication>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QMap>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QSet>
#include <QToolTip>
#include <QTextStream>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>

#include "qcustomplot.h"

namespace {

constexpr int kExpectedColumnCount = 3;
constexpr int kMaxPositionParseWarnings = 12;
constexpr int kConnectedGraphIndex = 0;
constexpr int kDisconnectedGraphIndex = 1;
constexpr int kSrcGraphIndex = 2;
constexpr double kPositionPointHitRadiusPx = 12.0;
const char kXyEntryCountProperty[] = "xy_entry_count";
const char kXyHasSrcProperty[] = "xy_has_src";

void appendParseWarning(PositionXyPageData* data, const QString& warning)
{
  if (!data || warning.isEmpty()) return;
  if (data->warnings.size() < kMaxPositionParseWarnings) {
    data->warnings.push_back(warning);
    return;
  }
  if (data->warnings.size() == kMaxPositionParseWarnings) {
    data->warnings.push_back(QStringLiteral("更多异常行已省略..."));
  }
}

QString normalizeCellToken(const QString& raw)
{
  QString token = raw;
  token.remove(QChar(0xFEFF));
  token.remove(QChar(0x200B));
  token.remove(QChar(0x200C));
  token.remove(QChar(0x200D));
  token = token.trimmed();

  if (token.startsWith(QStringLiteral("=\"")) && token.endsWith(QChar::fromLatin1('"')) && token.size() >= 4) {
    token = token.mid(2, token.size() - 3);
  }
  if (token.startsWith(QChar::fromLatin1('\''))) token.remove(0, 1);
  if (token.startsWith(QChar::fromLatin1('"')) && token.endsWith(QChar::fromLatin1('"')) && token.size() >= 2) {
    token = token.mid(1, token.size() - 2);
  }
  return token.trimmed();
}

QString normalizePositionIdToken(const QString& raw)
{
  QString token = normalizeCellToken(raw).toUpper();
  static const QRegularExpression pattern(QStringLiteral("^[0-9A-Z]{1,6}$"));
  return pattern.match(token).hasMatch() ? token : QString();
}

QString displayPositionUuidSuffix(const QString& raw)
{
  const QString token = normalizePositionIdToken(raw);
  if (token.isEmpty()) return QString();
  return token.rightJustified(6, QChar::fromLatin1('0')).right(3);
}

bool isSrcToken(const QString& raw)
{
  const QString token = normalizeCellToken(raw);
  return token.trimmed().compare(QStringLiteral("src"), Qt::CaseInsensitive) == 0;
}

QStringList splitCsvRow(const QString& row)
{
  QString normalized = row;
  normalized.replace(QStringLiteral("，"), QStringLiteral(","));
  normalized.replace(QStringLiteral("；"), QStringLiteral(","));
  normalized.replace(QChar::fromLatin1('\t'), QChar::fromLatin1(','));
  if (normalized.contains(QChar::fromLatin1(','))) {
    return normalized.split(QRegularExpression(QStringLiteral("\\s*,\\s*")), Qt::KeepEmptyParts);
  }
  return normalized.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
}

void addPointLabel(QCustomPlot* plot, double x, double y, const QString& text, const QColor& color)
{
  auto* label = new QCPItemText(plot);
  label->position->setType(QCPItemPosition::ptPlotCoords);
  label->position->setCoords(x, y);
  label->setPositionAlignment(Qt::AlignLeft | Qt::AlignBottom);
  label->setPadding(QMargins(4, 2, 4, 2));
  label->setText(text);
  label->setColor(color);
  label->setFont(QFont(QStringLiteral("Microsoft YaHei"), 9));
}

QPair<double, double> paddedRange(double minValue, double maxValue)
{
  if (qFuzzyCompare(minValue, maxValue)) {
    return {minValue - 1.0, maxValue + 1.0};
  }
  const double span = maxValue - minValue;
  const double padding = std::max(0.5, span * 0.12);
  return {minValue - padding, maxValue + padding};
}

QSet<QString> buildConnectedUuidSet(const QSet<QString>& connectedUuids)
{
  QSet<QString> normalized;
  normalized.reserve(connectedUuids.size());
  for (const QString& uuid : connectedUuids) {
    const QString value = normalizePositionIdToken(uuid);
    if (!value.isEmpty()) normalized.insert(value);
  }
  return normalized;
}

void configureDeviceScatterGraph(QCPGraph* graph, const QColor& color)
{
  if (!graph) return;
  graph->setLineStyle(QCPGraph::lsNone);
  graph->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCircle, QPen(color), QBrush(color), 10));
}

bool positionXyPlotNeedsRebuild(QCustomPlot* plot, const PositionXyPageData& data)
{
  if (!plot) return true;
  if (plot->graphCount() < (data.hasSrc ? 3 : 2)) return true;
  if (plot->property(kXyEntryCountProperty).toInt() != data.entries.size()) return true;
  if (plot->property(kXyHasSrcProperty).toBool() != data.hasSrc) return true;
  return false;
}

void rebuildPositionXyPlot(QCustomPlot* plot, const PositionXyPageData& data)
{
  if (!plot) return;

  plot->clearGraphs();
  plot->clearItems();

  auto* connectedGraph = plot->addGraph();
  configureDeviceScatterGraph(connectedGraph, QColor(34, 197, 94));

  auto* disconnectedGraph = plot->addGraph();
  configureDeviceScatterGraph(disconnectedGraph, QColor(239, 68, 68));

  for (const auto& entry : data.entries) {
    addPointLabel(plot,
      entry.x,
      entry.y,
      displayPositionUuidSuffix(entry.uuid6),
      QColor(31, 41, 55));
  }

  if (data.hasSrc) {
    auto* srcGraph = plot->addGraph();
    srcGraph->setLineStyle(QCPGraph::lsNone);
    srcGraph->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssStar, QColor(235, 87, 87), QColor(235, 87, 87), 16));
    srcGraph->addData(data.srcCoord.x(), data.srcCoord.y());
    addPointLabel(plot,
      data.srcCoord.x(),
      data.srcCoord.y(),
      QStringLiteral("src"),
      QColor(194, 24, 91));
  }

  plot->setProperty(kXyEntryCountProperty, data.entries.size());
  plot->setProperty(kXyHasSrcProperty, data.hasSrc);
}

void fillPositionGraphs(QCustomPlot* plot, const PositionXyPageData& data, const QSet<QString>& normalizedConnectedUuids)
{
  if (!plot) return;
  if (plot->graphCount() <= kDisconnectedGraphIndex) return;

  QVector<double> connectedXValues;
  QVector<double> connectedYValues;
  QVector<double> disconnectedXValues;
  QVector<double> disconnectedYValues;
  connectedXValues.reserve(data.entries.size());
  connectedYValues.reserve(data.entries.size());
  disconnectedXValues.reserve(data.entries.size());
  disconnectedYValues.reserve(data.entries.size());

  for (const auto& entry : data.entries) {
    if (normalizedConnectedUuids.contains(normalizePositionIdToken(entry.uuid6))) {
      connectedXValues.push_back(entry.x);
      connectedYValues.push_back(entry.y);
    } else {
      disconnectedXValues.push_back(entry.x);
      disconnectedYValues.push_back(entry.y);
    }
  }

  if (auto* connectedGraph = plot->graph(kConnectedGraphIndex)) {
    connectedGraph->setData(connectedXValues, connectedYValues, true);
  }
  if (auto* disconnectedGraph = plot->graph(kDisconnectedGraphIndex)) {
    disconnectedGraph->setData(disconnectedXValues, disconnectedYValues, true);
  }
}

void resetPositionAxes(QCustomPlot* plot, const PositionXyPageData& data)
{
  if (!plot || data.entries.isEmpty()) return;

  double minX = std::numeric_limits<double>::max();
  double maxX = std::numeric_limits<double>::lowest();
  double minY = std::numeric_limits<double>::max();
  double maxY = std::numeric_limits<double>::lowest();

  for (const auto& entry : data.entries) {
    minX = std::min(minX, entry.x);
    maxX = std::max(maxX, entry.x);
    minY = std::min(minY, entry.y);
    maxY = std::max(maxY, entry.y);
  }

  if (data.hasSrc) {
    minX = std::min(minX, data.srcCoord.x());
    maxX = std::max(maxX, data.srcCoord.x());
    minY = std::min(minY, data.srcCoord.y());
    maxY = std::max(maxY, data.srcCoord.y());
  }

  const auto xRange = paddedRange(minX, maxX);
  const auto yRange = paddedRange(minY, maxY);
  plot->xAxis->setRange(xRange.first, xRange.second);
  plot->yAxis->setRange(yRange.first, yRange.second);
}

QString formatPositionBatteryVoltage(qint64 rawBatteryValue)
{
  if (rawBatteryValue < 0) return QStringLiteral("未知");
  const double volts = (static_cast<double>(rawBatteryValue) * 6.0) / 1000.0;
  const double percent = (volts - 7.0) * 100.0 / (8.4 - 7.0);
  const int clampedPercent = std::clamp(static_cast<int>(std::lround(percent)), 0, 100);
  return QStringLiteral("%1V (%2%)")
    .arg(QString::number(volts, 'f', 3))
    .arg(clampedPercent);
}

} // namespace

QString loadPositionXyCsv(const QString& filePath, PositionXyPageData* outData)
{
  if (!outData) return QStringLiteral("内部错误：坐标输出对象为空。");

  QFile file(filePath);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
    return QStringLiteral("无法打开坐标文件：%1").arg(file.errorString());
  }

  PositionXyPageData parsed;
  parsed.filePath = filePath;

  QTextStream stream(&file);
  stream.setEncoding(QStringConverter::Utf8);
  QSet<QString> seenIds;

  bool headerSkipped = false;
  bool srcRowHandled = false;
  int fileLine = 0;
  while (!stream.atEnd()) {
    const QString line = stream.readLine();
    ++fileLine;
    if (line.trimmed().isEmpty()) continue;

    const QStringList columns = splitCsvRow(line);
    if (columns.size() < kExpectedColumnCount) {
      appendParseWarning(&parsed,
        QStringLiteral("第 %1 行已跳过：列数不足，至少需要 3 列。")
          .arg(fileLine));
      continue;
    }

    if (!headerSkipped) {
      headerSkipped = true;
      continue;
    }

    bool xOk = false;
    bool yOk = false;
    const double x = normalizeCellToken(columns.at(1)).toDouble(&xOk);
    const double y = normalizeCellToken(columns.at(2)).toDouble(&yOk);

    if (!srcRowHandled) {
      srcRowHandled = true;
      if (!isSrcToken(columns.at(0))) {
        return QStringLiteral("第 %1 行格式不正确：第一行表头之后，第二行第一列必须是 src，第二列和第三列为 SRC 坐标。")
          .arg(fileLine);
      }
      if (!xOk || !yOk) {
        return QStringLiteral("第 %1 行格式不正确：SRC 坐标不是有效数字。")
          .arg(fileLine);
      }
      parsed.hasSrc = true;
      parsed.srcCoord = QPointF(x, y);
      continue;
    }

    if (isSrcToken(columns.at(0))) {
      appendParseWarning(&parsed,
        QStringLiteral("第 %1 行已跳过：发现额外的 SRC 行，已保留第二行的 SRC 坐标。")
          .arg(fileLine));
      continue;
    }

    if (!xOk || !yOk) {
      appendParseWarning(&parsed,
        QStringLiteral("第 %1 行已跳过：坐标解析失败，请检查第 2 列和第 3 列。")
          .arg(fileLine));
      continue;
    }

    const QString positionId = normalizePositionIdToken(columns.at(0));
    if (positionId.isEmpty()) {
      appendParseWarning(&parsed,
        QStringLiteral("第 %1 行已跳过：第一列标识无法识别，支持 1-6 位数字或字符串。")
          .arg(fileLine));
      continue;
    }
    if (seenIds.contains(positionId)) {
      appendParseWarning(&parsed,
        QStringLiteral("第 %1 行已跳过：标识=%2 重复，已保留首次出现的数据。")
          .arg(fileLine)
          .arg(positionId));
      continue;
    }
    seenIds.insert(positionId);

    PositionXyEntry entry;
    entry.uuid6 = positionId;
    entry.x = x;
    entry.y = y;
    parsed.entries.push_back(entry);
  }

  if (parsed.entries.isEmpty()) {
    return QStringLiteral("坐标文件中没有解析到有效的设备坐标行。第一行按表头跳过，第二行为 src 坐标，第三行开始支持 1-6 位数字或字符串标识。");
  }
  if (!parsed.hasSrc) {
    return QStringLiteral("坐标文件缺少有效的 SRC 坐标行。第一行按表头跳过，第二行第一列必须是 src。");
  }

  *outData = parsed;
  return QString();
}

QCustomPlot* ensurePositionXyPlot(QWidget* page, QPushButton* chooseButton, QPushButton* drawButton, QPushButton* resetButton)
{
  if (!page) return nullptr;

  auto* existingPlot = page->findChild<QCustomPlot*>(QStringLiteral("xy_position_plot"));
  if (existingPlot) return existingPlot;

  auto* rootLayout = qobject_cast<QVBoxLayout*>(page->layout());
  if (!rootLayout) {
    rootLayout = new QVBoxLayout(page);
    rootLayout->setContentsMargins(18, 16, 18, 16);
    rootLayout->setSpacing(12);

    auto* buttonRow = new QHBoxLayout();
    buttonRow->setSpacing(14);

    auto configureButton = [](QPushButton* button, int minWidth) {
      if (!button) return;
      button->setMinimumWidth(minWidth);
      button->setMinimumHeight(44);
      button->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    };

    configureButton(chooseButton, 150);
    configureButton(drawButton, 120);
    configureButton(resetButton, 120);

    if (chooseButton) buttonRow->addWidget(chooseButton);
    if (drawButton) buttonRow->addWidget(drawButton);
    if (resetButton) buttonRow->addWidget(resetButton);
    buttonRow->addStretch();
    rootLayout->addLayout(buttonRow);
  }

  auto* plot = new QCustomPlot(page);
  plot->setObjectName(QStringLiteral("xy_position_plot"));
  plot->setMinimumSize(480, 360);
  plot->legend->setVisible(false);
  plot->xAxis->setLabel(QStringLiteral("X (m)"));
  plot->yAxis->setLabel(QStringLiteral("Y (m)"));
  plot->axisRect()->setupFullAxesBox(true);
  plot->axisRect()->setRangeDrag(Qt::Horizontal | Qt::Vertical);
  plot->axisRect()->setRangeZoom(Qt::Horizontal | Qt::Vertical);
  plot->setInteraction(QCP::iRangeDrag, true);
  plot->setInteraction(QCP::iRangeZoom, true);
  plot->setInteraction(QCP::iSelectPlottables, false);
  plot->xAxis->grid()->setVisible(true);
  plot->yAxis->grid()->setVisible(true);
  rootLayout->addWidget(plot, 1);
  return plot;
}

void renderPositionXyPlot(QCustomPlot* plot, const PositionXyPageData& data, const QSet<QString>& connectedUuids)
{
  updatePositionXyPlotConnectionState(plot, data, connectedUuids, true);
}

void updatePositionXyPlotConnectionState(QCustomPlot* plot, const PositionXyPageData& data, const QSet<QString>& connectedUuids, bool resetAxes)
{
  if (!plot) return;
  if (data.entries.isEmpty()) {
    plot->clearGraphs();
    plot->clearItems();
    plot->replot(QCustomPlot::rpQueuedReplot);
    return;
  }

  if (positionXyPlotNeedsRebuild(plot, data)) rebuildPositionXyPlot(plot, data);

  fillPositionGraphs(plot, data, buildConnectedUuidSet(connectedUuids));
  if (resetAxes) resetPositionAxes(plot, data);
  plot->replot(QCustomPlot::rpQueuedReplot);
}

void AppWindow::onChooseXyClicked()
{
  const QString filePath = QFileDialog::getOpenFileName(this,
    QStringLiteral("选择坐标 CSV 文件"),
    QString(),
    QStringLiteral("CSV Files (*.csv);;All Files (*.*)"));
  if (filePath.isEmpty()) return;

  PositionXyPageData parsed;
  const QString error = loadPositionXyCsv(filePath, &parsed);
  if (!error.isEmpty()) {
    showSafeWarning(this, QStringLiteral("坐标文件解析失败"), error);
    return;
  }

  xyPositionPageData_ = parsed;
  if (systemFilePlotHostPage_) {
    QMap<QString, QPointF> coordinates;
    for (const PositionXyEntry& entry : parsed.entries) {
      coordinates.insert(entry.uuid6.trimmed().toUpper(), QPointF(entry.x, entry.y));
    }
    if (parsed.hasSrc) coordinates.insert(QStringLiteral("__src__"), parsed.srcCoord);
    systemFilePlotHostPage_->setCoordinates(coordinates);
  }
  syncUwbHammerPointFromPositionCsv(false);
  appendLog(QStringLiteral("[XY] 已加载坐标文件：%1，共 %2 个设备点，SRC=(%3, %4)")
    .arg(QFileInfo(filePath).fileName())
    .arg(parsed.entries.size())
    .arg(QString::number(parsed.srcCoord.x(), 'f', 3))
    .arg(QString::number(parsed.srcCoord.y(), 'f', 3)));
  for (const QString& warning : parsed.warnings) {
    appendLog(QStringLiteral("[XY] %1").arg(warning));
  }

  QString loadedMessage = QStringLiteral("已记住 %1 个 UUID 坐标，请点击“画坐标图”查看。")
    .arg(parsed.entries.size());
  if (!parsed.warnings.isEmpty()) {
    loadedMessage += QStringLiteral("\n\n另外跳过了 %1 行异常数据，可在日志里查看原因。")
      .arg(parsed.warnings.size() > kMaxPositionParseWarnings ? kMaxPositionParseWarnings : parsed.warnings.size());
  }
  showSafeInformation(this,
    QStringLiteral("坐标文件已加载"),
    loadedMessage);
}

void AppWindow::onDrawXyClicked()
{
  if (xyPositionPageData_.entries.isEmpty()) {
    showSafeWarning(this,
      QStringLiteral("未加载坐标文件"),
      QStringLiteral("请先点击“选择坐标文件”加载 CSV 文件。"));
    return;
  }
  if (!ui_.tab_2 || !ui_.tabWidget || ui_.tabWidget->indexOf(ui_.tab_2) < 0) return;

  if (!xyPositionPlot_) {
    xyPositionPlot_ = ensurePositionXyPlot(ui_.tab_2, ui_.choose_xy, ui_.draw_xy, ui_.reset_xy);
    installPositionXyPlotInteractions();
  }
  refreshPositionXyPlot(true);
  syncUwbHammerPointFromPositionCsv(true);

  if (ui_.tabWidget && ui_.tab_2 && ui_.tabWidget->indexOf(ui_.tab_2) >= 0) {
    ui_.tabWidget->setCurrentWidget(ui_.tab_2);
  }
}

void AppWindow::onResetXyClicked()
{
  if (xyPositionPageData_.entries.isEmpty()) {
    showSafeWarning(this,
      QStringLiteral("未加载坐标文件"),
      QStringLiteral("请先点击“选择坐标文件”加载 CSV 文件。"));
    return;
  }
  if (!ui_.tab_2 || !ui_.tabWidget || ui_.tabWidget->indexOf(ui_.tab_2) < 0) return;

  if (!xyPositionPlot_) {
    xyPositionPlot_ = ensurePositionXyPlot(ui_.tab_2, ui_.choose_xy, ui_.draw_xy, ui_.reset_xy);
    installPositionXyPlotInteractions();
  }
  refreshPositionXyPlot(true);

  if (ui_.tabWidget && ui_.tab_2 && ui_.tabWidget->indexOf(ui_.tab_2) >= 0) {
    ui_.tabWidget->setCurrentWidget(ui_.tab_2);
  }
}

QSet<QString> AppWindow::connectedPositionUuids() const
{
  QSet<QString> uuids;
  for (auto it = cachedDeviceStatsRows_.cbegin(); it != cachedDeviceStatsRows_.cend(); ++it) {
    if (!it->connected) continue;
    const QString uuid6 = normalizeUuid6(it->uuid6);
    if (!uuid6.isEmpty()) uuids.insert(uuid6);
  }
  return uuids;
}

void AppWindow::installPositionXyPlotInteractions()
{
  if (!xyPositionPlot_) return;
  xyPositionPlot_->setMouseTracking(true);
  xyPositionPlot_->installEventFilter(this);
  connect(xyPositionPlot_, &QCustomPlot::mouseMove, this, &AppWindow::onPositionXyPlotMouseMove, Qt::UniqueConnection);
  connect(xyPositionPlot_, &QCustomPlot::mousePress, this, &AppWindow::onPositionXyPlotMousePress, Qt::UniqueConnection);
}

void AppWindow::schedulePositionXyPlotRefresh()
{
  if (!xyPositionPlot_ || xyPositionPageData_.entries.isEmpty()) return;
  if (xyPositionRefreshTimer_ && !xyPositionRefreshTimer_->isActive()) xyPositionRefreshTimer_->start();
}

void AppWindow::refreshPositionXyPlot(bool resetAxes)
{
  if (!xyPositionPlot_ || xyPositionPageData_.entries.isEmpty()) return;
  updatePositionXyPlotConnectionState(xyPositionPlot_, xyPositionPageData_, connectedPositionUuids(), resetAxes);
}

int AppWindow::findPositionEntryIndexAtPixel(const QPoint& pixelPos) const
{
  if (!xyPositionPlot_ || xyPositionPageData_.entries.isEmpty()) return -1;

  const double maxDistanceSquared = kPositionPointHitRadiusPx * kPositionPointHitRadiusPx;
  double bestDistanceSquared = maxDistanceSquared;
  int bestIndex = -1;
  for (int index = 0; index < xyPositionPageData_.entries.size(); ++index) {
    const auto& entry = xyPositionPageData_.entries[index];
    const double pointX = xyPositionPlot_->xAxis->coordToPixel(entry.x);
    const double pointY = xyPositionPlot_->yAxis->coordToPixel(entry.y);
    const double dx = pointX - static_cast<double>(pixelPos.x());
    const double dy = pointY - static_cast<double>(pixelPos.y());
    const double distanceSquared = (dx * dx) + (dy * dy);
    if (distanceSquared <= bestDistanceSquared) {
      bestDistanceSquared = distanceSquared;
      bestIndex = index;
    }
  }
  return bestIndex;
}

QString AppWindow::positionStatusTooltipText(const QString& uuid6) const
{
  const QString normalizedUuid = normalizeUuid6(uuid6);
  const auto it = latestPositionStatusByUuid_.constFind(normalizedUuid);
  if (it == latestPositionStatusByUuid_.cend()) {
    return QStringLiteral("UUID: %1\n暂无最新状态").arg(normalizedUuid.isEmpty() ? uuid6 : normalizedUuid);
  }

  const PositionStatusSnapshot& snapshot = it.value();
  QString text = QStringLiteral("UUID: %1\n时间: %2\n电压: %3\n增益: %4\n正在采样: %5")
    .arg(snapshot.uuid6.isEmpty() ? normalizedUuid : snapshot.uuid6)
    .arg(snapshot.timeText.isEmpty() ? QStringLiteral("未知") : snapshot.timeText)
    .arg(formatPositionBatteryVoltage(snapshot.batteryMv))
    .arg(QString::number(snapshot.gain))
    .arg(snapshot.isSampling > 0 ? QStringLiteral("是") : QStringLiteral("否"));
  if (snapshot.hasStateWord) {
    text += QStringLiteral("\n状态字: 0x%1\n生命周期: %2\n采集: %3\n网络: %4\n时间: %5\n存储: %6\nOTA: %7\n电源: %8\nUWB: %9\n输出: SD=%10 TCP=%11%12")
      .arg(snapshot.stateWord, 8, 16, QLatin1Char('0')).toUpper()
      .arg(snapshot.phase, snapshot.acquisition, snapshot.network, snapshot.timeSync,
           snapshot.storage, snapshot.ota, snapshot.power, snapshot.uwb)
      .arg(snapshot.outputSd ? QStringLiteral("开") : QStringLiteral("关"))
      .arg(snapshot.outputTcp ? QStringLiteral("开") : QStringLiteral("关"))
      .arg(snapshot.hasFault ? QStringLiteral("\n故障位: 已置位") : QString());
  }
  return text;
}

QString AppWindow::positionStatusHistoryIp(const QString& uuid6) const
{
  const QString normalizedUuid = normalizeUuid6(uuid6);
  if (normalizedUuid.isEmpty()) return QString();

  const auto it = latestPositionStatusByUuid_.constFind(normalizedUuid);
  if (it != latestPositionStatusByUuid_.cend()) {
    const QString snapshotIp = it.value().ip.trimmed();
    if (!snapshotIp.isEmpty()) return snapshotIp;
  }
  return findCurrentUwbIpByUuid(normalizedUuid, QString());
}

void AppWindow::ensurePositionStatusPopup()
{
  if (positionStatusPopup_) return;

  QWidget* popupHost = ui_.tab_2 ? static_cast<QWidget*>(ui_.tab_2) : static_cast<QWidget*>(this);
  auto* popup = new QFrame(popupHost, Qt::FramelessWindowHint | Qt::SubWindow);
  popup->setObjectName(QStringLiteral("positionStatusPopup"));
  popup->setAttribute(Qt::WA_DeleteOnClose, false);
  popup->setFocusPolicy(Qt::NoFocus);
  popup->setStyleSheet(QStringLiteral(
    "QFrame#positionStatusPopup {"
    " background:#ffffff;"
    " border:1px solid #cbd5e1;"
    " border-radius:10px;"
    "}"
    "QLabel { color:#0f172a; font-size:13px; line-height:1.45; }"
    "QPushButton#positionStatusPopupCloseButton {"
    " border:none;"
    " background:transparent;"
    " color:#64748b;"
    " font-size:16px;"
    " font-weight:700;"
    " padding:0;"
    " min-width:18px;"
    " max-width:18px;"
    " min-height:18px;"
    " max-height:18px;"
    "}"
    "QPushButton#positionStatusPopupCloseButton:hover { color:#0f172a; text-decoration:none; }"
    "QPushButton {"
    " border:none;"
    " border-top:1px solid #e2e8f0;"
    " background:transparent;"
    " color:#0f6cbd;"
    " font-size:13px;"
    " font-weight:700;"
    " padding:10px 0 2px 0;"
    " text-align:left;"
    "}"
    "QPushButton:hover { color:#0b5cab; text-decoration:underline; }"
    "QPushButton:disabled { color:#94a3b8; text-decoration:none; }"));

  auto* layout = new QVBoxLayout(popup);
  layout->setContentsMargins(12, 10, 12, 10);
  layout->setSpacing(0);

  auto* headerLayout = new QHBoxLayout();
  headerLayout->setContentsMargins(0, 0, 0, 6);
  headerLayout->setSpacing(6);
  headerLayout->addStretch();

  auto* closeButton = new QPushButton(QStringLiteral("×"), popup);
  closeButton->setObjectName(QStringLiteral("positionStatusPopupCloseButton"));
  closeButton->setCursor(Qt::PointingHandCursor);
  closeButton->setToolTip(QStringLiteral("关闭"));
  headerLayout->addWidget(closeButton, 0, Qt::AlignRight | Qt::AlignTop);
  layout->addLayout(headerLayout);

  auto* contentLabel = new QLabel(popup);
  contentLabel->setWordWrap(true);
  contentLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
  layout->addWidget(contentLabel);

  auto* historyButton = new QPushButton(QStringLiteral("查看历史波形"), popup);
  historyButton->setCursor(Qt::PointingHandCursor);
  layout->addWidget(historyButton);

  auto* hideTimer = new QTimer(this);
  hideTimer->setSingleShot(true);
  hideTimer->setInterval(5000);
  connect(hideTimer, &QTimer::timeout, this, [this]() {
    hidePositionStatusTooltip();
  });

  popup->installEventFilter(this);
  contentLabel->installEventFilter(this);
  historyButton->installEventFilter(this);
  closeButton->installEventFilter(this);

  connect(historyButton, &QPushButton::clicked, this, [this]() {
    const QString uuid6 = normalizeUuid6(hoveredPositionUuid_);
    if (uuid6.isEmpty()) return;
    const QString ip = positionStatusHistoryIp(uuid6);
    hidePositionStatusTooltip();
    showDeviceWaveHistory(ip, uuid6);
  });

  positionStatusPopup_ = popup;
  positionStatusPopupLabel_ = contentLabel;
  positionStatusPopupHistoryButton_ = historyButton;
  positionStatusPopupCloseButton_ = closeButton;
  positionStatusPopupHideTimer_ = hideTimer;
}

void AppWindow::showPositionStatusPopup(const QString& uuid6, const QString& text, const QPoint& globalPos)
{
  if (!xyPositionPlot_) return;
  ensurePositionStatusPopup();
  if (!positionStatusPopup_ || !positionStatusPopupLabel_ || !positionStatusPopupHistoryButton_) return;
  cancelPositionStatusPopupHide();

  const QString normalizedUuid = normalizeUuid6(uuid6);
  hoveredPositionUuid_ = normalizedUuid;
  hoveredPositionTooltipText_ = text;
  hoveredPositionTooltipGlobalPos_ = globalPos;

  positionStatusPopupLabel_->setText(text);
  positionStatusPopupHistoryButton_->setEnabled(!deviceWaveCacheFilePath(positionStatusHistoryIp(normalizedUuid), normalizedUuid).isEmpty());

  positionStatusPopup_->adjustSize();
  QSize popupSize = positionStatusPopup_->sizeHint();
  if (!popupSize.isValid()) popupSize = QSize(220, 120);

  QScreen* screen = QGuiApplication::screenAt(globalPos);
  if (!screen) screen = xyPositionPlot_->screen();
  if (!screen) screen = QGuiApplication::primaryScreen();
  const QRect availableGeometry = screen ? screen->availableGeometry() : QRect(globalPos, QSize(1920, 1080));

  QPoint anchor = globalPos + QPoint(16, 18);
  if (anchor.x() + popupSize.width() > availableGeometry.right()) {
    anchor.setX(globalPos.x() - popupSize.width() - 16);
  }
  if (anchor.y() + popupSize.height() > availableGeometry.bottom()) {
    anchor.setY(globalPos.y() - popupSize.height() - 16);
  }
  anchor.setX(std::max(anchor.x(), availableGeometry.left() + 6));
  anchor.setY(std::max(anchor.y(), availableGeometry.top() + 6));

  QWidget* popupHost = positionStatusPopup_->parentWidget() ? positionStatusPopup_->parentWidget() : this;
  const QPoint anchorLocal = popupHost->mapFromGlobal(anchor);
  positionStatusPopup_->move(anchorLocal);
  positionStatusPopup_->show();
  positionStatusPopup_->raise();
  schedulePositionStatusPopupHide();
  QToolTip::hideText();
}

void AppWindow::schedulePositionStatusPopupHide()
{
  if (positionStatusPopupHideTimer_) positionStatusPopupHideTimer_->start();
}

void AppWindow::cancelPositionStatusPopupHide()
{
  if (positionStatusPopupHideTimer_ && positionStatusPopupHideTimer_->isActive()) {
    positionStatusPopupHideTimer_->stop();
  }
}

void AppWindow::updatePositionStatusCache(const QJsonObject& data)
{
  const QString ip = data.value("ip").toString().trimmed();
  QString uuid6 = normalizeUuid6(data.value("uuid_suffix").toString());
  if (uuid6.isEmpty() && !ip.isEmpty()) uuid6 = normalizeUuid6(ip_uuid_suffix_.value(ip));
  if (uuid6.isEmpty()) return;

  PositionStatusSnapshot snapshot;
  snapshot.ip = ip;
  snapshot.uuid6 = uuid6;
  snapshot.timeText = data.value("time").toString(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
  snapshot.batteryMv = static_cast<qint64>(data.value("battery_mv").toDouble(-1));
  snapshot.gain = data.value("gain").toInt();
  snapshot.isSampling = data.value("is_sampling").toInt(-1);
  if (data.contains("state_word")) {
    snapshot.hasStateWord = true;
    snapshot.stateWord = static_cast<quint32>(data.value("state_word").toDouble());
    snapshot.phase = data.value("phase").toString(); snapshot.acquisition = data.value("acquisition").toString();
    snapshot.network = data.value("network").toString(); snapshot.timeSync = data.value("time_sync").toString();
    snapshot.storage = data.value("storage").toString(); snapshot.ota = data.value("ota").toString();
    snapshot.power = data.value("power").toString(); snapshot.uwb = data.value("uwb").toString();
    snapshot.outputSd = data.value("output_sd").toBool(); snapshot.outputTcp = data.value("output_tcp").toBool();
    snapshot.hasFault = data.value("fault_adc").toBool() || data.value("fault_sd").toBool()
      || data.value("fault_uwb").toBool() || data.value("fault_ota").toBool();
  }
  latestPositionStatusByUuid_.insert(uuid6, snapshot);
}

bool AppWindow::updatePositionStatusCacheFromStatusLine(const QString& line)
{
  if (!line.contains(QStringLiteral("[STA]"))) return false;

  static const QRegularExpression staRegex(
    QStringLiteral("\\[STA\\]\\s*([0-9A-Fa-f]{1,6})\\b.*?sampling=(\\d+).*?battery_mv=(\\d+).*?gain=(\\d+)"),
    QRegularExpression::DotMatchesEverythingOption);
  const QRegularExpressionMatch match = staRegex.match(line);
  if (!match.hasMatch()) return false;

  const QString uuid6 = normalizeUuid6(match.captured(1));
  if (uuid6.isEmpty()) return false;

  QString timeText;
  static const QRegularExpression timestampRegex(QStringLiteral("(20\\d{2}-\\d{2}-\\d{2}\\s+\\d{2}:\\d{2}:\\d{2})"));
  const QRegularExpressionMatch timeMatch = timestampRegex.match(line);
  if (timeMatch.hasMatch()) {
    timeText = timeMatch.captured(1);
  } else {
    timeText = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
  }

  PositionStatusSnapshot snapshot = latestPositionStatusByUuid_.value(uuid6);
  snapshot.uuid6 = uuid6;
  snapshot.timeText = timeText;
  snapshot.batteryMv = match.captured(3).toLongLong();
  snapshot.gain = match.captured(4).toInt();
  snapshot.isSampling = match.captured(2).toInt();
  if (snapshot.ip.isEmpty()) snapshot.ip = findCurrentUwbIpByUuid(uuid6, QString());
  latestPositionStatusByUuid_.insert(uuid6, snapshot);
  return true;
}

void AppWindow::hidePositionStatusTooltip()
{
  if (xyPositionHoverTimer_) xyPositionHoverTimer_->stop();
  cancelPositionStatusPopupHide();
  hoveredPositionUuid_.clear();
  hoveredPositionTooltipText_.clear();
  hoveredPositionTooltipGlobalPos_ = QPoint();
  pendingPositionHoverPixelPos_ = QPoint();
  pendingPositionHoverGlobalPos_ = QPoint();
  if (positionStatusPopup_) positionStatusPopup_->hide();
  QToolTip::hideText();
}

void AppWindow::refreshHoveredPositionStatusTooltip()
{
  if (hoveredPositionUuid_.isEmpty() || !xyPositionPlot_) return;
  const QString tooltipText = positionStatusTooltipText(hoveredPositionUuid_);
  if (tooltipText == hoveredPositionTooltipText_) return;
  showPositionStatusPopup(hoveredPositionUuid_, tooltipText, hoveredPositionTooltipGlobalPos_);
}

void AppWindow::processPositionXyHoverUpdate()
{
  if (!xyPositionPlot_) return;

  const int entryIndex = findPositionEntryIndexAtPixel(pendingPositionHoverPixelPos_);
  if (entryIndex < 0) {
    positionStatusPopupDismissedUuid_.clear();
    schedulePositionStatusPopupHide();
    return;
  }

  const QString uuid6 = normalizeUuid6(xyPositionPageData_.entries[entryIndex].uuid6);
  if (uuid6.isEmpty()) {
    positionStatusPopupDismissedUuid_.clear();
    schedulePositionStatusPopupHide();
    return;
  }

  if (!positionStatusPopupDismissedUuid_.isEmpty() && uuid6 != positionStatusPopupDismissedUuid_) {
    positionStatusPopupDismissedUuid_.clear();
  }
  if (uuid6 == positionStatusPopupDismissedUuid_ && (!positionStatusPopup_ || !positionStatusPopup_->isVisible())) {
    return;
  }

  const QString tooltipText = positionStatusTooltipText(uuid6);
  const bool sameUuid = (uuid6 == hoveredPositionUuid_);
  const bool sameText = (tooltipText == hoveredPositionTooltipText_);
  const bool movedSlightly = (pendingPositionHoverGlobalPos_ - hoveredPositionTooltipGlobalPos_).manhattanLength() <= 18;

  if (sameUuid && sameText && movedSlightly) return;

  showPositionStatusPopup(uuid6, tooltipText, pendingPositionHoverGlobalPos_);
}

void AppWindow::requestPositionStatusPacket(const QString& uuid6)
{
  const QString normalizedUuid = normalizeUuid6(uuid6);
  if (normalizedUuid.isEmpty()) return;

  const QString ip = findCurrentUwbIpByUuid(normalizedUuid, QString());
  if (ip.isEmpty()) {
    if (xyPositionPlot_) {
      const QString message = positionStatusTooltipText(normalizedUuid) + QStringLiteral("\n当前无在线连接，无法请求状态包");
      showPositionStatusPopup(normalizedUuid, message, hoveredPositionTooltipGlobalPos_);
    }
    return;
  }

  const QByteArray payload = QByteArray::fromHex("41542B00535441000000000000000000454154");
  QJsonObject params;
  params["channel"] = QStringLiteral("sensors");
  params["ip"] = ip;
  params["payload"] = QString::fromLatin1(payload.toBase64());

  QJsonObject request;
  request["kind"] = QStringLiteral("request");
  request["id"] = QStringLiteral("ui-xy-sta-") + normalizedUuid;
  request["action"] = QStringLiteral("send_raw");
  request["params"] = params;
  sendJson(request);
}

void AppWindow::onPositionXyPlotMouseMove(QMouseEvent* event)
{
  if (!event || !xyPositionPlot_) return;
  pendingPositionHoverPixelPos_ = event->pos();
  pendingPositionHoverGlobalPos_ = event->globalPosition().toPoint();
  if (xyPositionHoverTimer_ && !xyPositionHoverTimer_->isActive()) xyPositionHoverTimer_->start();
}

void AppWindow::onPositionXyPlotMousePress(QMouseEvent* event)
{
  if (!event || event->button() != Qt::LeftButton || !xyPositionPlot_) return;

  const int entryIndex = findPositionEntryIndexAtPixel(event->pos());
  if (entryIndex < 0) return;

  const QString uuid6 = normalizeUuid6(xyPositionPageData_.entries[entryIndex].uuid6);
  if (uuid6.isEmpty()) return;

  positionStatusPopupDismissedUuid_.clear();
  showPositionStatusPopup(uuid6, positionStatusTooltipText(uuid6), event->globalPosition().toPoint());
  requestPositionStatusPacket(uuid6);
}
