#include "AppWindow.h"
#include "OtaDialog.h"
#include <QFileDialog>
#include <QGroupBox>
#include <QSpinBox>
#include <QSplitter>
#include "qcustomplot.h"
#include "UwbView.h"
#include <QScreen>
#include <QScrollArea>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QSpinBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDockWidget>
#include <QDoubleValidator>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QtEndian>
#include <QFormLayout>
#include <QGridLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QMenuBar>
#include <QMessageBox>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace {
constexpr qint64 positionLifetimeMs = 15000;
int trackingInterval(const QString& file)
{
  const QSettings settings(file,QSettings::IniFormat);
  const int interval = settings.value(QStringLiteral("Fusion/interval"), 1000).toInt();
  return interval > 0 ? interval : 1000;
}
constexpr int quickAnchorCount = 4;

struct RangeObservation {
  QPointF anchor;
  double heightDifference;
  double distance;
};

// Infer two local wall lines from both sides. At bends or ties keep the measured fix.
bool constrainToWalls(const QVector<RangeObservation>& ranges, double width, QPointF& position)
{
  if (!(width > 0) || !std::isfinite(width)) return false;
  const double tolerance = std::min(width / 4, 0.30);
  double best = width + 10;
  bool found = false, ambiguous = false;
  QPointF normal;
  double offset = 0;
  for (int i = 0; i < ranges.size(); ++i) {
    const auto base = ranges[i].anchor;
    for (int j = i + 1; j < ranges.size(); ++j) {
      const auto delta = ranges[j].anchor - base;
      const double length = std::hypot(delta.x(), delta.y());
      if (length <= 0 || length < width / 2) continue;
      for (int sign : {-1, 1}) {
        const auto axis = QPointF(-delta.y(), delta.x()) * sign / length;
        bool opposite = false;
        double worst = 0;
        for (const auto& range : ranges) {
          const double d = QPointF::dotProduct(range.anchor - base, axis);
          opposite |= d > width / 2;
          worst = std::max(worst, std::min(std::abs(d), std::abs(d - width)));
        }
        if (!opposite || worst > 2 * tolerance) continue;
        const double d = QPointF::dotProduct(position - base, axis);
        const double error = d < width / 2 ? d : d - width;
        if (std::abs(error) > 2 * tolerance) continue;
        const double score = worst + std::abs(error);
        if (score < best - 1e-5) {
          normal = axis;
          offset = error - std::clamp(error, -tolerance, tolerance);
          best = score;
          found = true;
          ambiguous = false;
        } else if (score <= best + 1e-5 && std::abs(QPointF::dotProduct(axis, normal)) < 0.95) {
          ambiguous = true;
        }
      }
    }
  }
  if (!found || ambiguous) return false;
  position -= normal * offset;
  return true;
}

double rangeResidual(const QVector<RangeObservation>& ranges, const QPointF& position)
{
  double squaredError = 0;
  for (const auto& range : ranges) {
    const auto delta = position - range.anchor;
    const double error = std::hypot(delta.x(), delta.y(), range.heightDifference) - range.distance;
    squaredError += error * error;
  }
  return std::sqrt(squaredError / ranges.size());
}

bool solvePlanarPosition(const QVector<RangeObservation>& ranges, QPointF& position, double& residual)
{
  if (ranges.size() < 3) return false;
  const auto& origin = ranges.front();
  double xx = 0, xy = 0, yy = 0, xb = 0, yb = 0;
  const double originSquared = origin.distance * origin.distance -
      origin.heightDifference * origin.heightDifference;
  for (qsizetype i = 1; i < ranges.size(); ++i) {
    const auto& range = ranges[i];
    const QPointF delta = range.anchor - origin.anchor;
    const double squared = range.distance * range.distance -
        range.heightDifference * range.heightDifference;
    const double b = (QPointF::dotProduct(delta, delta) + originSquared - squared) / 2.0;
    xx += delta.x() * delta.x();
    xy += delta.x() * delta.y();
    yy += delta.y() * delta.y();
    xb += delta.x() * b;
    yb += delta.y() * b;
  }
  const double determinant = xx * yy - xy * xy;
  const double trace = xx + yy;
  if (trace == 0 || determinant <= 0.0001 * trace * trace) return false;
  position = origin.anchor + QPointF((yy * xb - xy * yb) / determinant,
                                    (xx * yb - xy * xb) / determinant);
  residual = rangeResidual(ranges, position);
  return std::isfinite(position.x()) && std::isfinite(position.y()) && std::isfinite(residual);
}

QTableWidget* makeTable(QWidget* parent, const QStringList& columns)
{
  auto* table = new QTableWidget(0, columns.size(), parent);
  table->setHorizontalHeaderLabels(columns);
  table->setSelectionBehavior(QAbstractItemView::SelectRows);
  table->setSelectionMode(QAbstractItemView::ExtendedSelection);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
  table->horizontalHeader()->setStretchLastSection(true);
  table->verticalHeader()->hide();
  table->setAlternatingRowColors(true);
  return table;
}

QString uuidForRow(const QTableWidget* table, int row)
{
  const auto* item = table->item(row, 0);
  return item ? item->data(Qt::UserRole).toString() : QString();
}

constexpr int deviceIpRole = Qt::UserRole + 1;
}

void AppWindow::initializeTunnelPages()
{
  setWindowTitle(QStringLiteral("UWB 隧道定位"));
  // Lite uses native control metrics rather than the full console's card styling.
  setStyleSheet(QStringLiteral(
      "QTabWidget::pane { border: 0; }"
      "QTabBar::tab { padding: 7px 18px; border: 0; }"
      "QTabBar::tab:selected { color: #15558a; border-bottom: 2px solid #2778ae; }"
      "QTableWidget { border: 0; alternate-background-color: #f5f8fa; }"
      "QTableWidget QLineEdit { padding: 2px 4px; border: 0; border-bottom: 1px solid #bdc9d2; }"
      "QTableWidget QLineEdit:focus { border-bottom-color: #2778ae; }"));
  setMinimumSize(980, 640);
  if (menuBar()) menuBar()->hide();
  for (auto* dock : findChildren<QDockWidget*>()) dock->hide();
  if (waveRefreshTimer_) waveRefreshTimer_->stop();
  if (waveCacheFlushTimer_) waveCacheFlushTimer_->stop();
  if (uwbCloudRetryTimer_) uwbCloudRetryTimer_->stop();


  if(!QFileInfo::exists(workSettings())){
    QSettings dst(workSettings(),QSettings::IniFormat);
    for(const auto& name:{"uwb_station_lite","uwb_station_fusion"}){QSettings src("dss",name);for(const auto& k:src.allKeys())if(k.startsWith("devices/") || k.startsWith("globalCalibration/") || k.startsWith("Fusion/") || k=="fusion/scanHistory")dst.setValue(k,src.value(k));}
    dst.setValue("initialized",true);dst.sync();
  }
  loadTunnelDevices();
  tunnelTabs_ = ui_.tabWidget;
  alarmTabIndex_ = -1;
  while (tunnelTabs_->count()) {
    auto* page = tunnelTabs_->widget(0);
    tunnelTabs_->removeTab(0);
    page->hide();
  }

  tunnelMapPage_ = new QWidget(tunnelTabs_);
  auto* mapLayout = new QGridLayout(tunnelMapPage_);
  mapLayout->setContentsMargins(4, 4, 4, 4);
  tunnelPlot_ = new QCustomPlot(tunnelMapPage_);
  tunnelPlot_->setInteractions(QCP::iRangeDrag | QCP::iRangeZoom);
  tunnelPlot_->xAxis->setLabel(QStringLiteral("隧道纵向 X（m）"));
  tunnelPlot_->yAxis->setLabel(QStringLiteral("横向 Y（m）"));
  tunnelPlot_->legend->setVisible(true);
  mapLayout->addWidget(tunnelPlot_, 0, 0);
  tunnelMapRangeStatus_ = new QLabel(tunnelMapPage_);
  tunnelMapRangeStatus_->setObjectName(QStringLiteral("tunnelMapRangeStatus"));
  tunnelMapRangeStatus_->setTextFormat(Qt::PlainText);
  tunnelMapRangeStatus_->setAttribute(Qt::WA_TransparentForMouseEvents);
  tunnelMapRangeStatus_->setWordWrap(true);
  tunnelMapRangeStatus_->setMaximumWidth(510);
  tunnelMapRangeStatus_->setStyleSheet(QStringLiteral(
      "QLabel#tunnelMapRangeStatus { color:#1F3545; background:#F4F8FC;"
      "border:1px solid #B8C9D6; border-radius:4px; padding:7px; }"));
  mapLayout->addWidget(tunnelMapRangeStatus_, 0, 0, Qt::AlignTop | Qt::AlignLeft);
  tunnelMapRangeStatus_->hide();
  tunnelTabs_->addTab(tunnelMapPage_, QStringLiteral("定位图"));

  auto* devices = new QWidget(tunnelTabs_);
  auto* deviceLayout = new QVBoxLayout(devices);
  tunnelDevicesTable_ = makeTable(devices, {QStringLiteral("UUID"), QStringLiteral("分工"),
    QStringLiteral("定位状态"), QStringLiteral("上次定位时间"), QStringLiteral("坐标（m）"), QStringLiteral("操作")});
  auto* deviceHeader = tunnelDevicesTable_->horizontalHeader();
  deviceHeader->setStretchLastSection(false);
  deviceHeader->setSectionResizeMode(4, QHeaderView::Stretch);
  deviceHeader->setSectionResizeMode(5, QHeaderView::ResizeToContents);
  tunnelDevicesTable_->verticalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
  tunnelDevicesTable_->setShowGrid(false);
  deviceLayout->addWidget(tunnelDevicesTable_, 1);
  tunnelStatus_ = new QLabel(QStringLiteral("等待设备连接"), devices);
  tunnelStatus_->setObjectName(QStringLiteral("tunnelRangeStatus"));
  tunnelStatus_->setTextFormat(Qt::PlainText);
  tunnelStatus_->setWordWrap(true);
  deviceLayout->addWidget(tunnelStatus_);
  tunnelTabs_->addTab(devices, QStringLiteral("设备及分工"));

  auto* control = new QWidget(tunnelTabs_);
  auto* controlLayout = new QVBoxLayout(control);
  auto* split = new QSplitter(Qt::Horizontal, control);
  split->setChildrenCollapsible(false);
  controlLayout->addWidget(split, 1);
  auto* devicesPane = new QWidget;
  split->addWidget(devicesPane);
  auto* left = new QVBoxLayout(devicesPane);
  auto* count = new QLabel;
  left->addWidget(count);
  auto* search = new QLineEdit;
  search->setPlaceholderText(tr("搜索 UUID 或 IP"));
  left->addWidget(search);
  tunnelOtaTable_ = makeTable(devicesPane, {tr("UUID"), tr("IP"), tr("连接"), tr("当前版本"), tr("升级状态")});
  tunnelOtaTable_->setSelectionMode(QAbstractItemView::MultiSelection);
  left->addWidget(tunnelOtaTable_, 1);
  auto* clear = new QPushButton(tr("清空选择"));
  left->addWidget(clear);
  connect(clear, &QPushButton::clicked, tunnelOtaTable_, &QTableWidget::clearSelection);
  controlSearch_ = search;
  controlCount_ = count;
  connect(search, &QLineEdit::textChanged, this, &AppWindow::refreshControlFilter);
  connect(tunnelOtaTable_, &QTableWidget::itemSelectionChanged, this, &AppWindow::refreshControlFilter);
  refreshControlFilter();

  auto* scroll = new QScrollArea;
  scroll->setWidgetResizable(true);
  split->addWidget(scroll);
  auto* panel = new QWidget;
  scroll->setWidget(panel);
  auto* right = new QVBoxLayout(panel);
  auto* hint = new QLabel(tr("发送和烧录仅操作所选设备。群发忽略选择和搜索，面向当前范围全部在线设备。"));
  hint->setWordWrap(true);
  right->addWidget(hint);
  auto* commands = new QGroupBox(tr("指令"));
  right->addWidget(commands);
  auto* cmd = new QGridLayout(commands);
  auto* presets = new QPushButton(tr("选择预设指令…"));
  cmd->addWidget(presets, 0, 0, 1, 2);
  connect(presets, &QPushButton::clicked, this, &AppWindow::onChooseCmdTemplate);
  tunnelCommand_ = new QLineEdit;
  tunnelCommand_->setPlaceholderText(tr("自定义 AT 指令或十六进制字节"));
  cmd->addWidget(tunnelCommand_, 1, 0, 1, 2);
  connect(tunnelCommand_, &QLineEdit::returnPressed, this, [this]{ sendTunnelControlCommand(false); });
  auto* range = new QPushButton(tr("两台测距"));
  cmd->addWidget(range, 3, 0);
  connect(range, &QPushButton::clicked, this, &AppWindow::chooseTunnelRangePair);
  commandProgress_ = new QDialog(this);
  commandProgress_->resize(610, 360);
  commandRows_ = new QListWidget;
  (new QVBoxLayout(commandProgress_))->addWidget(commandRows_);
  auto* results = new QPushButton(tr("指令进度"));
  cmd->addWidget(results, 3, 1);
  connect(results, &QPushButton::clicked, commandProgress_, &QDialog::show);
  tunnelCommandStatus_ = new QLabel;
  tunnelCommandStatus_->setObjectName("tunnelCommandStatus");
  tunnelCommandStatus_->setTextFormat(Qt::PlainText);
  tunnelCommandStatus_->setWordWrap(true);
  cmd->addWidget(tunnelCommandStatus_, 4, 0, 1, 2);

  auto* ota = new QGroupBox(tr("OTA 固件"));
  right->addWidget(ota);
  auto* grid = new QGridLayout(ota);
  auto* file = new QLineEdit;
  file->setPlaceholderText(tr("固件文件路径 (.bin)"));
  grid->addWidget(file, 0, 0, 1, 2);
  auto* browse = new QPushButton(tr("选择文件…"));
  grid->addWidget(browse, 1, 0);
  connect(browse, &QPushButton::clicked, this, [this, file] {
    const auto path = QFileDialog::getOpenFileName(this, tr("选择 OTA 固件"), file->text().isEmpty()
        ? QSettings("dss", "uwb_station_lite").value("ota/last_path").toString() : file->text(), tr("固件 (*.bin);;所有文件 (*)"));
    if (!path.isEmpty()) file->setText(path);
  });
  auto* slot = new QSpinBox;
  slot->setRange(1, 5);
  slot->setPrefix(tr("槽位 "));
  slot->setValue(QSettings("dss", "uwb_station_lite").value("ota/last_slot", 1).toInt());
  grid->addWidget(slot, 1, 1);
  for (bool all : {false, true}) {
    auto* send = new QPushButton(all ? tr("群发") : tr("发送"));
    cmd->addWidget(send, 2, int(all));
    connect(send, &QPushButton::clicked, this, [this, all]{ sendTunnelControlCommand(all); });
    for (bool flash : {false, true}) {
      auto* button = new QPushButton(flash ? (all ? tr("群发烧录") : tr("烧录")) : (all ? tr("群发") : tr("发送")));
      grid->addWidget(button, 2 + int(flash), int(all));
      tunnelOtaButtons_ << button;
      connect(button, &QPushButton::clicked, this, [this, file, slot, all, flash]{
        runControlOta(all, flash, file->text().trimmed(), slot->value());
      });
    }
  }
  auto* version = new QPushButton(tr("查询版本"));
  grid->addWidget(version, 4, 0);
  connect(version, &QPushButton::clicked, this, [this] {
    const auto targets = tunnelSelectedIps(tunnelOtaTable_);
    if (targets.isEmpty() || tunnelMeasuring_) {
      tunnelOtaStatus_->setText(tr("请先选择可用设备并等待测距结束。"));
      return;
    }
    sendStructuredSensorAtCommandRequest(QStringLiteral("AT+OTA"), QStringLiteral("0"), targets, false, QStringLiteral("tunnel-version"));
  });
  flashProgress_ = new QDialog(this);
  flashProgress_->setWindowTitle(tr("烧录进度与版本核对"));
  flashProgress_->resize(680, 360);
  flashRows_ = makeTable(flashProgress_, {tr("UUID"), tr("原 IP"), tr("状态与结果")});
  (new QVBoxLayout(flashProgress_))->addWidget(flashRows_);
  auto* progress = new QPushButton(tr("OTA 进度"));
  grid->addWidget(progress, 4, 1);
  connect(progress, &QPushButton::clicked, this, [this] {
    if (otaDlg_) { otaDlg_->show(); otaDlg_->raise(); }
    if (flashRows_->rowCount()) { flashProgress_->show(); flashProgress_->raise(); }
    if (!otaDlg_ && !flashRows_->rowCount()) tunnelOtaStatus_->setText(tr("暂无 OTA 任务。"));
  });
  tunnelOtaStatus_ = new QLabel(tr("包长 5120 字节。烧录使用设备已暂存的槽位，无需本地文件。"));
  tunnelOtaStatus_->setTextFormat(Qt::PlainText);
  tunnelOtaStatus_->setWordWrap(true);
  grid->addWidget(tunnelOtaStatus_, 5, 0, 1, 2);
  right->addStretch();
  split->setSizes({620, 380});
  tunnelTabs_->addTab(control, QStringLiteral("控制"));

  auto* calibration = new QWidget(tunnelTabs_);
  auto* calibrationLayout = new QVBoxLayout(calibration);
  ui_.choose_uuid->hide();
  ui_.Calibration_mode->hide();
  calibrationLayout->addWidget(new QLabel(tr("距离标定 · A、B 仅指定测距设备。后端按通道和实际间距更新补偿，同通道所有设备共享。"),calibration));
  ui_.sys_status_texts_6->setMaximumHeight(92);
  calibrationLayout->addWidget(ui_.sys_status_texts_6, 1);
  tunnelTabs_->addTab(calibration, QStringLiteral("标定"));
  tunnelTabs_->setCurrentWidget(tunnelMapPage_);

  tunnelTrackingTimer_ = new QTimer(this);
  tunnelTrackingTimer_->setInterval(trackingInterval(workSettings()));
  connect(tunnelTrackingTimer_, &QTimer::timeout, this, &AppWindow::runTunnelRound);

  installFusionOperations();
  imuOverlay_ = new QLabel(tunnelMapPage_);
  imuOverlay_->setTextFormat(Qt::PlainText);
  imuOverlay_->setAttribute(Qt::WA_TransparentForMouseEvents);
  imuOverlay_->setStyleSheet("color:#163851;background:#f2f8ff;border:1px solid #91b5ce;border-radius:6px;padding:8px;");
  mapLayout->addWidget(imuOverlay_,0,0,Qt::AlignRight|Qt::AlignVCenter);
  imuOverlay_->hide();
  auto* imuTimer = new QTimer(this);
  connect(imuTimer,&QTimer::timeout,this,&AppWindow::refreshRobotImu);
  imuTimer->start(100);
  connect(this,&AppWindow::workspaceChanged,this,[this]{navigation_.clear(); robotImu_.clear(); imuOverlay_->hide();});
  auto* refresh = new QTimer(this);
  refresh->setInterval(1000);
  connect(refresh, &QTimer::timeout, this, [this] {
    const int interval = trackingInterval(workSettings());
    if (!fastScheduled_ && interval != tunnelTrackingTimer_->interval()) tunnelTrackingTimer_->setInterval(interval);
    refreshTunnelDevices();
    if (tunnelTabs_->currentWidget() == tunnelMapPage_) renderTunnelMap();
  });
  refresh->start();
  refreshTunnelDevices();
  renderTunnelMap(true);
}


AppWindow::TunnelRole AppWindow::tunnelRoleFromUuid(const QString& uuid) const
{
  static const QRegularExpression pattern(QStringLiteral("^DSS-UWB-([DB])-([0-9]{6})$"));
  const auto match = pattern.match(uuid);
  if (!match.hasMatch()) return TunnelRole::Unknown;
  const int serial = match.captured(2).toInt();
  if (match.captured(1) == QStringLiteral("D")) return serial >= 1 ? TunnelRole::Robot : TunnelRole::Unknown;
  return serial >= 100 ? TunnelRole::AdvancingAnchor : TunnelRole::Unknown;
}

QString AppWindow::tunnelKeyForIp(const QString& ip) const
{
  const QString display = ip_uuid_display_.value(ip);
  if (!display.isEmpty() && display.size() < 64) return display;
  const QString suffix = normalizeUuid6(ip_uuid_suffix_.value(ip));
  return suffix.isEmpty() ? ip : suffix;
}

void AppWindow::loadTunnelDevices(){
  QSettings settings(workSettings(),QSettings::IniFormat);
  const int count = settings.beginReadArray(QStringLiteral("devices"));
  for (int i = 0; i < count; ++i) {
    settings.setArrayIndex(i);
    const QString uuid = settings.value(QStringLiteral("uuid")).toString();
    if(!projectRoot_.isEmpty() && !projectMembers_.contains(uuid))continue;
    bool legacyKey = false;
    uuid.toUInt(&legacyKey, 16);
    if (tunnelRoleFromUuid(uuid) == TunnelRole::Unknown && !(legacyKey && uuid.size() == 6)) continue;
    TunnelDevice device;
    device.position = settings.value(QStringLiteral("position")).toPointF();
    device.height = settings.value(QStringLiteral("height")).toDouble();
    device.references = settings.value(QStringLiteral("references")).toStringList();
    device.fixedAtMs = settings.value(QStringLiteral("fixedAtMs")).toLongLong();
    device.confirmed = settings.value(QStringLiteral("confirmed")).toBool();
    const QString role = settings.value(QStringLiteral("role")).toString();
    if (role == QStringLiteral("robot") || role == QStringLiteral("2")) {
      device.role = TunnelRole::Robot;
      if (settings.value(QStringLiteral("trackingStrategy")).toString() == QStringLiteral("all")) {
        device.trackingStrategy = TunnelTrackingStrategy::AllAnchors;
      }
    } else if (role == QStringLiteral("initial") ||
             (role == QStringLiteral("1") && device.confirmed && device.references.isEmpty())) {
      device.role = TunnelRole::InitialAnchor;
    } else {
      device.role = TunnelRole::AdvancingAnchor;
    }
    tunnelDevices_.insert(uuid, device);
  }
  settings.endArray();

}

void AppWindow::saveTunnelDevices()
{
  QSettings settings(workSettings(),QSettings::IniFormat);
  settings.beginWriteArray(QStringLiteral("devices"), tunnelDevices_.size());
  int index = 0;
  for (auto it = tunnelDevices_.cbegin(); it != tunnelDevices_.cend(); ++it) {
    settings.setArrayIndex(index++);
    settings.setValue(QStringLiteral("uuid"), it.key());
    const QString role = it->role == TunnelRole::InitialAnchor ? QStringLiteral("initial")
        : it->role == TunnelRole::AdvancingAnchor ? QStringLiteral("advancing") : QStringLiteral("robot");
    settings.setValue(QStringLiteral("role"), role);
    if (it->role == TunnelRole::Robot) {
      settings.setValue(QStringLiteral("trackingStrategy"),
          it->trackingStrategy == TunnelTrackingStrategy::AllAnchors ? QStringLiteral("all") : QStringLiteral("four"));
    }
    settings.setValue(QStringLiteral("position"), it->position);
    settings.setValue(QStringLiteral("height"), it->height);
    settings.setValue(QStringLiteral("confirmed"), it->confirmed);
    settings.setValue(QStringLiteral("fixedAtMs"), it->fixedAtMs);
    settings.setValue(QStringLiteral("references"), it->references);
  }
  settings.endArray();
  settings.sync();
  if(settings.status()!=QSettings::NoError)tunnelStatus_->setText(tr("设备配置保存失败"));
}

QStringList AppWindow::tunnelSelectedIps(QTableWidget* table) const
{
  QStringList targets;
  if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState) return targets;
  for (const auto& row : table->selectionModel()->selectedRows()) {
    const auto* item = table->item(row.row(), 0);
    if (!item) continue;
    const QString key = item->data(Qt::UserRole).toString();
    const QString ip = item->data(deviceIpRole).toString();
    if (!ip.isEmpty() && !tunnelConflictingKeys_.contains(key) && !tunnelUuidUpdates_.contains(ip) &&
        lastSensors_.contains(ip) && tunnelKeyForIp(ip) == key) targets << ip;
  }
  targets.removeDuplicates();
  return targets;
}

void AppWindow::invalidateTunnelFix(const QString& key)
{
  QSet<QString> invalidated{key};
  QStringList pending{key};
  while (!pending.isEmpty()) {
    const QString source = pending.takeLast();
    tunnelFixes_.remove(source);
    tunnelMeasureMessages_.remove(source);
    for (auto it = tunnelDevices_.begin(); it != tunnelDevices_.end(); ++it) {
      if (it->role != TunnelRole::AdvancingAnchor || !it->references.contains(source)) continue;
      it->confirmed = false;
      it->fixedAtMs = 0;
      it->references.clear();
      if (!invalidated.contains(it.key())) {
        invalidated.insert(it.key());
        pending << it.key();
      }
    }
    for (auto it = tunnelFixes_.begin(); it != tunnelFixes_.end();) {
      if (it->references.contains(source)) it = tunnelFixes_.erase(it);
      else ++it;
    }
  }
}

void AppWindow::changeTunnelRole(const QString& key, TunnelRole role)
{
  if (tunnelMeasuring_ || !tunnelDevices_.contains(key) || tunnelDevices_.value(key).role == role) return;
  invalidateTunnelFix(key);
  auto& device = tunnelDevices_[key];
  device.role = role;
  device.confirmed = false;
  device.fixedAtMs = 0;
  device.references.clear();
  saveTunnelDevices();
  tunnelDeviceRows_.clear();
  QTimer::singleShot(0, this, &AppWindow::refreshTunnelDevices);
}

void AppWindow::createTunnelDeviceRow(int row, const QString& ip, const QString& key)
{
  const auto device = tunnelDevices_.value(key);
  for (int column : {0, 2, 3}) {
    auto* item = new QTableWidgetItem;
    item->setData(Qt::UserRole, key);
    item->setData(deviceIpRole, ip);
    tunnelDevicesTable_->setItem(row, column, item);
  }
  // The UUID is drawn by its editor; the backing item holds identity roles only.
  auto* identity = new QWidget(tunnelDevicesTable_);
  auto* identityLayout = new QVBoxLayout(identity);
  identityLayout->setContentsMargins(4, 2, 4, 2);
  identityLayout->setSpacing(1);
  auto* uuidEdit = new QLineEdit(key == ip ? QString() : key, identity);
  uuidEdit->setObjectName(QStringLiteral("tunnelUuidEditor"));
  uuidEdit->setMinimumWidth(182);
  uuidEdit->setMaxLength(32);
  uuidEdit->setMinimumHeight(26);
  uuidEdit->setPlaceholderText(QStringLiteral("输入 UUID"));
  uuidEdit->setAccessibleName(QStringLiteral("UUID · %1").arg(ip));
  uuidEdit->setToolTip(QStringLiteral("设备 %1，修改 UUID 后按回车写入").arg(ip));
  auto* ipLabel = new QLabel(ip, identity);
  ipLabel->setTextFormat(Qt::PlainText);
  identityLayout->addWidget(uuidEdit);
  identityLayout->addWidget(ipLabel);
  tunnelDevicesTable_->setCellWidget(row, 0, identity);
  connect(uuidEdit, &QLineEdit::returnPressed, this, [this, ip, uuidEdit] {
    requestTunnelUuidUpdate(ip, uuidEdit->text());
  });

  if (device.role == TunnelRole::InitialAnchor || device.role == TunnelRole::AdvancingAnchor) {
    auto* roles = new QComboBox(tunnelDevicesTable_);
    roles->setObjectName(QStringLiteral("tunnelRole"));
    roles->addItem(QStringLiteral("初始基站"), static_cast<int>(TunnelRole::InitialAnchor));
    roles->addItem(QStringLiteral("推进基站"), static_cast<int>(TunnelRole::AdvancingAnchor));
    roles->setCurrentIndex(device.role == TunnelRole::InitialAnchor ? 0 : 1);
    connect(roles, &QComboBox::currentIndexChanged, this, [this, key, roles] {
      changeTunnelRole(key, static_cast<TunnelRole>(roles->currentData().toInt()));
    });
    tunnelDevicesTable_->setCellWidget(row, 1, roles);
  } else {
    auto* role = new QLabel(device.role == TunnelRole::Robot ? QStringLiteral("机器狗") : QStringLiteral("未识别"),
                            tunnelDevicesTable_);
    role->setContentsMargins(8, 0, 0, 0);
    tunnelDevicesTable_->setCellWidget(row, 1, role);
  }

  auto* coordinates = new QWidget(tunnelDevicesTable_);
  auto* coordinateLayout = new QHBoxLayout(coordinates);
  coordinateLayout->setContentsMargins(6, 3, 6, 3);
  const auto coordinate = [coordinates, coordinateLayout](const QString& axis, const QString& value) {
    auto* label = new QLabel(axis, coordinates);
    coordinateLayout->addWidget(label);
    auto* editor = new QLineEdit(value, coordinates);
    editor->setObjectName(QStringLiteral("tunnelCoordinate") + axis);
    editor->setPlaceholderText(QStringLiteral("米"));
    editor->setToolTip(QStringLiteral("以米为单位，按回车或离开输入框保存"));
    auto* validator = new QDoubleValidator(-100000.0, 100000.0, 3, editor);
    validator->setNotation(QDoubleValidator::StandardNotation);
    validator->setLocale(QLocale::c());
    editor->setValidator(validator);
    editor->setMinimumWidth(52);
    coordinateLayout->addWidget(editor, 1);
    return editor;
  };
  if (device.role == TunnelRole::InitialAnchor) {
    auto* x = coordinate(QStringLiteral("X"), device.confirmed ? QString::number(device.position.x(), 'f', 3) : QString());
    auto* y = coordinate(QStringLiteral("Y"), device.confirmed ? QString::number(device.position.y(), 'f', 3) : QString());
    auto* z = coordinate(QStringLiteral("Z"), QString::number(device.height, 'f', 3));
    const auto save = [this, key, x = QPointer<QLineEdit>(x), y = QPointer<QLineEdit>(y),
                       z = QPointer<QLineEdit>(z)] {
      if (!x || !y || !z) return;
      if (tunnelMeasuring_ || !x->hasAcceptableInput() || !y->hasAcceptableInput() || !z->hasAcceptableInput()) return;
      auto& entry = tunnelDevices_[key];
      const QPointF position(x->text().toDouble(), y->text().toDouble());
      const double height = z->text().toDouble();
      if (entry.confirmed && entry.position == position && entry.height == height) return;
      invalidateTunnelFix(key);
      entry.position = position;
      entry.height = height;
      entry.confirmed = true;
      // Surveyed coordinates leave the measurement time empty.
      entry.fixedAtMs = 0;
      saveTunnelDevices();
      tunnelMapFitted_ = false;
      tunnelStatus_->setText(QStringLiteral("%1 的初始坐标已保存").arg(key));
    };
    for (auto* editor : {x, y, z}) connect(editor, &QLineEdit::editingFinished, this, save);
  } else if (device.role != TunnelRole::Unknown) {
    auto* xy = new QLabel(coordinates);
    xy->setObjectName(QStringLiteral("tunnelXY"));
    coordinateLayout->addWidget(xy, 2);
    auto* z = coordinate(QStringLiteral("Z"), QString::number(device.height, 'f', 3));
    connect(z, &QLineEdit::editingFinished, this, [this, key, z] {
      if (tunnelMeasuring_ || !z->hasAcceptableInput()) return;
      auto& entry = tunnelDevices_[key];
      const double height = z->text().toDouble();
      if (entry.height == height) return;
      invalidateTunnelFix(key);
      entry.height = height;
      if (entry.role == TunnelRole::AdvancingAnchor) {
        entry.confirmed = false;
        entry.fixedAtMs = 0;
        entry.references.clear();
      }
      saveTunnelDevices();
    });
  } else {
    coordinateLayout->addWidget(new QLabel(QStringLiteral("—"), coordinates));
  }
  tunnelDevicesTable_->setCellWidget(row, 4, coordinates);

  auto* actions = new QWidget(tunnelDevicesTable_);
  auto* actionColumn = new QVBoxLayout(actions);
  actionColumn->setContentsMargins(4, 3, 4, 3);
  actionColumn->setSpacing(2);
  auto* actionLayout = new QHBoxLayout;
  actionColumn->addLayout(actionLayout);
  const auto button = [this, actions, actionLayout](const QString& id, const QString& label, auto handler) {
    auto* widget = new QPushButton(label, actions);
    widget->setObjectName(id);
    actionLayout->addWidget(widget);
    connect(widget, &QPushButton::clicked, this, handler);
  };
  button(QStringLiteral("tunnelLocate"), QStringLiteral("定位"), [this, key] { locateTunnelDevice(key); });
  button(QStringLiteral("tunnelLed"), QStringLiteral("闪灯"), [this, key, ip] {
    if (tunnelMeasuring_ || !lastSensors_.contains(ip) || tunnelKeyForIp(ip) != key ||
        tunnelOtaBusy(key) || tunnelUuidUpdates_.contains(ip)) return;
    sendTunnelExactAt(ip, QByteArrayLiteral("LED"), QStringLiteral("tunnel-row-led"));
  });
  button(QStringLiteral("tunnelReboot"), QStringLiteral("重启"), [this, key, ip] {
    if (tunnelMeasuring_ || tunnelOtaBusy(key) || tunnelUuidUpdates_.contains(ip)) return;
    const bool tracking = tunnelTrackingTimer_->isActive();
    tunnelTrackingTimer_->stop();
    const auto choice = QMessageBox::question(this, QStringLiteral("重启设备"), QStringLiteral("重启 %1（%2）？").arg(key, ip),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (tracking && !tunnelTrackedRobots_.isEmpty()) tunnelTrackingTimer_->start();
    if (choice != QMessageBox::Yes) return;
    if (tunnelMeasuring_ || !lastSensors_.contains(ip) || tunnelKeyForIp(ip) != key ||
        tunnelOtaBusy(key) || tunnelUuidUpdates_.contains(ip)) return;
    sendTunnelExactAt(ip, QByteArrayLiteral("RST"), QStringLiteral("tunnel-row-reboot"));
  });
  if (device.role == TunnelRole::Robot) {
    auto* trackingOptions = new QHBoxLayout;
    auto* realtime = new QCheckBox(QStringLiteral("实时定位"), actions);
    realtime->setObjectName(QStringLiteral("tunnelRealtime"));
    realtime->setAccessibleName(QStringLiteral("%1 · 实时定位").arg(key));
    realtime->setChecked(tunnelTrackedRobots_.contains(key));
    connect(realtime, &QCheckBox::toggled, this, [this, key](bool enabled) {
      setTunnelRobotTracking(key, enabled);
    });
    trackingOptions->addWidget(realtime);

    auto* strategy = new QComboBox(actions);
    strategy->setObjectName(QStringLiteral("tunnelTrackingStrategy"));
    strategy->setAccessibleName(QStringLiteral("%1 · 定位策略").arg(key));
    strategy->setToolTip(QStringLiteral("定位策略在下一轮测距生效"));
    strategy->addItem(QStringLiteral("四站快速定位"), static_cast<int>(TunnelTrackingStrategy::FourAnchors));
    strategy->addItem(QStringLiteral("全站扫描"), static_cast<int>(TunnelTrackingStrategy::AllAnchors));
    strategy->setCurrentIndex(strategy->findData(static_cast<int>(device.trackingStrategy)));
    connect(strategy, &QComboBox::currentIndexChanged, this, [this, key, strategy] {
      const auto entry = tunnelDevices_.find(key);
      if (entry == tunnelDevices_.end() || entry->role != TunnelRole::Robot) return;
      entry->trackingStrategy = static_cast<TunnelTrackingStrategy>(strategy->currentData().toInt());
      saveTunnelDevices();
    });
    trackingOptions->addWidget(strategy, 1);
    actionColumn->addLayout(trackingOptions);
    auto* controls = new QWidget(actions);
    controls->setObjectName("imuControls");
    auto* bar = new QHBoxLayout(controls);
    bar->setContentsMargins(0,0,0,0);
    auto* rate = new QSpinBox(controls);
    rate->setRange(1,2000);
    rate->setSuffix(" Hz");
    rate->setValue(robotImu_.value(key).selectedHz);
    connect(rate,&QSpinBox::valueChanged,controls,[this,key](int hz){
      robotImu_[key].selectedHz = hz;
    });
    rate->setAccessibleName(tr("IMU 标定、上传与融合频率"));
    rate->setToolTip(tr("标定、上传与融合共用 1–2000 Hz；调频前请停止融合定位"));
    bar->addWidget(rate);
    const auto apply = [this,ip,key,epoch=projectEpoch_](int hz) {
      if (epoch != projectEpoch_ || !lastSensors_.contains(ip) || tunnelOnlineIps_.value(key) != ip ||
          tunnelKeyForIp(ip) != key || !projectAllows(ip) || tunnelConflictingKeys_.contains(key) ||
          tunnelOtaBusy(key) || tunnelUuidUpdates_.contains(ip)) return;
      requestImu(key,hz);
    };
    auto* start = new QPushButton(tr("上传/调频"),controls);
    start->setObjectName("imuApply");
    auto* stop = new QPushButton(tr("停止"),controls);
    connect(start,&QPushButton::clicked,controls,[rate,apply]{ apply(rate->value()); });
    connect(stop,&QPushButton::clicked,controls,[apply]{ apply(0); });
    auto* navigation = new QPushButton(tr("IMU 标定"),controls);
    connect(navigation,&QPushButton::clicked,this,[this,key]{openNavigation(key);});
    bar->addWidget(navigation);
    bar->addWidget(start);
    bar->addWidget(stop);
    actionColumn->addWidget(controls);
    auto* sample = new QLabel(tr("IMU · 暂无数据"),actions);
    sample->setObjectName("imuSample");
    // ResizeToContents measures the cell before live samples arrive.
    const auto metrics = sample->fontMetrics();
    sample->setMinimumSize(metrics.horizontalAdvance(tr("加速度 XYZ (g)  -8.000 / -8.000 / -8.000")) + 16,
                           4 * metrics.lineSpacing() + 12);
    sample->setTextFormat(Qt::PlainText);
    actionColumn->addWidget(sample);
  }
  tunnelDevicesTable_->setCellWidget(row, 5, actions);
}

void AppWindow::refreshTunnelDeviceRows(const QStringList& ips, qint64 now)
{
  bool rebuild = ips != tunnelDeviceRows_;
  for (int row = 0; !rebuild && row < ips.size(); ++row) {
    rebuild = uuidForRow(tunnelDevicesTable_, row) != tunnelKeysByIp_.value(ips.at(row));
  }
  if (rebuild) {
    QString editIp;
    QString draft;
    if (auto* focused = qobject_cast<QLineEdit*>(QApplication::focusWidget());
        focused && focused->objectName() == QStringLiteral("tunnelUuidEditor") && focused->isModified()) {
      editIp = focused->property("deviceIp").toString();
      draft = focused->text();
    }
    tunnelDevicesTable_->setRowCount(0);
    tunnelDevicesTable_->setRowCount(ips.size());
    for (int row = 0; row < ips.size(); ++row) {
      const QString ip = ips.at(row);
      createTunnelDeviceRow(row, ip, tunnelKeysByIp_.value(ip));
      if (!editIp.isEmpty() && ip == editIp) {
        auto* editor = tunnelDevicesTable_->cellWidget(row, 0)->findChild<QLineEdit*>(QStringLiteral("tunnelUuidEditor"));
        editor->setText(draft);
        editor->setModified(true);
        editor->setFocus();
      }
    }
    tunnelDeviceRows_ = ips;
  }
  for (int row = 0; row < ips.size(); ++row) {
    const QString ip = ips.at(row);
    const QString key = tunnelKeysByIp_.value(ip);
    const auto device = tunnelDevices_.value(key);
    const auto fix = tunnelFixes_.value(key);
    const bool conflict = tunnelConflictingKeys_.contains(key);
    const bool writingUuid = tunnelUuidUpdates_.contains(ip);
    const bool robot = device.role == TunnelRole::Robot;
    const bool tracking = tunnelTrackedRobots_.contains(key);
    const auto message = tunnelMeasureMessages_.value(key);
    QString status;
    if (writingUuid) status = QStringLiteral("等待 UUID 回读");
    else if (tunnelDuplicateUuidKeys_.contains(key)) status = QStringLiteral("UUID 重复");
    else if (conflict) status = QStringLiteral("UWB 短地址重复");
    else if (tunnelOtaBusy(key)) status = QStringLiteral("升级中");
    else if (tunnelMeasuringKey_ == key) status = tunnelRangeStage_;
    else if (device.role == TunnelRole::InitialAnchor) status = device.confirmed ? QStringLiteral("已录入") : QStringLiteral("待录入坐标");
    else if (device.role == TunnelRole::Unknown) status = QStringLiteral("未识别 UUID");
    else if (device.confirmed) status = QStringLiteral("已确认");
    else if (fix.updatedMs && !robot) status = QStringLiteral("待确认坐标");
    else if (fix.updatedMs) status = now - fix.updatedMs > positionLifetimeMs ? QStringLiteral("位置过期") : QStringLiteral("已定位");
    else status = !message.isEmpty() ? QStringLiteral("待重新定位")
                                 : tracking ? QStringLiteral("等待测距") : QStringLiteral("待定位");

    const qint64 lastFix = device.confirmed ? device.fixedAtMs : fix.updatedMs;
    tunnelDevicesTable_->item(row, 2)->setText(status);
    tunnelDevicesTable_->item(row, 2)->setToolTip(tunnelUuidMessages_.value(ip, message));
    tunnelDevicesTable_->item(row, 3)->setText(lastFix > 0
        ? QDateTime::fromMSecsSinceEpoch(lastFix).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) : QStringLiteral("—"));
    auto* uuidEditor = tunnelDevicesTable_->cellWidget(row, 0)->findChild<QLineEdit*>(QStringLiteral("tunnelUuidEditor"));
    uuidEditor->setProperty("deviceIp", ip);
    uuidEditor->setReadOnly(tunnelMeasuring_ || tunnelOtaBusy(key) || writingUuid);
    auto* roles = tunnelDevicesTable_->cellWidget(row, 1);
    roles->setEnabled(!tunnelMeasuring_ && !conflict && !tunnelOtaBusy(key) && !writingUuid);
    auto* coords = tunnelDevicesTable_->cellWidget(row, 4);
    if (auto* xy = coords->findChild<QLabel*>(QStringLiteral("tunnelXY"))) {
      const QPointF point = device.confirmed ? device.position : fix.position;
      xy->setText(fix.updatedMs || device.confirmed
          ? QStringLiteral("X %1 / Y %2").arg(point.x(), 0, 'f', 2).arg(point.y(), 0, 'f', 2) : QStringLiteral("X — / Y —"));
    }
    coords->setEnabled(!tunnelMeasuring_ && !conflict && !tunnelOtaBusy(key) && !writingUuid);
    auto* actions = tunnelDevicesTable_->cellWidget(row, 5);
    auto* locate = actions->findChild<QPushButton*>(QStringLiteral("tunnelLocate"));
    const bool available = !conflict && !writingUuid && !tunnelOtaBusy(key);
    locate->setText(robot ? QStringLiteral("单次定位") : QStringLiteral("定位"));
    locate->setEnabled(!tracking && available && !tunnelMeasuring_ && device.role != TunnelRole::Unknown);
    if (auto* realtime = actions->findChild<QCheckBox*>(QStringLiteral("tunnelRealtime"))) {
      const QSignalBlocker blocker(realtime);
      realtime->setChecked(tracking);
      realtime->setEnabled(tracking || available);
      auto* strategy = actions->findChild<QComboBox*>(QStringLiteral("tunnelTrackingStrategy"));
      const QSignalBlocker strategyBlocker(strategy);
      strategy->setCurrentIndex(strategy->findData(int(device.trackingStrategy)));
      strategy->setEnabled(available);
    }
    const bool canSend = !tunnelMeasuring_ && !tunnelOtaBusy(key) && !writingUuid;
    actions->findChild<QPushButton*>(QStringLiteral("tunnelLed"))->setEnabled(canSend);
    actions->findChild<QPushButton*>(QStringLiteral("tunnelReboot"))->setEnabled(canSend);
  }
}

void AppWindow::locateTunnelDevice(const QString& key)
{
  const auto device = tunnelDevices_.value(key);
  if (device.role == TunnelRole::Robot) {
    if (!tunnelTrackedRobots_.contains(key)) measureTunnelTarget(key, false);
    return;
  }
  if (tunnelMeasuring_ || tunnelConflictingKeys_.contains(key)) return;
  if (device.role == TunnelRole::InitialAnchor || device.confirmed) {
    if (!device.confirmed) {
      tunnelStatus_->setText(QStringLiteral("请在 %1 行输入初始基站坐标").arg(key));
      return;
    }
    tunnelTabs_->setCurrentWidget(tunnelMapPage_);
    renderTunnelMap(true);
    return;
  }
  if (device.role == TunnelRole::AdvancingAnchor) {
    tunnelFixes_.remove(key);
    measureTunnelTarget(key, true);
    confirmTunnelAnchor(key);
  }
}

void AppWindow::setTunnelRobotTracking(const QString& key, bool enabled)
{
  if (enabled && tunnelDevices_.value(key).role == TunnelRole::Robot && tunnelOnlineIps_.contains(key) &&
      !tunnelConflictingKeys_.contains(key) && !tunnelOtaBusy(key) &&
      !tunnelUuidUpdates_.contains(tunnelOnlineIps_.value(key))) {
    tunnelTrackedRobots_.insert(key);
    if (!tunnelTrackingTimer_->isActive()) {
      tunnelTrackingTimer_->start();
      QMetaObject::invokeMethod(this, &AppWindow::runTunnelRound, Qt::QueuedConnection);
    }
  } else if (!enabled) {
    if (tunnelTrackedRobots_.remove(key) && tunnelMeasuringKey_ == key && uwbAutoSessionActive_) {
      uwbAutoCancelled_ = true;
      if (uwbWaitLoop_) uwbWaitLoop_->quit();
    }
    if (tunnelTrackedRobots_.isEmpty()) tunnelTrackingTimer_->stop();
  }
  refreshTunnelDevices();
}

void AppWindow::confirmTunnelAnchor(const QString& key)
{
  if (tunnelMeasuring_ || uwbAutoSessionActive_ || calibrationSessionActive_ || singleUwbMeasureWait_.active ||
      !tunnelUuidUpdates_.isEmpty() || tunnelConflictingKeys_.contains(key) || tunnelOtaBusy(key) ||
      !tunnelOnlineIps_.contains(key)) return;
  const auto candidate = tunnelFixes_.value(key);
  if (!candidate.updatedMs || candidate.references.size() < 3) return;
  const bool tracking = tunnelTrackingTimer_->isActive();
  tunnelTrackingTimer_->stop();
  const auto choice = QMessageBox::question(this, QStringLiteral("确认推进基站"),
      QStringLiteral("保存 %1 的坐标（%2，%3）m，并将它加入后续定位的参考基站？")
          .arg(key).arg(candidate.position.x(), 0, 'f', 2).arg(candidate.position.y(), 0, 'f', 2),
      QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  if (tracking && !tunnelTrackedRobots_.isEmpty()) tunnelTrackingTimer_->start();
  if (choice != QMessageBox::Yes || !tunnelDevices_.contains(key) ||
      tunnelDevices_.value(key).role != TunnelRole::AdvancingAnchor ||
      tunnelFixes_.value(key).updatedMs != candidate.updatedMs || !tunnelOnlineIps_.contains(key) ||
      tunnelConflictingKeys_.contains(key) || tunnelOtaBusy(key)) return;
  auto& device = tunnelDevices_[key];
  device.position = candidate.position;
  device.confirmed = true;
  device.references = candidate.references;
  device.fixedAtMs = candidate.updatedMs;
  tunnelFixes_.remove(key);
  saveTunnelDevices();
  refreshTunnelDevices();
  tunnelMapFitted_ = false;
}

void AppWindow::chooseTunnelRangePair()
{
  if (tunnelMeasuring_ || uwbAutoSessionActive_ || !tunnelUuidUpdates_.isEmpty()) {
    tunnelCommandStatus_->setText(QStringLiteral("当前有测距或 UUID 写入任务，请稍候。"));
    return;
  }
  refreshTunnelDevices();
  QDialog dialog(this);
  dialog.setObjectName(QStringLiteral("tunnelRangePairDialog"));
  dialog.setWindowTitle(QStringLiteral("两台设备测距"));
  dialog.setMinimumWidth(460);
  auto* form = new QFormLayout(&dialog);
  auto* first = new QComboBox(&dialog);
  auto* second = new QComboBox(&dialog);
  first->setObjectName(QStringLiteral("tunnelRangeDeviceA"));
  second->setObjectName(QStringLiteral("tunnelRangeDeviceB"));
  for (auto* selector : {first, second}) selector->addItem(QStringLiteral("请选择在线设备"));
  for (auto it = tunnelOnlineIps_.cbegin(); it != tunnelOnlineIps_.cend(); ++it) {
    const auto& uuid = it.key();
    const auto& ip = it.value();
    if (tunnelOtaBusy(uuid) || tunnelConflictingKeys_.contains(uuid) ||
        normalizeUuid6(ip_uuid_suffix_.value(ip)).size() != 6) continue;
    for (auto* selector : {first, second}) {
      selector->addItem(QStringLiteral("%1（%2）").arg(uuid, ip), uuid);
    }
  }
  if (first->count() < 3) {
    tunnelCommandStatus_->setText(QStringLiteral("两台测距需要两台在线且已登记 UUID 的可用设备。"));
    return;
  }
  form->addRow(QStringLiteral("设备 A"), first);
  form->addRow(QStringLiteral("设备 B"), second);
  auto* hint = new QLabel(QStringLiteral("分别选择两台不同设备。"), &dialog);
  hint->setWordWrap(true);
  form->addRow(hint);
  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
  auto* start = buttons->button(QDialogButtonBox::Ok);
  start->setText(QStringLiteral("开始测距"));
  start->setEnabled(false);
  buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
  form->addRow(buttons);
  const auto update = [first, second, start, hint] {
    const bool selected = first->currentIndex() > 0 && second->currentIndex() > 0;
    const bool same = selected && first->currentData() == second->currentData();
    start->setEnabled(selected && !same);
    hint->setText(same ? QStringLiteral("请把设备 A 和设备 B 设为不同设备。")
                       : QStringLiteral("分别选择两台不同设备。"));
  };
  connect(first, &QComboBox::currentIndexChanged, &dialog, update);
  connect(second, &QComboBox::currentIndexChanged, &dialog, update);
  connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
  connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
  const bool tracking = tunnelTrackingTimer_->isActive();
  tunnelTrackingTimer_->stop();
  if (dialog.exec() == QDialog::Accepted) {
    measureTunnelTarget(first->currentData().toString(), false, second->currentData().toString());
  }
  if (tracking && !tunnelTrackedRobots_.isEmpty()) tunnelTrackingTimer_->start();
}

bool AppWindow::controlTargetValid(const QString& ip, const QString& key) const
{
  return sock_ && sock_->state() == QAbstractSocket::ConnectedState && !ip.isEmpty() &&
      lastSensors_.contains(ip) && !key.isEmpty() && tunnelKeyForIp(ip) == key && projectAllows(ip) &&
      !tunnelConflictingKeys_.contains(key) && !tunnelDuplicateUuidKeys_.contains(key) && !tunnelUuidUpdates_.contains(ip);
}

QMap<QString, QString> AppWindow::controlTargets(bool all) const
{
  QMap<QString, QString> targets;
  for (int row = 0; row < tunnelOtaTable_->rowCount(); ++row) {
    const auto* item = tunnelOtaTable_->item(row, 0);
    if (!item || (!all && !item->isSelected())) continue;
    targets.insert(item->data(deviceIpRole).toString(), uuidForRow(tunnelOtaTable_, row));
  }
  return targets;
}

void AppWindow::runControlOta(bool all, bool flash, const QString& file, int slot)
{
  const auto targets = controlTargets(all);
  if (targets.isEmpty()) {
    tunnelOtaStatus_->setText(all ? tr("没有在线设备。") : tr("请先选择设备。"));
    return;
  }
  if (!flash && (!QFileInfo(file).isFile() || !QFileInfo(file).isReadable())) {
    tunnelOtaStatus_->setText(tr("请选择可读的固件文件。"));
    return;
  }
  const auto ready = [&] {
    if (tunnelMeasuring_ || !otaActiveBatchTargets_.isEmpty() || !otaPendingBatchTargets_.isEmpty() || !otaResendQueue_.isEmpty()) {
      tunnelOtaStatus_->setText(tr("请等待当前测距或上传结束。"));
      return false;
    }
    for (auto it = targets.cbegin(); it != targets.cend(); ++it) {
      const auto phase = tunnelOtaPhases_.value(it.value());
      if (!controlTargetValid(it.key(), it.value()) || (tunnelOtaBusy(it.value()) &&
          !(flash && (phase == "staged" || phase == "unknown")))) {
        tunnelOtaStatus_->setText(tr("%1 离线、身份冲突或忙，本次未下发。请核对设备状态。").arg(it.key()));
        return false;
      }
    }
    return true;
  };
  if (!ready()) return;
  const auto action = flash ? tr("烧录并重启") : tr("发送固件 %1").arg(QFileInfo(file).fileName());
  if (QMessageBox::question(this, tr("确认 OTA"), tr("对%1 %2 台设备%3？槽位 %4。")
      .arg(all ? tr("全部在线（忽略选择）") : tr("所选")).arg(targets.size()).arg(action).arg(slot),
      QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes || !ready()) return;
  if (flash) triggerOtaSdFlashForTargets(targets.keys(), slot, all);
  else startOtaUpload(targets.keys(), file, slot, 5 * 1024);
}

void AppWindow::updateCommandProgress()
{
  const auto summary = tr("指令批次 %1 · 已处理 %2/%3 台").arg(tunnelCommandBatch_)
      .arg(tunnelCommandResults_.size() - tunnelPendingCommandRows_.size()).arg(tunnelCommandResults_.size());
  tunnelCommandStatus_->setText(summary);
  commandProgress_->setWindowTitle(summary);
  for (int i = 0; i < tunnelCommandResults_.size(); ++i) {
    if (auto* item = commandRows_->item(i)) item->setText(tunnelCommandResults_.at(i));
    else commandRows_->addItem(tunnelCommandResults_.at(i));
  }
}

void AppWindow::sendTunnelControlCommand(bool all)
{
  if (!tunnelPendingCommandRows_.isEmpty() || tunnelMeasuring_) {
    tunnelCommandStatus_->setText(tr("请等待测距或上一批指令结束。"));
    return;
  }
  const auto targets = controlTargets(all);
  if (targets.isEmpty()) {
    tunnelCommandStatus_->setText(all ? tr("没有在线设备。") : tr("请先选中要发送的设备。"));
    return;
  }
  const QString command = tunnelCommand_->text().simplified();
  QByteArray bytes;
  if (command.startsWith(QStringLiteral("AT+"), Qt::CaseInsensitive)) {
    bytes = buildAtPacketFromText(command);
  } else {
    static const QRegularExpression hexFrame(QStringLiteral("^(?:[0-9A-Fa-f]{2}\\s*)+$"));
    if (hexFrame.match(command).hasMatch()) bytes = QByteArray::fromHex(command.toLatin1());
  }
  if (bytes.isEmpty()) {
    tunnelCommandStatus_->setText(QStringLiteral("请输入 AT 指令（例如 AT+LED 1）或完整十六进制字节。"));
    return;
  }

  if (all && QMessageBox::question(this, tr("确认群发"), tr("忽略选择，向全部在线设备（%1 台）发送 %2？")
      .arg(targets.size()).arg(command), QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) return;
  if (tunnelMeasuring_ || !tunnelPendingCommandRows_.isEmpty()) return;
  commandRows_->clear();
  const auto batch = ++tunnelCommandBatch_;
  tunnelPendingCommandRows_.clear();
  tunnelCommandResults_.clear();
  QSet<QString> dispatched;
  const QString payload = QString::fromLatin1(bytes.toBase64());
  for (auto it = targets.cbegin(); it != targets.cend(); ++it) {
    const auto key = it.value();
    const auto ip = it.key();
    const int index = tunnelCommandResults_.size();
    QString reason;
    if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState || ip.isEmpty() || !lastSensors_.contains(ip))
      reason = QStringLiteral("离线");
    else if (!controlTargetValid(ip, key))
      reason = QStringLiteral("身份已变更或冲突");
    else if (tunnelUuidUpdates_.contains(ip) || tunnelOtaBusy(key)) reason = QStringLiteral("UUID 写入或 OTA 忙");
    else if (dispatched.contains(ip)) reason = QStringLiteral("重复目标");
    const QString label = QStringLiteral("%1 (%2)：").arg(key, ip);
    if (!reason.isEmpty()) {
      tunnelCommandResults_ << label + QStringLiteral("跳过 · ") + reason;
      continue;
    }
    dispatched.insert(ip);
    const QString id = QStringLiteral("tunnel-command-%1-%2").arg(batch).arg(index);
    const QJsonObject request{{"kind", "request"}, {"id", id}, {"action", "send_raw"},
      {"params", QJsonObject{{"channel", "sensors"}, {"ip", ip}, {"exact_ip", true}, {"payload", payload}}}};
    // sendJson silently drops identical requests within its 700 ms debounce window.
    const auto last = recentRequestMsByKey_.value(requestDebounceKey(request), 0);
    if (last && QDateTime::currentMSecsSinceEpoch() - last < 700) {
      tunnelCommandResults_ << label + QStringLiteral("跳过 · 短时间内的重复请求");
      continue;
    }
    tunnelCommandResults_ << label + QStringLiteral("等待发送回执");
    tunnelPendingCommandRows_.insert(id, TunnelCommandTarget{index, ip, label});
    sendJson(request);
  }
  updateCommandProgress();
  commandProgress_->show();
  commandProgress_->raise();
  if (!tunnelPendingCommandRows_.isEmpty()) QTimer::singleShot(10000, this, [this, batch] {
    if (batch != tunnelCommandBatch_ || tunnelPendingCommandRows_.isEmpty()) return;
    for (const auto& target : tunnelPendingCommandRows_)
      tunnelCommandResults_[target.row] = target.label + QStringLiteral("回执超时（发送结果未知）");
    tunnelPendingCommandRows_.clear();
    updateCommandProgress();
  });
}

void AppWindow::sendTunnelExactAt(const QString& ip, const QByteArray& command, const QString& requestId)
{
  QByteArray frame(19, '\0');
  frame.replace(0, 3, "AT+");
  frame.replace(4, command.size(), command);
  frame.replace(16, 3, "EAT");
  sendJson(QJsonObject{{"kind", "request"}, {"id", requestId}, {"action", "send_raw"},
    {"params", QJsonObject{{"channel", "sensors"}, {"ip", ip}, {"exact_ip", true},
        {"payload", QString::fromLatin1(frame.toBase64())}}}});
}

void AppWindow::requestTunnelUuidUpdate(const QString& ip, const QString& value)
{
  if (tunnelMeasuring_ || !sock_ || sock_->state() != QAbstractSocket::ConnectedState ||
      !lastSensors_.contains(ip) || tunnelUuidUpdates_.contains(ip)) return;
  const QString before = tunnelKeyForIp(ip);
  if (tunnelOtaBusy(before)) return;
  const QString uuid = value.trimmed().toUpper();
  if (uuid == before) return;
  if (tunnelRoleFromUuid(uuid) == TunnelRole::Unknown) {
    tunnelStatus_->setText(QStringLiteral("UUID 格式示例：DSS-UWB-D-000001 或 DSS-UWB-B-000100。"));
    return;
  }
  const QString shortAddress = uuid.right(4);
  for (const QString& peer : lastSensors_) {
    if (peer == ip) continue;
    const QString peerSuffix = normalizeUuid6(ip_uuid_suffix_.value(peer));
    if (tunnelKeyForIp(peer) == uuid || (peerSuffix.size() == 6 && peerSuffix.right(4) == shortAddress)) {
      tunnelStatus_->setText(QStringLiteral("%1 与 %2 的 UUID 或 UWB 短地址冲突，请选择其他编号。").arg(uuid, peer));
      return;
    }
  }
  for (auto pending = tunnelUuidUpdates_.cbegin(); pending != tunnelUuidUpdates_.cend(); ++pending) {
    if (pending->requested.right(4) == shortAddress) {
      tunnelStatus_->setText(QStringLiteral("该 UWB 短地址正在写入 %1，请选择其他编号。").arg(pending.key()));
      return;
    }
  }
  const QString id = QStringLiteral("tunnel-set-uuid-%1").arg(++tunnelUuidRequestSerial_);
  tunnelUuidUpdates_.insert(ip, {before, uuid, id, QDateTime::currentMSecsSinceEpoch() + 10000, 0,
      before != ip && !tunnelDuplicateUuidKeys_.contains(before)});
  tunnelUuidMessages_.remove(ip);
  tunnelStatus_->setText(QStringLiteral("正在向 %1 写入 UUID %2").arg(ip, uuid));
  sendJson(QJsonObject{{"kind", "request"}, {"id", id}, {"action", "set_sensor_uuid"},
      {"params", QJsonObject{{"target", ip}, {"uuid", uuid}, {"exact_ip", true}}}});
  refreshTunnelDeviceRows(tunnelDeviceRows_, QDateTime::currentMSecsSinceEpoch());
}

void AppWindow::handleTunnelUuidResponse(const QJsonObject& response)
{
  const QString id = response.value(QStringLiteral("id")).toString();
  for (auto it = tunnelUuidUpdates_.begin(); it != tunnelUuidUpdates_.end(); ++it) {
    if (it->requestId != id) continue;
    const QString ip = it.key();
    if (response.value("status") == QStringLiteral("ok") &&
        response.value("result").toObject().value("successCount").toInt() == 1) {
      it->nextReadMs = QDateTime::currentMSecsSinceEpoch();
    } else {
      tunnelUuidUpdates_.erase(it);
      tunnelUuidMessages_[ip] = QStringLiteral("UUID 写入指令发送失败");
      tunnelStatus_->setText(QStringLiteral("%1 · %2").arg(ip, tunnelUuidMessages_.value(ip)));
    }
    return;
  }
}

void AppWindow::confirmTunnelUuid(const QString& ip, const QString& uuid)
{
  const auto it = tunnelUuidUpdates_.constFind(ip);
  if (it == tunnelUuidUpdates_.cend() || it->requested != uuid) return;
  const auto pending = *it;
  tunnelUuidUpdates_.remove(ip);
  bool uniqueBefore = pending.beforeUnique;
  for (const auto& peer : lastSensors_) {
    if (peer != ip && tunnelKeyForIp(peer) == pending.before) uniqueBefore = false;
  }
  const auto from = tunnelRoleFromUuid(pending.before);
  const auto to = tunnelRoleFromUuid(uuid);
  if (uniqueBefore && from == to && from != TunnelRole::Unknown &&
      tunnelDevices_.contains(pending.before) && !tunnelDevices_.contains(uuid)) {
    const auto device = tunnelDevices_.take(pending.before);
    tunnelDevices_.insert(uuid, device);
    tunnelFixes_.remove(pending.before);
    tunnelMeasureMessages_.remove(pending.before);
    if (tunnelTrackedRobots_.remove(pending.before)) tunnelTrackedRobots_.insert(uuid);
    for (auto deviceIt = tunnelDevices_.begin(); deviceIt != tunnelDevices_.end(); ++deviceIt) {
      std::replace(deviceIt->references.begin(), deviceIt->references.end(), pending.before, uuid);
    }
    saveTunnelDevices();
  }
  tunnelUuidMessages_[ip] = QStringLiteral("设备已回读 %1").arg(uuid);
  tunnelStatus_->setText(QStringLiteral("%1 · %2").arg(ip, tunnelUuidMessages_.value(ip)));
  QTimer::singleShot(0, this, &AppWindow::refreshTunnelDevices);
}

void AppWindow::refreshRobotImu()
{
  const auto now = QDateTime::currentMSecsSinceEpoch();
  QStringList cards;
  const bool live = sock_->state() == QAbstractSocket::ConnectedState;
  if (!live) robotImu_.clear();
  bool refreshMap=false;
  for(auto it=navigation_.begin();it!=navigation_.end();++it) {
    const auto ip=tunnelOnlineIps_.value(it.key());
    if(!live || ip.isEmpty() || tunnelConflictingKeys_.contains(it.key()) || tunnelOtaBusy(it.key()) ||
       !lastSensors_.contains(ip) || !projectAllows(ip)) it->interrupt(tr("设备不可用"));
    it->tick(now);
    refreshMap |= it->active();
  }
  if(refreshMap && !uwbView_->isHistoryDisplayed()) renderTunnelMap();
  for (int row = 0; row < tunnelDeviceRows_.size(); ++row) {
    auto* actions = tunnelDevicesTable_->cellWidget(row,5);
    auto* label = actions ? actions->findChild<QLabel*>("imuSample") : nullptr;
    if (!label) continue;
    const auto ip = tunnelDeviceRows_.at(row);
    const auto key = uuidForRow(tunnelDevicesTable_,row);
    const bool online = live && lastSensors_.contains(ip) && tunnelOnlineIps_.value(key)==ip && tunnelKeyForIp(ip)==key;
    const bool available = online && !tunnelConflictingKeys_.contains(key) && !tunnelOtaBusy(key) && !tunnelUuidUpdates_.contains(ip);
    auto* controls = actions->findChild<QWidget*>("imuControls");
    if (!online) {
      controls->setEnabled(false);
      label->setText(tr("IMU · 离线或身份冲突"));
      continue;
    }
    auto& state = robotImu_[key];
    if (state.deadline && now >= state.deadline) {
      state.deadline = 0;
      state.error = tr("应答超时");
      state.hz = -1;
    }
    controls->setEnabled(available && !state.deadline);
    const auto session=navigation_.constFind(key);
    const bool locked=session!=navigation_.cend() && session->active();
    auto* rate=controls->findChild<QSpinBox*>();
    rate->setEnabled(!locked);
    if(!rate->hasFocus() && rate->value()!=state.selectedHz) rate->setValue(state.selectedHz);
    controls->findChild<QPushButton*>("imuApply")->setEnabled(!locked);
    QString status = state.hz > 0 ? tr("%1 Hz").arg(state.hz) : state.hz == 0 ? tr("已停止") : tr("频率未确认");
    if (state.deadline) status = tr("等待应答");
    if (!state.error.isEmpty()) status += " · " + state.error;
    QString text = "IMU · " + status;
    if (!state.received) text += tr("\n暂无数据");
    else {
      const auto& sample = state.sample;
      const auto axes = [&](const char* x,const char* y,const char* z,double scale,int digits) {
        return QStringLiteral("%1 / %2 / %3").arg(sample[x].toInt()/scale,0,'f',digits)
            .arg(sample[y].toInt()/scale,0,'f',digits).arg(sample[z].toInt()/scale,0,'f',digits);
      };
      if (now-state.received > 1500) text += tr(" · 数据过期");
      text += tr("\n加速度 XYZ (g)  %1\n角速度 XYZ (°/s)  %2\n%3 °C · %4")
          .arg(axes("ax","ay","az",4096.,3),axes("gx","gy","gz",32.8,1))
          .arg(sample["temp"].toInt()/100.,0,'f',2)
          .arg(QDateTime::fromMSecsSinceEpoch(state.received).toString("HH:mm:ss.zzz"));
    }
    label->setText(text);
    const auto fix = tunnelFixes_.value(key);
    QString coords = fix.updatedMs ? tr("X %1  Y %2").arg(fix.position.x(),0,'f',2).arg(fix.position.y(),0,'f',2) : tr("X —  Y —（未定位）");
    coords += tr("  Z %1 m").arg(tunnelDevices_.value(key).height,0,'f',2);
    if (fix.updatedMs && now-fix.updatedMs > positionLifetimeMs) coords += tr(" · 位置过期");
    auto nav=navigation_.constFind(key);
    if(nav!=navigation_.cend() && nav->active()) {
      coords=tr("X %1  Y %2 m").arg(nav->displayed().x(),0,'f',2).arg(nav->displayed().y(),0,'f',2);
      if(nav->stage==RobotNavigation::Running && nav->fresh(now)) coords+=tr(" · 航向 %1°").arg(nav->heading(),0,'f',1);
      coords+='\n'+nav->status(now);
    }
    if(imuDebug_ && (nav==navigation_.cend() || !nav->active())) coords=tr("DEBUG · 尚无 IMU 定位");
    cards << key + '\n' + coords + '\n' + text;
  }
  const bool show = !cards.isEmpty() && !uwbView_->isHistoryDisplayed();
  if (show) imuOverlay_->setText(cards.join("\n\n"));
  imuOverlay_->setVisible(show);
}

void AppWindow::refreshTunnelDevices()
{
  const auto previousIps = tunnelOnlineIps_;
  tunnelOnlineIps_.clear();
  tunnelKeysByIp_.clear();
  tunnelDuplicateUuidKeys_.clear();
  tunnelConflictingKeys_.clear();
  bool migratedSettings = false;
  QHash<QString, int> identities;
  QHash<QString, int> shortAddresses;
  if (sock_ && sock_->state() == QAbstractSocket::ConnectedState) {
    for (const auto& ip : lastSensors_) {
      if (ip.isEmpty() || tunnelKeysByIp_.contains(ip)) continue;
      const QString key = tunnelKeyForIp(ip);
      tunnelKeysByIp_.insert(ip, key);
      ++identities[key];
      const QString suffix = normalizeUuid6(ip_uuid_suffix_.value(ip));
      if (suffix.size() == 6) ++shortAddresses[suffix.right(4)];
    }
    for (auto it = tunnelKeysByIp_.cbegin(); it != tunnelKeysByIp_.cend(); ++it) {
      const auto& ip = it.key();
      const auto& key = it.value();
      const QString suffix = normalizeUuid6(ip_uuid_suffix_.value(ip));
      if (identities.value(key) > 1) {
        tunnelConflictingKeys_.insert(key);
        tunnelDuplicateUuidKeys_.insert(key);
      }
      if (suffix.size() == 6 && shortAddresses.value(suffix.right(4)) > 1) tunnelConflictingKeys_.insert(key);
      if (!projectAllows(ip)) continue;
      if (identities.value(key) == 1) tunnelOnlineIps_.insert(key, ip);
      const auto detected = tunnelRoleFromUuid(key);
      if (detected == TunnelRole::Unknown) continue;
      if (!tunnelDevices_.contains(key)) {
        const auto legacy = tunnelDevices_.value(suffix);
        if (!tunnelConflictingKeys_.contains(key) && detected == TunnelRole::AdvancingAnchor &&
            (legacy.role == TunnelRole::InitialAnchor || legacy.role == TunnelRole::AdvancingAnchor)) {
          tunnelDevices_.insert(key, legacy);
          tunnelDevices_.remove(suffix);
          for (auto it = tunnelDevices_.begin(); it != tunnelDevices_.end(); ++it) {
            for (QString& reference : it->references) if (reference == suffix) reference = key;
          }
          migratedSettings = true;
        } else {
          tunnelDevices_[key].role = detected;
        }
      }
    }
  }
  for (const auto& key : robotImu_.keys()) {
    if (!tunnelOnlineIps_.contains(key) || previousIps.value(key) != tunnelOnlineIps_.value(key)) robotImu_.remove(key);
  }
  if (migratedSettings) saveTunnelDevices();
  auto visibleIps = tunnelKeysByIp_.keys();
  visibleIps.removeIf([this](const QString& ip){return !projectAllows(ip);});
  std::stable_sort(visibleIps.begin(), visibleIps.end(), [this](const QString& a, const QString& b) {
    const auto keyA = tunnelKeysByIp_.value(a);
    const auto keyB = tunnelKeysByIp_.value(b);
    const auto roleA = tunnelDevices_.value(keyA).role;
    const auto roleB = tunnelDevices_.value(keyB).role;
    return roleA == roleB ? keyA < keyB : roleA < roleB;
  });
  const QString waitingForDevice = QStringLiteral("等待设备连接");
  if (visibleIps.isEmpty() && !tunnelMeasuring_) tunnelStatus_->setText(waitingForDevice);
  else if (tunnelStatus_->text() == waitingForDevice) tunnelStatus_->clear();
  QMap<QString, QString> devices = tunnelOnlineIps_;
  for (const auto& uuid : tunnelOtaPhases_.keys()) {
    if (!devices.contains(uuid)) devices.insert(uuid, {});
  }

  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  for (const QString& ip : tunnelUuidUpdates_.keys()) {
    auto pending = tunnelUuidUpdates_.find(ip);
    if (now >= pending->deadlineMs) {
      tunnelUuidUpdates_.erase(pending);
      tunnelUuidMessages_[ip] = QStringLiteral("UUID 回读超时，请核对设备连接后重试");
      tunnelStatus_->setText(QStringLiteral("%1 · %2").arg(ip, tunnelUuidMessages_.value(ip)));
    } else if (pending->nextReadMs && now >= pending->nextReadMs && tunnelKeysByIp_.contains(ip)) {
      pending->nextReadMs = now + 1000;
      sendTunnelExactAt(ip, QByteArrayLiteral("UUID"), QStringLiteral("tunnel-read-uuid"));
    }
  }
  refreshTunnelDeviceRows(visibleIps, now);
  for (const auto& uuid : tunnelOtaWatchUntil_.keys()) {
    const auto phase = tunnelOtaPhases_.value(uuid);
    if (phase == QStringLiteral("uploading") && now >= tunnelOtaWatchUntil_.value(uuid)) {
      tunnelOtaPhases_[uuid] = QStringLiteral("failed");
      tunnelOtaMessages_[uuid] = QStringLiteral("等待上传反馈超时，可在 OTA 进度窗重试");
      tunnelOtaWatchUntil_.remove(uuid);
      if (otaDlg_) otaDlg_->setStatus(uploadIdentities_.key(uuid), tunnelOtaMessages_.value(uuid));
      for (auto entry = tunnelOtaUuidsByIp_.cbegin(); entry != tunnelOtaUuidsByIp_.cend(); ++entry) {
        if (entry.value() == uuid) otaActiveBatchTargets_.removeAll(entry.key());
      }
      if (!otaPendingBatchTargets_.isEmpty()) startNextOtaUploadBatch();
      continue;
    }
    if (phase != QStringLiteral("flashing")) continue;
    const QString ip = tunnelConflictingKeys_.contains(uuid) ? QString() : devices.value(uuid);
    if (ip.isEmpty()) tunnelOtaWasOffline_.insert(uuid);
    if (!ip.isEmpty() && tunnelOtaWasOffline_.remove(uuid)) {
      tunnelOtaPhases_[uuid] = QStringLiteral("version_check");
      tunnelOtaMessages_[uuid] = QStringLiteral("已重连，查询版本中");
      tunnelOtaWatchUntil_[uuid] = now + 10000;
      tunnelOtaUuidsByIp_[ip] = uuid;
      sendStructuredSensorAtCommandRequest(QStringLiteral("AT+OTA"), QStringLiteral("0"),
          {ip}, false, QStringLiteral("tunnel-ota-reconnected"));
    }
    if (now >= tunnelOtaWatchUntil_.value(uuid) && tunnelOtaPhases_.value(uuid) == QStringLiteral("flashing")) {
      tunnelOtaPhases_[uuid] = QStringLiteral("unknown");
      tunnelOtaMessages_[uuid] = QStringLiteral("等待重连超时，需核对设备版本");
      tunnelOtaWatchUntil_.remove(uuid);
    }
  }
  for (const auto& uuid : tunnelOtaWatchUntil_.keys()) {
    if (tunnelOtaPhases_.value(uuid) == QStringLiteral("version_check") &&
        now >= tunnelOtaWatchUntil_.value(uuid)) {
      tunnelOtaPhases_[uuid] = QStringLiteral("unknown");
      tunnelOtaMessages_[uuid] = QStringLiteral("已重连，版本待核对");
      tunnelOtaWatchUntil_.remove(uuid);
    }
  }

  QHash<QString, QString> selectedIdentities;
  for (const auto& row : tunnelOtaTable_->selectionModel()->selectedRows()) {
    if (const auto* item = tunnelOtaTable_->item(row.row(), 0))
      selectedIdentities.insert(item->data(deviceIpRole).toString(), item->data(Qt::UserRole).toString());
  }
  QList<QPair<QString, QString>> controlRows;
  for (auto it = tunnelKeysByIp_.cbegin(); it != tunnelKeysByIp_.cend(); ++it) if(projectAllows(it.key())) controlRows.append({it.value(), it.key()});
  for (int row = 0; row < flashRows_->rowCount(); ++row) {
    const auto key = flashRows_->item(row, 0)->text();
    flashRows_->item(row, 2)->setText(tunnelOtaMessages_.value(key));
  }
  std::sort(controlRows.begin(), controlRows.end());
  tunnelOtaTable_->setUpdatesEnabled(false);
  tunnelOtaTable_->setRowCount(controlRows.size());
  for (int row = 0; row < controlRows.size(); ++row) {
    const auto& [uuid, ip] = controlRows.at(row);
    const QString online = ip.isEmpty() ? QStringLiteral("离线") : QStringLiteral("在线");
    const QString state = tunnelDuplicateUuidKeys_.contains(uuid) ? QStringLiteral("UUID 重复")
        : tunnelConflictingKeys_.contains(uuid) ? QStringLiteral("UWB 短地址重复") : online;
    const QStringList cells{uuid, ip, state, tunnelVersions_.value(uuid), tunnelOtaMessages_.value(uuid)};
    for (int column = 0; column < cells.size(); ++column) {
      auto* item = tunnelOtaTable_->item(row, column);
      if (!item) {
        item = new QTableWidgetItem;
        tunnelOtaTable_->setItem(row, column, item);
      }
      item->setText(cells.at(column));
      item->setData(Qt::UserRole, uuid);
      item->setData(deviceIpRole, ip);
    }
    tunnelOtaTable_->selectionModel()->select(tunnelOtaTable_->model()->index(row, 0),
        (!ip.isEmpty() && selectedIdentities.value(ip) == uuid ? QItemSelectionModel::Select : QItemSelectionModel::Deselect) |
            QItemSelectionModel::Rows);
  }
  tunnelOtaTable_->setUpdatesEnabled(true);
  refreshControlFilter();
}

void AppWindow::refreshControlFilter()
{
  if (!tunnelOtaTable_->updatesEnabled()) return;
  const auto term = controlSearch_->text().trimmed();
  for (int r = 0; r < tunnelOtaTable_->rowCount(); ++r) {
    const auto* item = tunnelOtaTable_->item(r, 0);
    if (!item) continue;
    const auto text = item->text() + " " + item->data(deviceIpRole).toString();
    tunnelOtaTable_->setRowHidden(r, !text.contains(term, Qt::CaseInsensitive));
  }
  controlCount_->setText(tr("在线设备 %1 台  ·  已选 %2 台（含筛选隐藏项）  ·  点击行可多选")
      .arg(tunnelOtaTable_->rowCount()).arg(tunnelOtaTable_->selectionModel()->selectedRows().size()));
}

void AppWindow::renderTunnelMap(bool fit)
{
  tunnelPlot_->clearPlottables();
  tunnelPlot_->clearItems();
  const auto makePoints = [this](const QString& title, const QColor& color, QCPScatterStyle::ScatterShape shape) {
    auto* graph = tunnelPlot_->addGraph();
    graph->setName(title);
    graph->setPen(QPen(color));
    graph->setLineStyle(QCPGraph::lsNone);
    graph->setScatterStyle(QCPScatterStyle(shape, color, color, 10));
    return graph;
  };
  auto* anchors = makePoints(QStringLiteral("参考基站"), QColor("#167d75"), QCPScatterStyle::ssSquare);
  auto* candidates = makePoints(QStringLiteral("待确认基站"), QColor("#b86d12"), QCPScatterStyle::ssDiamond);
  auto* robots = makePoints(QStringLiteral("机器狗"), QColor("#2563ba"), QCPScatterStyle::ssDisc);
  auto* stale = makePoints(QStringLiteral("位置过期"), QColor("#7a8493"), QCPScatterStyle::ssCross);
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  const auto request = tunnelMapPage_->property("fusionFlashUuid").toString();
  if (!request.isEmpty()) {
    showFusionLocalMap();
    tunnelMapPage_->setProperty("fusionFlashUuid", QVariant());
    tunnelMapPage_->setProperty("flashTarget", request);
    auto* pulse = tunnelMapPage_->findChild<QTimer*>(QStringLiteral("fusionMapPulse"));
    if (!pulse) {
      pulse = new QTimer(tunnelMapPage_);
      pulse->setObjectName(QStringLiteral("fusionMapPulse"));
      connect(pulse, &QTimer::timeout, this, [this, pulse] {
        const int ticks = tunnelMapPage_->property("flashTicks").toInt() - 1;
        tunnelMapPage_->setProperty("flashTicks", ticks);
        if (ticks <= 0) pulse->stop();
        renderTunnelMap();
      });
    }
    tunnelMapPage_->setProperty("flashTicks", 11);
    pulse->start(300);
  }
  const QString flash = tunnelMapPage_->property("flashTicks").toInt() % 2
      ? tunnelMapPage_->property("flashTarget").toString() : QString();
  const auto addPoint = [this, flash, request](QCPGraph* graph, const QPointF& position, const QString& label) {
    if (request==label && tunnelMapFitted_ && (!tunnelPlot_->xAxis->range().contains(position.x()) ||
        !tunnelPlot_->yAxis->range().contains(position.y()))) {
      tunnelPlot_->xAxis->setRange(position.x(),tunnelPlot_->xAxis->range().size(),Qt::AlignCenter);
      tunnelPlot_->yAxis->setRange(position.y(),tunnelPlot_->yAxis->range().size(),Qt::AlignCenter);
    }
    graph->addData(position.x(), position.y());
    if (!flash.isEmpty() && label == flash) {
      auto* halo = tunnelPlot_->addGraph();
      halo->removeFromLegend();
      halo->setLineStyle(QCPGraph::lsNone);
      halo->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCircle, QPen(QColor("#e54818"), 3), QBrush(Qt::NoBrush), 24));
      halo->addData(position.x(), position.y());
    }
    auto* annotation = new QCPItemText(tunnelPlot_);
    annotation->position->setType(QCPItemPosition::ptPlotCoords);
    annotation->position->setCoords(position);
    annotation->setPositionAlignment(Qt::AlignLeft | Qt::AlignBottom);
    annotation->setPadding(QMargins(8, 0, 0, 4));
    annotation->setText(label);
    annotation->setColor(graph->pen().color());
  };
  int points = 0;
  for (auto it = tunnelDevices_.cbegin(); it != tunnelDevices_.cend(); ++it) {
    const QString label = it.key();
    if(it->role==TunnelRole::Robot) {
      const auto nav=navigation_.constFind(label);
      if(nav!=navigation_.cend() && nav->active() && !tunnelConflictingKeys_.contains(label)) {
        const auto& samples=nav->debug?nav->comparison:nav->track;
        const auto pos=nav->displayed();
        const QColor color(nav->debug?"#d97706":"#138466");
        auto* path=new QCPCurve(tunnelPlot_->xAxis,tunnelPlot_->yAxis);
        path->removeFromLegend(); path->setPen(QPen(color,2));
        int index=0;
        for(const auto& point:samples) path->addData(index++,point.x(),point.y());
        addPoint(nav->fresh(now)?robots:stale,pos,label);
        if(nav->fresh(now) && nav->stage==RobotNavigation::Running) {
          auto* arrow=new QCPItemLine(tunnelPlot_);
          arrow->setHead(QCPLineEnding::esSpikeArrow); arrow->setPen(QPen(color,2));
          const auto angle=qDegreesToRadians(nav->heading());
          arrow->start->setCoords(pos);
          arrow->end->setCoords(pos+QPointF(std::cos(angle),std::sin(angle))*(.045*tunnelPlot_->xAxis->range().size()));
        }
        ++points; continue;
      }
      if(imuDebug_) continue;
    }
    if (it->confirmed) {
      addPoint(anchors, it->position, label);
      ++points;
      continue;
    }
    const auto fix = tunnelFixes_.constFind(it.key());
    if (fix == tunnelFixes_.cend()) continue;
    if (it->role == TunnelRole::Robot && fix->history.size() > 1) {
      auto* path = new QCPCurve(tunnelPlot_->xAxis, tunnelPlot_->yAxis);
      path->removeFromLegend();
      path->setPen(QPen(QColor("#9bbbea"), 2));
      QVector<double> time, x, y;
      for (const auto& point : fix->history) {
        time << time.size();
        x << point.x();
        y << point.y();
      }
      path->setData(time, x, y, true);
    }
    auto* graph = it->role == TunnelRole::AdvancingAnchor ? candidates
        : now - fix->updatedMs > positionLifetimeMs ? stale : robots;
    addPoint(graph, fix->position, label);
    ++points;
  }
  if ((fit || !tunnelMapFitted_) && points > 0) {
    tunnelPlot_->rescaleAxes();
    if (tunnelPlot_->xAxis->range().size() < 2) tunnelPlot_->xAxis->setRange(tunnelPlot_->xAxis->range().center(), 2, Qt::AlignCenter);
    if (tunnelPlot_->yAxis->range().size() < 2) tunnelPlot_->yAxis->setRange(tunnelPlot_->yAxis->range().center(), 2, Qt::AlignCenter);
    tunnelPlot_->xAxis->scaleRange(1.25);
    tunnelPlot_->yAxis->scaleRange(1.25);
    tunnelMapFitted_ = true;
  }
  tunnelPlot_->replot();
  syncFusionMap();
}

bool AppWindow::tunnelOtaBusy(const QString& uuid) const
{
  const auto phase = tunnelOtaPhases_.value(uuid);
  return phase == QStringLiteral("uploading") || phase == QStringLiteral("staged") ||
      phase == QStringLiteral("flashing") || phase == QStringLiteral("version_check") ||
      phase == QStringLiteral("unknown");
}

void AppWindow::setTunnelOtaState(const QString& ip, const QString& state, const QString& message)
{
  QString uuid = tunnelOtaUuidsByIp_.value(ip);
  if (state == QStringLiteral("uploading") || state == QStringLiteral("flashing")) {
    uuid = tunnelKeyForIp(ip);
    if (!uuid.isEmpty()) tunnelOtaUuidsByIp_[ip] = uuid;
  }
  if (uuid.isEmpty()) return;
  if (!state.isEmpty()) tunnelOtaPhases_[uuid] = state;
  tunnelOtaMessages_[uuid] = message;
  if (state == QStringLiteral("flashing")) {
    tunnelVersions_.remove(uuid);
    tunnelOtaWasOffline_.remove(uuid);
    tunnelOtaWatchUntil_[uuid] = QDateTime::currentMSecsSinceEpoch() + 90000;
  } else if (state == QStringLiteral("uploading")) {
    tunnelOtaWatchUntil_[uuid] = QDateTime::currentMSecsSinceEpoch() + 45000;
  } else if (state == QStringLiteral("staged") || state == QStringLiteral("failed")) {
    tunnelOtaWatchUntil_.remove(uuid);
  }
  if (!message.isEmpty() && tunnelOtaStatus_) tunnelOtaStatus_->setText(QStringLiteral("%1 · %2").arg(uuid, message));
}

void AppWindow::updateTunnelVersion(const QString& ip, const QString& version)
{
  const QString uuid = tunnelKeyForIp(ip);
  if (uuid.isEmpty() || version.isEmpty()) return;
  tunnelVersions_[uuid] = version;
  const QString phase = tunnelOtaPhases_.value(uuid);
  if (phase == QStringLiteral("version_check") || phase == QStringLiteral("unknown")) {
    tunnelOtaPhases_[uuid] = QStringLiteral("checked");
    tunnelOtaMessages_[uuid] = QStringLiteral("设备报告版本 %1，请与目标版本核对").arg(version);
    tunnelOtaWatchUntil_.remove(uuid);
  }
}

#include "FastRound.inc"

void AppWindow::runTunnelRound()
{
  if(fastScheduled_){fastScheduled_=false;tunnelTrackingTimer_->setInterval(trackingInterval(workSettings()));}
  if (!tunnelTrackingTimer_->isActive() || tunnelMeasuring_ || uwbAutoSessionActive_ ||
      calibrationSessionActive_ || !tunnelUuidUpdates_.isEmpty()) return;
  auto robots = tunnelTrackedRobots_.values();
  robots.erase(std::remove_if(robots.begin(), robots.end(), [this](const QString& uuid) {
    return tunnelDevices_.value(uuid).role != TunnelRole::Robot || tunnelOtaBusy(uuid) ||
        tunnelConflictingKeys_.contains(uuid) || !tunnelOnlineIps_.contains(uuid);
  }), robots.end());
  if (robots.isEmpty()) return;
  robots.sort();
  tunnelRobotIndex_ %= robots.size();
  measureTunnelTarget(robots.at(tunnelRobotIndex_++), false);
}

void AppWindow::measureTunnelTarget(const QString& uuid, bool advancing, const QString& partner)
{
  if (tunnelMeasuring_ || uwbAutoSessionActive_ || calibrationSessionActive_ ||
      singleUwbMeasureWait_.active || !tunnelUuidUpdates_.isEmpty()) return;
  // Snapshot settings once per run, including all three advancing rounds.
  QSettings fusion(workSettings(),QSettings::IniFormat);
  const auto positive = [&fusion](const QString& key, double fallback) {
    const double value = fusion.value(key, fallback).toDouble();
    return std::isfinite(value) && value > 0 ? value : fallback;
  };
  const double maximumResidualMeters = positive(QStringLiteral("Fusion/residual"), 0.5);
  const double maximumRepeatErrorMeters = positive(QStringLiteral("Fusion/repeat"), 0.75);
  const double width = advancing ? positive(QStringLiteral("Fusion/width"), 0) : 0;
  int widthRounds = 0;
  const bool pairOnly = !partner.isEmpty();
  QElapsedTimer elapsed;elapsed.start();
  const int period=trackingInterval(workSettings());
  bool fastUsed=false;
  const bool realtime = !advancing && !pairOnly && tunnelTrackedRobots_.contains(uuid);
  auto* status = pairOnly ? tunnelCommandStatus_ : tunnelStatus_;
  const auto showStatus = [this, status, uuid, pairOnly](const QString& text) {
    status->setText(text);
    if (!pairOnly) tunnelMeasureMessages_[uuid] = text;
  };
  if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState) {
    showStatus(QStringLiteral("上位机后端未连接。"));
    return;
  }
  const QString targetIp = tunnelOnlineIps_.value(uuid);
  const QString targetAddr = normalizeUuid6(ip_uuid_suffix_.value(targetIp));
  const auto target = tunnelDevices_.value(uuid);
  const bool robot = !advancing && !pairOnly;
  const bool allAnchors = robot && target.trackingStrategy == TunnelTrackingStrategy::AllAnchors;
  if (targetAddr.size() != 6 || targetIp.isEmpty() || !lastSensors_.contains(targetIp) || !projectAllows(targetIp) ||
      tunnelOtaBusy(uuid) || tunnelConflictingKeys_.contains(uuid) ||
      (!pairOnly && target.role != (advancing ? TunnelRole::AdvancingAnchor : TunnelRole::Robot)) ||
      (advancing && target.confirmed)) {
    showStatus(QStringLiteral("设备离线、升级中或缺少可用的测距地址。"));
    return;
  }
  QVector<UwbDeviceEntry> devices{{targetIp, targetAddr}};
  QHash<QString, QString> keysByIp{{targetIp, uuid}};
  if (pairOnly) {
    const QString ip = tunnelOnlineIps_.value(partner);
    const QString address = normalizeUuid6(ip_uuid_suffix_.value(ip));
    if (address.size() == 6 && lastSensors_.contains(ip) && projectAllows(ip) && !tunnelOtaBusy(partner)) {
      devices.push_back({ip, address});
    }
  } else {
    const auto fix = tunnelFixes_.value(uuid);
    QVector<UwbDeviceEntry> online;
    for (auto it = tunnelOnlineIps_.cbegin(); it != tunnelOnlineIps_.cend(); ++it) {
      if (it.key() == uuid || !tunnelDevices_.value(it.key()).confirmed || tunnelOtaBusy(it.key()) ||
          tunnelConflictingKeys_.contains(it.key()) || !lastSensors_.contains(it.value()) || !projectAllows(it.value())) continue;
      const QString shortId = normalizeUuid6(ip_uuid_suffix_.value(it.value()));
      if (shortId.size() != 6) continue;
      online.push_back({it.value(), shortId});
      keysByIp.insert(it.value(), it.key());
    }
    const auto pointFor = [this, &keysByIp](const UwbDeviceEntry& device) {
      return tunnelDevices_.value(keysByIp.value(device.ip)).position;
    };
    std::stable_sort(online.begin(), online.end(), [advancing, &pointFor, &fix](const auto& a, const auto& b) {
      const auto pa = pointFor(a);
      const auto pb = pointFor(b);
      if (advancing || fix.updatedMs == 0) return advancing ? pa.x() > pb.x() : pa.x() < pb.x();
      const auto distance = [&fix](const QPointF& position) {
        const auto delta = position - fix.position;
        return QPointF::dotProduct(delta, delta);
      };
      return distance(pa) < distance(pb);
    });

    // Prefer nearby anchors and include a wider triangle if the closest group is nearly collinear.
    if (!allAnchors && online.size() > quickAnchorCount) {
      const auto reference = pointFor(online.at(0));
      const auto area = [reference, &online, &pointFor](int index) {
        double largest = 0;
        const auto p = pointFor(online.at(index)) - reference;
        // Score only triangles that survive replacement of the fourth reference.
        for (int i = 1; i < std::min(index, quickAnchorCount - 1); ++i) {
          const auto q = pointFor(online.at(i)) - reference;
          largest = std::max(largest, std::abs(p.x() * q.y() - p.y() * q.x()));
        }
        return largest;
      };
      if (std::max(area(2), area(3)) < 1.0) {
        int best = 3;
        const int geometryCandidates = std::min<int>(8, online.size());
        for (int i = quickAnchorCount; i < geometryCandidates; ++i) {
          if (area(i) > area(best)) best = i;
        }
        if (best != 3) online.swapItemsAt(3, best);
      }
    }
    devices += allAnchors ? online : online.mid(0, quickAnchorCount);
  }
  if (devices.size() < (pairOnly ? 2 : 4)) {
    showStatus(pairOnly ? QStringLiteral("等待两台设备上线并退出 OTA。")
        : QStringLiteral("%1 缺少至少 3 个在线参考基站。").arg(uuid));
    return;
  }
  QHash<quint16, int> addresses;
  for (const auto& ip : lastSensors_) {
    bool valid = false;
    const auto address = normalizeUuid6(ip_uuid_suffix_.value(ip)).right(4).toUShort(&valid, 16);
    if (valid) ++addresses[address];
  }
  for (const auto& device : devices) {
    const auto address = device.uuid6.right(4).toUShort(nullptr, 16);
    if (addresses.value(address) != 1) {
      showStatus(QStringLiteral("参与定位的设备存在重复的 UWB 短地址，请核对在线设备 UUID。"));
      return;
    }
  }

  tunnelMeasuring_ = true;
  tunnelMeasuringKey_ = uuid;
  tunnelRangeStage_ = QStringLiteral("准备测距");
  for (auto* button : tunnelOtaButtons_) button->setEnabled(false);
  refreshTunnelDeviceRows(tunnelDeviceRows_, QDateTime::currentMSecsSinceEpoch());
  QVector<int> stations;
  for (int i = 1; i < devices.size(); ++i) stations << i;
  const auto schedule = buildAnchoredAutoUwbSchedule(0, stations, {}, 1);
  const int repetitions = advancing ? 3 : 1;
  QMap<int, QString> referenceByGroup;
  QHash<int, QString> ipByGroup;
  for (const auto& item : schedule) {
    const auto& ip = devices.at(item.targetIndex).ip;
    referenceByGroup.insert(item.group, pairOnly ? partner : keysByIp.value(ip));
    ipByGroup.insert(item.group, ip);
  }
  QVector<QPointF> positions;
  QStringList references;
  QString lastRoundDetails;
  QString summary;
  bool pairSucceeded = false;
  double worstResidual = 0;
  const auto rangingStart=QDateTime::currentMSecsSinceEpoch();
  for (int round = 0; round < repetitions; ++round) {
    const QString roundText = realtime
        ? QStringLiteral("%1 · %2").arg(uuid, !allAnchors ? QStringLiteral("四站快速定位") : QStringLiteral("全站扫描"))
        : QStringLiteral("%1 · 第 %2/%3 轮").arg(uuid).arg(round + 1).arg(repetitions);
    status->setText(roundText + QStringLiteral(" · 准备测距"));
    QMap<int, QString> states;
    const auto rangeFeedback = [&, this](int group, const QString& state) {
      const QString reference = referenceByGroup.value(group);
      const QString caption = QStringLiteral("测距 %1/%2").arg(group).arg(schedule.size());
      tunnelRangeStage_ = caption;
      const int row = tunnelDeviceRows_.indexOf(targetIp);
      if (row >= 0) {
        if (auto* cell = tunnelDevicesTable_->item(row, 2)) cell->setText(caption);
      }
      const QString current = QStringLiteral("%1 · %2 · %3").arg(caption, reference, state);
      states[group] = QStringLiteral("%1 %2").arg(reference, state);
      lastRoundDetails = states.values().join(QStringLiteral(" | "));
      status->setText(pairOnly ? roundText + QStringLiteral("\n") + current
                               : roundText + QStringLiteral(" · ") + caption + QStringLiteral("\n") + lastRoundDetails);
      if (!pairOnly) {
        tunnelMapRangeStatus_->setText(roundText + QStringLiteral("\n") + current);
        tunnelMapRangeStatus_->show();
      }
    };
    UwbSerialPairControl robotControl;
    robotControl.running = [this, &uuid, &targetIp, realtime] {
      return (!realtime || tunnelTrackedRobots_.contains(uuid)) && projectAllows(targetIp) && tunnelOnlineIps_.value(uuid) == targetIp &&
          lastSensors_.contains(targetIp) && sock_ && sock_->state() == QAbstractSocket::ConnectedState &&
          !tunnelConflictingKeys_.contains(uuid) && !tunnelOtaBusy(uuid) && !calibrationSessionActive_;
    };
    robotControl.stationAvailable = [this, &referenceByGroup, &ipByGroup](int group) {
      const auto reference = referenceByGroup.value(group);
      const auto ip = ipByGroup.value(group);
      return projectAllows(ip) && lastSensors_.contains(ip) && tunnelOnlineIps_.value(reference) == ip &&
          tunnelDevices_.value(reference).confirmed && !tunnelConflictingKeys_.contains(reference) &&
          !tunnelOtaBusy(reference);
    };
    UwbAutoRunReport report;
    fastUsed=realtime && fusion.value("Fusion/fast",false).toBool() && runFastRound(devices,schedule,robotControl,report,rangeFeedback);
    if(!fastUsed)runAutoUwbRanging(devices, 4, false, false, false, schedule, roundText, 4, &report, rangeFeedback,
                      robot ? &robotControl : nullptr);
    if (report.cancelled || !report.completed) {
      summary = QStringLiteral("测距中断");
      break;
    }
    if (robot && !robotControl.running()) {
      summary = (!realtime || tunnelTrackedRobots_.contains(uuid)) ? QStringLiteral("定位暂停 · 设备暂不可用")
                                                   : QStringLiteral("已停止实时定位");
      break;
    }
    if (pairOnly) {
      pairSucceeded = report.rangesByGroup.contains(1);
      summary = pairSucceeded
          ? QStringLiteral("%1 ↔ %2：%3 m").arg(uuid, partner).arg(report.rangesByGroup.value(1), 0, 'f', 3)
          : QStringLiteral("%1 ↔ %2：未收到有效距离").arg(uuid, partner);
      break;
    }
    QVector<RangeObservation> ranges;
    QStringList used;
for (const auto& pair : schedule) {
      if ((robot && !robotControl.stationAvailable(pair.group)) || !report.rangesByGroup.contains(pair.group)) continue;
const QString key = referenceByGroup.value(pair.group);
const auto info = tunnelDevices_.value(key);
const double distance = report.rangesByGroup.value(pair.group);
const double heightDifference = info.height - target.height;
if (!std::isfinite(distance) || distance <= std::abs(heightDifference)) continue;
ranges.push_back({info.position, heightDifference, distance});
used << key;
}
    QPointF position;
    double residual = 0;
    if (!solvePlanarPosition(ranges, position, residual)) {
      summary = QStringLiteral("有效参考站 %1 个，距离不足或几何条件不满足").arg(ranges.size());
      break;
    }
    if (residual > maximumResidualMeters) {
      summary = QStringLiteral("残差 %1 m，超过 %2 m 限值").arg(residual, 0, 'f', 2).arg(maximumResidualMeters);
      break;
    }
    if (width > 0 && constrainToWalls(ranges, width, position)) {
      residual = rangeResidual(ranges, position);
      if (!std::isfinite(residual) || residual > maximumResidualMeters) {
        summary = QStringLiteral("第 %1 轮：宽度约束后残差 %2 m 超限").arg(round + 1).arg(residual, 0, 'f', 2);
        break;
      }
      ++widthRounds;
    }
    positions << position;
    worstResidual = std::max(worstResidual, residual);
    for (const auto& anchor : used) if (!references.contains(anchor)) references << anchor;
  }
  bool positionAccepted = false;
  if (!pairOnly && positions.size() == repetitions) {
    QPointF mean;
    for (const auto& point : positions) mean += point;
    mean /= positions.size();
    const bool repeatsAgree = std::all_of(positions.cbegin(), positions.cend(), [mean, maximumRepeatErrorMeters](const QPointF& point) {
      return std::hypot(point.x() - mean.x(), point.y() - mean.y()) <= maximumRepeatErrorMeters;
    });
    if (repeatsAgree) {
      positionAccepted = true;
      auto& fix = tunnelFixes_[uuid];
      fix.position = mean;
      fix.residual = worstResidual;
      fix.references = references;
      fix.updatedMs = QDateTime::currentMSecsSinceEpoch();
      if (!advancing) {
        // No shared ranging clock: use this round's midpoint and replay later IMU events.
        auto nav=navigation_.find(uuid);
        if(nav!=navigation_.end() && nav->active() && rangingStart>=nav->started)
          nav->observe(mean,worstResidual,rangingStart+(fix.updatedMs-rangingStart)/2,fix.updatedMs);
        fix.history << mean;
        if (fix.history.size() > 120) fix.history.removeFirst();
      }
      summary = QStringLiteral("%1：X %2 m / Y %3 m · 残差 %4 m · 参考 %5%6")
          .arg(uuid).arg(mean.x(), 0, 'f', 2).arg(mean.y(), 0, 'f', 2)
          .arg(worstResidual, 0, 'f', 2).arg(references.join(QStringLiteral("、")),
               advancing ? QStringLiteral(" · 等待确认") : references.size() == 3 ? QStringLiteral(" · 三站定位") : QString());
    } else {
      summary = QStringLiteral("三轮坐标偏差过大，待确认基站需要重新测量");
    }
  }
  if (advancing && !positionAccepted) {
    tunnelFixes_.remove(uuid);
  }
  tunnelMeasuring_ = false;
  tunnelMeasuringKey_.clear();
  tunnelRangeStage_.clear();
  tunnelMapRangeStatus_->hide();
  for (auto* button : tunnelOtaButtons_) button->setEnabled(true);
  if (!lastRoundDetails.isEmpty() && (!pairOnly || !pairSucceeded)) {
    summary += QStringLiteral("\n") + lastRoundDetails;
  }
  if (width > 0) summary += tr(" · 宽度 %1 m，匹配 %2/3 轮").arg(width).arg(widthRounds);
  showStatus(summary);
  refreshTunnelDevices();
  renderTunnelMap(advancing && positionAccepted);
  if(fastUsed && tunnelTrackingTimer_->isActive() && !tunnelTrackedRobots_.isEmpty()){
    fastScheduled_=true;
    tunnelTrackingTimer_->start(int(std::max<qint64>(0,period-elapsed.elapsed())));
  }
}

#include "FusionStations.inc"
#include "FusionOperations.inc"
