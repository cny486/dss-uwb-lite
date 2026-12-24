#include "AppWindow.h"
#include "ProjectDebugLog.h"
#include "TunnelPlanar.h"
#include "TunnelSelection.h"
#include "TunnelRounds.h"
#include "TunnelRouteEditor.h"
#include "TunnelRouteFit.h"
#include "TunnelForced.h"
#include "TunnelTransition.h"
#include "TunnelLinkQuality.h"
#include <QStatusBar>
#include <QUuid>
#include "OtaDialog.h"
#include "SessionArchive.h"
#include <QFileDialog>
#include <QGroupBox>
#include <QSpinBox>
#include <QSplitter>
#include "qcustomplot.h"
#include "TunnelMapZoom.h"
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
#include <QMenu>
#include <QRadioButton>
#include <QWidgetAction>
#include <QMessageBox>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <chrono>

namespace {
class TunnelGridTicker final : public QCPAxisTicker {
public:
  explicit TunnelGridTicker(QCustomPlot* plot) : plot_(plot) {}

protected:
  double getTickStep(const QCPRange&) override
  {
    // Choose the step from the shorter visible span for both axes.
    const auto x = plot_->xAxis->range();
    const auto y = plot_->yAxis->range();
    return QCPAxisTicker::getTickStep(x.size() < y.size() ? x : y);
  }

private:
  QCustomPlot* plot_;
};

constexpr qint64 positionLifetimeMs = 15000;
constexpr qint64 offlineExpiryMs = 10000;
qint64 availabilityTimeMs()
{
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
int trackingInterval(const QString& file)
{
  const QSettings settings(file,QSettings::IniFormat);
  const int interval = settings.value(QStringLiteral("Fusion/interval"), 1000).toInt();
  return interval > 0 ? interval : 1000;
}
using tunnel_selection::quickAnchorCount;

using tunnel_planar::AnchorGeometry;
using tunnel_planar::RangeObservation;
using tunnel_planar::rangeResidual;
using tunnel_planar::solvePlanarPosition;

struct RoundEstimate {
  int number = 0;
  QPointF position;
  double rmse = 0;
  qint64 receivedMeanMs = 0;
  int usedCount = 0;
  int timedCount = 0;
  qint64 firstRangeMs = 0;
};

QString roundResultsText(const QJsonArray& results)
{
  QStringList labels;
  for (const auto& value : results) {
    const auto result = value.toObject();
    QString label = QObject::tr("第%1轮 ").arg(result["round"].toInt());
    if (result.contains("rmse_m")) {
      label += QString::number(result["rmse_m"].toDouble(), 'f', 3) + " m";
      label += result["pass"].toBool() ? QObject::tr(" 合格") : QObject::tr(" 超限");
    } else {
      label += QObject::tr("无解");
    }
    labels << label;
  }
  return labels.join(QStringLiteral("  |  "));
}

QString roundDecisionText(const QJsonObject& decision)
{
  const auto count = decision["rounds"].toInt();
  QString text = QObject::tr("残差合格 %1/%2 轮，至少 %3 轮，阈值 %4 m")
      .arg(decision["accepted_rounds"].toInt()).arg(count).arg(tunnel_rounds::required(count))
      .arg(decision["max_rmse_m"].toDouble(), 0, 'f', 2);
  if (decision.contains("selected_round"))
    text += QObject::tr(" · 初算采用第%1轮").arg(decision["selected_round"].toInt());
  return text + '\n' + roundResultsText(decision["round_results"].toArray());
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

#include "TunnelSection.inc"
#include "TunnelForcedEditor.inc"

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
  const auto gridTicker = QSharedPointer<TunnelGridTicker>::create(tunnelPlot_);
  tunnelPlot_->xAxis->setTicker(gridTicker);
  tunnelPlot_->yAxis->setTicker(gridTicker);
  tunnelPlot_->setInteractions(QCP::iRangeDrag | QCP::iRangeZoom);
  tunnelPlot_->xAxis->setLabel(QStringLiteral("横向 X（m）"));
  tunnelPlot_->yAxis->setLabel(QStringLiteral("隧道纵向 Y（m）"));
  tunnelPlot_->legend->setVisible(true);
  tunnelPlot_->legend->setIconSize(30, 14);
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
    QStringLiteral("定位状态"), QStringLiteral("上次定位时间"), QStringLiteral("坐标（m）"),
    QStringLiteral("参考基站"), QStringLiteral("操作"), tr("侧别")});
  auto* deviceHeader = tunnelDevicesTable_->horizontalHeader();
  deviceHeader->setStretchLastSection(false);
  deviceHeader->moveSection(7,2);
  deviceHeader->setSectionResizeMode(4, QHeaderView::ResizeToContents);
  deviceHeader->setSectionResizeMode(5, QHeaderView::ResizeToContents);
  deviceHeader->setSectionResizeMode(6, QHeaderView::ResizeToContents);
  tunnelDevicesTable_->verticalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
  tunnelDevicesTable_->setShowGrid(false);
  deviceLayout->addWidget(tunnelDevicesTable_, 1);
  tunnelStatus_ = new QLabel(QStringLiteral("等待设备连接"), devices);
  tunnelStatus_->setObjectName(QStringLiteral("tunnelRangeStatus"));
  tunnelStatus_->setTextFormat(Qt::PlainText);
  tunnelStatus_->setWordWrap(true);
  auto* footer = new QHBoxLayout;
  footer->addWidget(tunnelStatus_,1);
  auto* optimize = new QPushButton(tr("一键重新推进"),devices);
  optimize->setObjectName("optimizeTunnelNetwork");
  auto* remeasure = new QPushButton(tr("全部重新推进"),devices);
  remeasure->setObjectName("remeasureTunnelNetwork");
  for (auto* button : {optimize,remeasure})
    button->setMinimumSize(button->sizeHint()+QSize(24,6));
  auto* actions = new QVBoxLayout;
  actions->addWidget(optimize);
  actions->addWidget(remeasure);
  auto* joint=new QCheckBox(tr("自由模式：测后联合优化"),devices);
  joint->setObjectName("freeJointFit");
  const auto refreshMode=[this,joint,remeasure,optimize] {
    const bool forced=tunnel_forced::load(workSettings()).enabled;
    joint->setEnabled(!forced);
    optimize->setToolTip(forced ? tr("强制隧道需重新测距，请使用「全部重新推进」。") : tr("用已有测距重新定位，无需重新测距，可离线使用。"));
    remeasure->setToolTip(forced ? tr("按隧道分段重新测距，用本次测距重新定位。")
        : tr("从初始站重新测距定位，只用本次测距，确认后更新坐标。"));
  };
  connect(this,&AppWindow::workspaceChanged,joint,refreshMode);
  connect(this,&AppWindow::tunnelSectionChanged,joint,refreshMode);
  refreshMode();
  joint->setToolTip(tr("勾选后，全部重新推进测距完成时会联合优化本批推进站的位置。"));
  actions->addWidget(joint);
  auto* selfCal=new QPushButton(tr("整网联合优化…"),devices);
  selfCal->setObjectName("rangeJoint");
  selfCal->setToolTip(tr("用已有测距联合优化基站位置和测距补偿参数。"));
  actions->addWidget(selfCal);
  connect(selfCal,&QPushButton::clicked,this,&AppWindow::showJointNetwork);
  footer->addLayout(actions);
  deviceLayout->addLayout(footer);
  connect(optimize,&QPushButton::clicked,this,[this]{ optimizeTunnelNetwork(); });
  connect(remeasure,&QPushButton::clicked,this,[this]{ optimizeTunnelNetwork(true); });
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
  calibrationLayout->addWidget(new QLabel(tr("距离标定 · 在线初始基站按 XYZ 坐标自动配对。同一通道共享补偿，保存后生效。"),calibration));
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
  networkStatus_.clear();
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
    device.survey = QJsonDocument::fromJson(settings.value("survey").toByteArray()).object();
    device.optimizationBatch = settings.value("optimizationBatch").toString();
    device.position = settings.value(QStringLiteral("position")).toPointF();
    device.history = {settings.value("historyBatch").toString(),settings.value("historyPosition").toPointF()};
    device.remeasured = {settings.value("remeasuredBatch").toString(),settings.value("remeasuredPosition").toPointF()};
    device.liveSurvey = QJsonDocument::fromJson(settings.value("liveSurvey").toByteArray()).object();
    // Before field remeasurement, the sole saved optimization was a historical solve.
    if (!device.optimizationBatch.isEmpty() && device.history.batch.isEmpty() && device.remeasured.batch.isEmpty())
      device.history = {device.optimizationBatch, device.position};
    device.height = settings.value(QStringLiteral("height")).toDouble();
    device.references = settings.value(QStringLiteral("references")).toStringList();
    device.fixedAtMs = settings.value(QStringLiteral("fixedAtMs")).toLongLong();
    device.confirmed = settings.value(QStringLiteral("confirmed")).toBool();
    // Free mode can contain old deployments. Reveal saved points as devices connect.
    device.hiddenOnMap = projectRoot_.isEmpty() && device.confirmed;
    if (device.hiddenOnMap) device.offlineSinceMs = availabilityTimeMs();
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
      const int side=settings.value("routeSide",-1).toInt();
      if (side>=tunnel_route::Left && side<=tunnel_route::Unassigned) device.routeSide=side;
      device.manualRanging = settings.value("manualRanging", false).toBool();
      device.rangingAnchors = settings.value("rangingAnchors").toStringList();
      device.rangingAnchors.removeAll(uuid);
      device.rangingAnchors.removeDuplicates();
    }
    tunnelDevices_.insert(uuid, device);
  }
  settings.endArray();

}

bool AppWindow::saveTunnelDevices(const QByteArray& stagedRoute)
{
  QSettings settings(workSettings(),QSettings::IniFormat);
  if (!settings.isWritable() || settings.status()!=QSettings::NoError) {
    tunnelStatus_->setText(tr("无法写入工程配置"));
    return false;
  }
  // The device array and a confirmed turn share the same atomic INI sync.
  if (!stagedRoute.isEmpty()) settings.setValue(tunnel_route::settings::configKey,stagedRoute);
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
    settings.setValue("routeSide",it->routeSide);
    settings.setValue("manualRanging", it->manualRanging);
    settings.setValue("rangingAnchors", it->rangingAnchors);
    settings.setValue("survey",it->survey.isEmpty()?QByteArray():QJsonDocument(it->survey).toJson(QJsonDocument::Compact));
    settings.setValue("optimizationBatch",it->optimizationBatch);
    settings.setValue("historyBatch",it->history.batch);
    settings.setValue("historyPosition",it->history.position);
    settings.setValue("remeasuredBatch",it->remeasured.batch);
    settings.setValue("remeasuredPosition",it->remeasured.position);
    settings.setValue("liveSurvey",it->liveSurvey.isEmpty()?QByteArray():QJsonDocument(it->liveSurvey).toJson(QJsonDocument::Compact));
  }
  settings.endArray();
  settings.sync();
  if(settings.status()!=QSettings::NoError)tunnelStatus_->setText(tr("设备配置保存失败"));
  return settings.status()==QSettings::NoError;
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
    auto device = tunnelDevices_.find(source);
    if (device != tunnelDevices_.end()) {
      device->survey = {};
      device->optimizationBatch.clear();
      device->history = {};
      device->remeasured = {};
      device->liveSurvey = {};
    }
    tunnelFixes_.remove(source);
    networkStatus_.remove(source);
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
  device.routeSide = -1;
  invalidateTunnelRouteCandidates();
  device.manualRanging = false;
  device.rangingAnchors.clear();
  device.confirmed = false;
  device.fixedAtMs = 0;
  device.references.clear();
  saveTunnelDevices();
  emit tunnelSectionChanged();
  tunnelDeviceRows_.clear();
  QTimer::singleShot(0, this, &AppWindow::refreshTunnelDevices);
}

QString AppWindow::rangingStationIssue(const QString& key) const
{
  if (tunnelConflictingKeys_.contains(key)) return tr("地址冲突");
  const auto ip = tunnelOnlineIps_.value(key);
  if (ip.isEmpty() || !lastSensors_.contains(ip)) return tr("离线");
  if (!projectAllows(ip)) return tr("不在本工程");
  if (tunnelOtaBusy(key)) return tr("升级中");
  if (tunnelUuidUpdates_.contains(ip) || normalizeUuid6(ip_uuid_suffix_.value(ip)).size() != 6)
    return tr("地址不可用");
  const auto station = tunnelDevices_.value(key);
  if (station.role != TunnelRole::InitialAnchor && station.role != TunnelRole::AdvancingAnchor)
    return tr("非基站");
  return {};
}

QString AppWindow::rangingAnchorIssue(const QString& key) const
{
  const auto issue = rangingStationIssue(key);
  if (!issue.isEmpty()) return issue;
  if (!tunnelDevices_.value(key).confirmed) return tr("坐标未确认");
  return {};
}

void AppWindow::setRangingAnchors(const QString& key, bool manual, const QStringList& anchors)
{
  if (remeasureDialog_) return;
  auto it = tunnelDevices_.find(key);
  if (it == tunnelDevices_.end() || it->role != TunnelRole::AdvancingAnchor ||
      (it->confirmed && !it->canRelocate) || tunnelMeasuringKey_ == key) return;
  if (it->manualRanging == manual && it->rangingAnchors == anchors) return;
  it->manualRanging = manual;
  it->rangingAnchors = anchors;
  tunnelFixes_.remove(key);
  tunnelMeasureMessages_.remove(key);
  if (saveTunnelDevices()) {
    tunnelStatus_->setText(manual ? tr("%1 · 手动选站").arg(key) : tr("%1 · 自动选站").arg(key));
  }
  refreshTunnelDeviceRows(tunnelDeviceRows_, QDateTime::currentMSecsSinceEpoch());
}

void AppWindow::showRangingAnchors(const QString& key, QWidget* button)
{
  auto selected = tunnelDevices_.value(key).rangingAnchors;
  setRangingAnchors(key, true, selected);
  auto* menu = new QMenu(button);
  menu->setAttribute(Qt::WA_DeleteOnClose);
  auto* action = new QWidgetAction(menu);
  auto* panel = new QWidget;
  auto* layout = new QVBoxLayout(panel);
  auto* scroll = new QScrollArea(panel);
  scroll->setFrameShape(QFrame::NoFrame);
  scroll->setWidgetResizable(true);
  auto* entries = new QWidget;
  auto* list = new QVBoxLayout(entries);
  list->setContentsMargins(0, 0, 0, 0);
  scroll->setWidget(entries);
  layout->addWidget(scroll);
  auto* count = new QLabel(panel);
  layout->addWidget(count);
  const auto updateCount = [this, count, key] {
    const auto anchors = tunnelDevices_.value(key).rangingAnchors;
    const int unavailable = std::count_if(anchors.cbegin(), anchors.cend(),
        [this](const QString& id) { return !rangingAnchorIssue(id).isEmpty(); });
    QString text = tr("已选 %1 台").arg(anchors.size());
    if (unavailable) text += tr("，%1 台不可用").arg(unavailable);
    if (anchors.size() - unavailable < 3) text += tr("，至少选 3 台");
    count->setText(text);
  };

  auto keys = tunnelDevices_.keys();
  for (const auto& id : projectMembers_)
    if (!tunnelDevices_.contains(id) && tunnelRoleFromUuid(id) == TunnelRole::AdvancingAnchor) keys << id;
  keys.sort(Qt::CaseInsensitive);
  for (const auto& id : std::as_const(keys)) {
    const auto station = tunnelDevices_.value(id);
    if (id == key || station.role == TunnelRole::Robot ||
        (station.role == TunnelRole::Unknown && tunnelRoleFromUuid(id) != TunnelRole::AdvancingAnchor)) continue;
    const QString issue = rangingAnchorIssue(id);
    const auto role = station.role == TunnelRole::InitialAnchor ? tr("初始基站") : tr("推进基站");
    auto* box = new QCheckBox(tr("%1　%2　%3").arg(id.right(6), role, issue.isEmpty() ? tr("在线") : issue), entries);
    box->setToolTip(id);
    box->setChecked(selected.contains(id));
    // A previously selected station may have gone offline. Allow removing it.
    box->setEnabled(issue.isEmpty() || box->isChecked());
    list->addWidget(box);
    connect(box, &QCheckBox::clicked, menu, [this, key, id, box, updateCount](bool checked) {
      auto anchors = tunnelDevices_.value(key).rangingAnchors;
      const auto issue = rangingAnchorIssue(id);
      if (checked && issue.isEmpty()) anchors << id;
      else anchors.removeAll(id);
      box->setChecked(anchors.contains(id));
      box->setEnabled(issue.isEmpty());
      setRangingAnchors(key, true, anchors);
      updateCount();
    });
  }
  if (list->isEmpty()) list->addWidget(new QLabel(tr("暂无其他基站"), entries));
  updateCount();
  const auto size = entries->sizeHint();
  scroll->setFixedSize(std::max(252, size.width() + 28), std::min(size.height(), 300));
  action->setDefaultWidget(panel);
  menu->addAction(action);
  menu->popup(button->mapToGlobal(QPoint(0, button->height())));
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

  if (device.role==TunnelRole::AdvancingAnchor) {
    auto* side=new QComboBox(tunnelDevicesTable_);
    side->setObjectName("tunnelRouteSide");
    side->addItems({tr("自动判断"),tr("左侧"),tr("右侧"),tr("暂未确定")});
    side->setToolTip(tr("沿推进方向区分左右。暂未确定的站参与测距，不参与贴线和弯道判断。"));
    side->setCurrentIndex(device.routeSide+1);
    tunnelDevicesTable_->setCellWidget(row,7,side);
    connect(side,&QComboBox::activated,this,[this,key,ip,side](int index) {
      auto station=tunnelDevices_.find(key);
      if (station==tunnelDevices_.end() || station->role!=TunnelRole::AdvancingAnchor) return;
      const int old=station->routeSide;
      if (projectBusy() || !rangingStationIssue(key).isEmpty() || tunnelOnlineIps_.value(key)!=ip ||
          tunnelDuplicateUuidKeys_.contains(key)) {
        side->setCurrentIndex(old+1);
        return;
      }
      if (old==index-1) return;
      station->routeSide=index-1;
      if (!saveTunnelDevices()) {
        station->routeSide=old;
        side->setCurrentIndex(old+1);
        return;
      }
      invalidateTunnelRouteCandidates();
      tracePosition("route_side",{{"target",key},{"side_override",index-1}});
      emit tunnelSectionChanged();
      refreshTunnelDevices();
      renderTunnelMap();
    });
  }
  auto* coordinates = new QWidget(tunnelDevicesTable_);
  auto* coordinateLayout = new QHBoxLayout(coordinates);
  coordinateLayout->setContentsMargins(4, 3, 4, 3);
  coordinateLayout->setSpacing(4);
  const auto coordinate = [coordinates, coordinateLayout](const QString& axis, const QString& value) {
    auto* label = new QLabel(axis, coordinates);
    label->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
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
    editor->setMaximumWidth(editor->fontMetrics().horizontalAdvance("-100000.000") + 18);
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
      entry.hiddenOnMap = false;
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
    if (device.role==TunnelRole::AdvancingAnchor) {
      xy->setTextFormat(Qt::RichText);
      xy->setToolTip(tr("点击坐标在定位图查看"));
      connect(xy,&QLabel::linkActivated,this,[this,key] {
        if (remeasureDialog_ || !tunnelDevices_.value(key).confirmed) return;
        tunnelDevices_[key].hiddenOnMap=false;
        tunnelTabs_->setCurrentWidget(tunnelMapPage_);
        renderTunnelMap(true);
      });
    }
    coordinateLayout->addWidget(xy, 2);
    auto* z = coordinate(QStringLiteral("Z"), QString::number(device.height, 'f', 3));
    connect(z, &QLineEdit::editingFinished, this, [this, key, z] {
      if (tunnelMeasuring_ || !z->hasAcceptableInput()) return;
      auto& entry = tunnelDevices_[key];
      const double height = z->text().toDouble();
      if (entry.height == height) return;
      invalidateTunnelFix(key);
      entry.height = height;
      entry.hiddenOnMap = false;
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

  auto* picker = new QWidget(tunnelDevicesTable_);
  auto* choices = new QHBoxLayout(picker);
  choices->setContentsMargins(4, 0, 4, 0);
  auto* dash = new QLabel(QStringLiteral("—"), picker);
  dash->setAlignment(Qt::AlignCenter);
  choices->addWidget(dash);
  if (device.role == TunnelRole::AdvancingAnchor) {
    auto* automatic = new QRadioButton(tr("自动"), picker);
    auto* manual = new QRadioButton(tr("手动 ▾"), picker);
    automatic->setObjectName("automaticRanging");
    manual->setObjectName("manualRanging");
    choices->addWidget(automatic);
    choices->addWidget(manual);
    (device.manualRanging ? manual : automatic)->setChecked(true);
    connect(automatic, &QRadioButton::clicked, this, [this, key] {
      setRangingAnchors(key, false, tunnelDevices_.value(key).rangingAnchors);
    });
    connect(manual, &QRadioButton::clicked, this, [this, key, manual] {
      showRangingAnchors(key, manual);
    });
  }
  tunnelDevicesTable_->setCellWidget(row, 5, picker);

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
    realtime->setToolTip(tr("取消实时定位会停止本机融合与 UWB 轮询，保留 IMU 上传"));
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
    rate->setObjectName("imuRate");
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
      const auto session = navigation_.constFind(key);
      if (hz && session != navigation_.cend() && session->stage != RobotNavigation::Failed && session->stage != RobotNavigation::Idle) {
        tunnelStatus_->setText(tr("请先停止融合定位或取消标定，再调整 IMU 上传。"));
        return;
      }
      requestImu(key, hz);
    };
    auto* start = new QPushButton(tr("上传/调频"),controls);
    start->setObjectName("imuApply");
    auto* stop = new QPushButton(tr("停止上传"),controls);
    stop->setObjectName("imuStop");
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
  tunnelDevicesTable_->setCellWidget(row, 6, actions);
}

QString AppWindow::NetworkStatus::label(const QString& fallback) const
{
  QString text=stage.isEmpty() ? fallback : stage;
  if (anomalies) text+=QObject::tr(" · 异常%1").arg(anomalies);
  else if (failed) text+=QObject::tr(" · 失败%1").arg(failed);
  return text;
}

QString AppWindow::NetworkStatus::detail() const
{
  if (!tasks) return reason;
  QString text=QObject::tr("本批参与 %1 次测距，失败 %2 次（%3%），距离异常 %4 次\n补测 %5 次，新增参考测距 %6 次。按站对双方统计。")
      .arg(tasks).arg(failed).arg(100.0*failed/tasks,0,'f',1).arg(anomalies).arg(retries).arg(extra);
  if (!reason.isEmpty()) text+='\n'+reason;
  return text;
}

QJsonObject AppWindow::NetworkStatus::statistics() const
{
  return {{"tasks",tasks},{"failed",failed},{"failure_rate",tasks ? double(failed)/tasks : 0.0},
          {"anomalies",anomalies},{"retries",retries},{"extra_reference_tasks",extra}};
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
  const auto routes=tunnelRouteState();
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
    else if (tunnelMeasuringKey_ == key && !networkStatus_.contains(key)) status = tunnelRangeStage_;
    else if (device.role == TunnelRole::InitialAnchor) status = device.confirmed ? QStringLiteral("已录入") : QStringLiteral("待录入坐标");
    else if (device.role == TunnelRole::Unknown) status = QStringLiteral("未识别 UUID");
    else if (device.confirmed) status = QStringLiteral("已确认");
    else if (fix.updatedMs && !robot) status = QStringLiteral("待确认坐标");
    else if (fix.updatedMs) status = now - fix.updatedMs > positionLifetimeMs ? QStringLiteral("位置过期") : QStringLiteral("已定位");
    else status = !message.isEmpty() ? QStringLiteral("待重新定位")
                                 : tracking ? QStringLiteral("等待测距") : QStringLiteral("待定位");

    const qint64 lastFix = device.confirmed ? device.fixedAtMs : fix.updatedMs;
    const auto network=networkStatus_.value(key);
    QString tip=tunnelUuidMessages_.value(ip, message);
    if (!network.detail().isEmpty()) {
      if (!tip.isEmpty()) tip+='\n';
      tip+=network.detail();
    }
    if (!writingUuid && !conflict && !tunnelOtaBusy(key) && !tunnelDuplicateUuidKeys_.contains(key))
      status=network.label(status);
    if (!writingUuid && !conflict && !tunnelOtaBusy(key)) {
      const auto phase = tunnelOtaPhases_.value(key);
      if (phase == "staged") status += tr(" · 待烧录 %1").arg(stagedSlot_.value(key));
      if (phase == "unknown" || phase == "unconfirmed") status += tr(" · 升级待核对");
    }
    tunnelDevicesTable_->item(row, 2)->setText(status);
    tunnelDevicesTable_->item(row, 2)->setToolTip(tip);
    tunnelDevicesTable_->item(row, 3)->setText(lastFix > 0
        ? QDateTime::fromMSecsSinceEpoch(lastFix).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) : QStringLiteral("—"));
    auto* uuidEditor = tunnelDevicesTable_->cellWidget(row, 0)->findChild<QLineEdit*>(QStringLiteral("tunnelUuidEditor"));
    uuidEditor->setProperty("deviceIp", ip);
    uuidEditor->setReadOnly(tunnelMeasuring_ || tunnelOtaBusy(key) || writingUuid);
    auto* roles = tunnelDevicesTable_->cellWidget(row, 1);
    roles->setEnabled(!tunnelMeasuring_ && !conflict && !tunnelOtaBusy(key) && !writingUuid);
    if (auto* side=qobject_cast<QComboBox*>(tunnelDevicesTable_->cellWidget(row,7))) {
      const QSignalBlocker blocker(side);
      const int inferred=device.routeSide<0 ? routes.decisions.value(key).side : tunnel_route::Unknown;
      side->setItemText(0,inferred==0 ? tr("自动 · 左") : inferred==1 ? tr("自动 · 右") : tr("自动判断"));
      side->setCurrentIndex(device.routeSide+1);
      side->setEnabled(!projectBusy() && !tunnelDuplicateUuidKeys_.contains(key) &&
          tunnelOnlineIps_.value(key)==ip && rangingStationIssue(key).isEmpty());
    }
    auto* coords = tunnelDevicesTable_->cellWidget(row, 4);
    if (auto* xy = coords->findChild<QLabel*>(QStringLiteral("tunnelXY"))) {
      const QPointF point = device.confirmed ? device.position : fix.position;
      const auto text=fix.updatedMs || device.confirmed
          ? QStringLiteral("X %1 / Y %2").arg(point.x(), 0, 'f', 2).arg(point.y(), 0, 'f', 2) : QStringLiteral("X — / Y —");
      xy->setText(device.confirmed && device.role==TunnelRole::AdvancingAnchor
          ? QStringLiteral("<a href='map'>%1</a>").arg(text) : text);
    }
    coords->setEnabled(!tunnelMeasuring_ && !conflict && !tunnelOtaBusy(key) && !writingUuid);
    auto* actions = tunnelDevicesTable_->cellWidget(row, 6);
    auto* locate = actions->findChild<QPushButton*>(QStringLiteral("tunnelLocate"));
    const bool available = !conflict && !writingUuid && !tunnelOtaBusy(key);
    auto* picker = tunnelDevicesTable_->cellWidget(row, 5);
    if (auto* manual = picker->findChild<QRadioButton*>("manualRanging")) {
      const bool editable = !device.confirmed || device.canRelocate;
      picker->findChild<QLabel*>()->setVisible(!editable);
      picker->findChild<QRadioButton*>("automaticRanging")->setVisible(editable);
      manual->setVisible(editable);
      picker->setEnabled(available && !remeasureDialog_ && tunnelMeasuringKey_ != key);
    }
    locate->setText(robot ? tr("单次定位") : device.role==TunnelRole::InitialAnchor ? tr("查看") :
                    device.confirmed ? tr("重新定位") : tr("定位"));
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
  if (device.role == TunnelRole::InitialAnchor) {
    if (!device.confirmed) {
      tunnelStatus_->setText(QStringLiteral("请在 %1 行输入初始基站坐标").arg(key));
      return;
    }
    tunnelTabs_->setCurrentWidget(tunnelMapPage_);
    tunnelDevices_[key].hiddenOnMap = false;
    renderTunnelMap(true);
    return;
  }
  if (device.role == TunnelRole::AdvancingAnchor) {
    bool retry;
    do {
      retry=false;
      tunnelFixes_.remove(key);
      measureTunnelTarget(key,true);
      if (!tunnelFixes_.value(key).updatedMs) break;
      confirmTunnelAnchor(key,&retry);
    } while (retry);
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
    auto nav = navigation_.find(key);
    if (nav != navigation_.end() && nav->active() && nav->useUwb) navigation_.erase(nav);
    if (tunnelTrackedRobots_.remove(key) && tunnelMeasuringKey_ == key && uwbAutoSessionActive_) {
      uwbAutoCancelled_ = true;
      if (uwbWaitLoop_) uwbWaitLoop_->quit();
    }
    if (tunnelTrackedRobots_.isEmpty()) tunnelTrackingTimer_->stop();
  }
  refreshTunnelDevices();
}

void AppWindow::confirmTunnelAnchor(const QString& key, bool* retryRequested)
{
  if (tunnelMeasuring_ || uwbAutoSessionActive_ || calibrationSessionActive_ || singleUwbMeasureWait_.active ||
      !tunnelUuidUpdates_.isEmpty() || tunnelConflictingKeys_.contains(key) || tunnelOtaBusy(key) ||
      !tunnelOnlineIps_.contains(key)) return;
  const auto candidate = tunnelFixes_.value(key);
  if (!candidate.updatedMs || candidate.references.size() < 3) return;
  const auto model=tunnel_forced::load(workSettings());
  const bool freeStation=tunnel_forced::isFree(model,key);
  const bool strict=model.enabled && !freeStation;
  auto validModel=[&] {
    const auto current=tunnel_forced::load(workSettings());
    if (freeStation) return tunnel_forced::isFree(current,key) && !candidate.hasWall &&
      candidate.survey["forced_config"].toString().toUtf8()==tunnel_forced::encode(current);
    if (!strict) return !current.enabled && !candidate.survey.contains("forced_config");
    tunnel_forced::Axis axis;
    return current.enabled && candidate.applyWall && candidate.hasWall &&
      candidate.survey["forced_config"].toString().toUtf8()==tunnel_forced::encode(current) &&
      tunnel_forced::axisFor(current,forcedSites(tunnelDevices_,tunnelConflictingKeys_,tunnelDuplicateUuidKeys_),key,axis).isEmpty() &&
      axis.contains(candidate.wallPoint);
  };
  if (!validModel()) {
    tunnelFixes_.remove(key);
    tunnelStatus_->setText(tr("隧道模型或控制点已变更，请复测。"));
    return;
  }
  if (tunnelFixExpired(key,candidate)) {
    tunnelFixes_.remove(key);
    tunnelMeasureMessages_[key] = tr("设备或参考站的位置已过期，请重新定位。");
    tunnelStatus_->setText(tunnelMeasureMessages_.value(key));
    return;
  }
  const auto reviewEpoch = projectEpoch_;
  const bool tracking = tunnelTrackingTimer_->isActive();
  tunnelTrackingTimer_->stop();
  QMessageBox review(QMessageBox::Question,tr("确认推进基站"),
      tr("%1 · %2\n测距初算 (%3, %4) m").arg(key,candidate.wallNote)
          .arg(candidate.rawPosition.x(),0,'f',3).arg(candidate.rawPosition.y(),0,'f',3),QMessageBox::Cancel,this);
  const auto& data=candidate.survey;
  review.setText(review.text()+tr(" · 残差 %1 m").arg(data["free_rmse_m"].toDouble(),0,'f',3)
                 +'\n'+roundDecisionText(data));
  const auto original=tunnelDevices_.value(key);
  if (original.confirmed) {
    const auto delta=[&](QPointF p){return QString::number(QLineF(original.position,p).length(),'f',3);};
    QString info=tr("\n原坐标 (%1, %2) m").arg(original.position.x(),0,'f',3).arg(original.position.y(),0,'f',3);
    if (!strict) info+=tr(" · 初算位移 %1 m").arg(delta(candidate.rawPosition));
    if (candidate.applyWall) info+=tr(" · 约束位移 %1 m").arg(delta(candidate.wallPoint));
    if (strict) for (const auto& turn:model.turns)
      if (turn.first==key || turn.second==key)
        info+=tr("\n这是转弯交点，更新后请用「全部重新推进」复核后续段。");
    review.setText(review.text()+info);
  }
  auto* retry=review.addButton(tr("复测"),QMessageBox::ActionRole);
  auto* raw=strict?nullptr:review.addButton(tr("采用初算点"),QMessageBox::AcceptRole);
  QPushButton* wall=nullptr;
  if (candidate.hasWall) {
    QString detail=tr("约束候选 (%1, %2) m · 修正 %3 m · 残差 %4 m")
        .arg(candidate.wallPoint.x(),0,'f',3).arg(candidate.wallPoint.y(),0,'f',3)
        .arg(data["correction_m"].toDouble(),0,'f',3).arg(data["candidate_rmse_m"].toDouble(),0,'f',3);
    if (data.contains("width_before_m"))
      detail+=tr("\n局部宽度 %1 → %2 m").arg(data["width_before_m"].toDouble(),0,'f',3)
          .arg(data["width_after_m"].toDouble(),0,'f',3);
    review.setInformativeText(detail);
    if (candidate.applyWall) wall=review.addButton(strict?tr("采用强制定位点"):data["candidate_wall"].toBool()?tr("采用贴线点"):tr("采用宽度修正点"),QMessageBox::AcceptRole);
  }
  review.setDefaultButton(QMessageBox::Cancel);
  review.exec();
  const bool useWall=wall && review.clickedButton()==wall;
  if (tracking && !tunnelTrackedRobots_.isEmpty()) tunnelTrackingTimer_->start();
  if (projectEpoch_ != reviewEpoch) return;
  if (!useWall && (!raw || review.clickedButton()!=raw)) {
    tracePosition("anchor_cancelled", {{"measurement_id",candidate.measurementId},{"target",key},{"section",candidate.segment}});
    if (tunnelFixes_.value(key).updatedMs==candidate.updatedMs) {
      tunnelFixes_.remove(key);
      if (review.clickedButton()==retry) {
        if (retryRequested) *retryRequested=true;
        else measureTunnelTarget(key,true);
      }
    }
    return;
  }
  if (!tunnelDevices_.contains(key) ||
      tunnelDevices_.value(key).role != TunnelRole::AdvancingAnchor ||
      tunnelFixes_.value(key).updatedMs != candidate.updatedMs || !tunnelOnlineIps_.contains(key) ||
      tunnelConflictingKeys_.contains(key) || tunnelOtaBusy(key)) return;
  if (!validModel() || tunnelFixExpired(key, candidate)) {
    tunnelFixes_.remove(key);
    tunnelStatus_->setText(tr("设备或参考站的位置已过期，请重新定位。"));
    return;
  }
  auto& device = tunnelDevices_[key];
  const auto before=device;
  device.position = useWall ? candidate.wallPoint : candidate.rawPosition;
  device.hiddenOnMap = false;
  device.skippedInLastBatch = false;
  device.survey = candidate.survey;
  device.survey["original_x"] = device.position.x();
  device.survey["original_y"] = device.position.y();
  const bool snapped=useWall && data["candidate_wall"].toBool();
  device.survey["used_wall"]=snapped;
  device.survey["used_width"]=useWall && data["used_width"].toBool();
  device.survey["final_rmse_m"]=data[useWall?"candidate_rmse_m":"free_rmse_m"];
  device.optimizationBatch.clear();
  device.history = {};
  device.remeasured = {};
  device.liveSurvey = {};

  device.confirmed = true;
  device.canRelocate = false;
  device.references = candidate.references;
  if (useWall) {device.references += candidate.wallReferences;device.references.removeDuplicates();}
  device.fixedAtMs = candidate.updatedMs;
  if (!saveTunnelDevices()) { device=before; return; }
  for (auto it=tunnelFixes_.begin();it!=tunnelFixes_.end();) {
    if (it->references.contains(key) || it->wallReferences.contains(key)) it=tunnelFixes_.erase(it);
    else ++it;
  }
  tracePosition("anchor_confirmed",{{"measurement_id",candidate.measurementId},{"target",key},{"section",candidate.segment},{"used_wall",snapped},
      {"used_width",device.survey["used_width"]},{"constraint_mode",data["constraint_mode"]},{"candidate_wall",data["candidate_wall"]},
      {"raw_x_m",candidate.rawPosition.x()},{"raw_y_m",candidate.rawPosition.y()},
      {"x_m",device.position.x()},{"y_m",device.position.y()}});
  tunnelFixes_.remove(key);
  emit tunnelSectionChanged();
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
      if (!controlTargetValid(it.key(), it.value()) || tunnelOtaBusy(it.value())) {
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
  navigation_.remove(pending.before);
  robotImu_.remove(pending.before);
  const auto from = tunnelRoleFromUuid(pending.before);
  const auto to = tunnelRoleFromUuid(uuid);
  if (uniqueBefore && from == to && from != TunnelRole::Unknown &&
      tunnelDevices_.contains(pending.before) && !tunnelDevices_.contains(uuid)) {
    auto device = tunnelDevices_.take(pending.before);
    device.routeSide=-1;
    invalidateTunnelRouteCandidates();
    tunnelDevices_.insert(uuid, device);
    tunnelFixes_.remove(pending.before);
    tunnelMeasureMessages_.remove(pending.before);
    if (tunnelTrackedRobots_.remove(pending.before)) tunnelTrackedRobots_.insert(uuid);
    for (auto deviceIt = tunnelDevices_.begin(); deviceIt != tunnelDevices_.end(); ++deviceIt) {
      std::replace(deviceIt->references.begin(), deviceIt->references.end(), pending.before, uuid);
      auto& anchors = deviceIt->rangingAnchors;
      std::replace(anchors.begin(), anchors.end(), pending.before, uuid);
    }
    saveTunnelDevices();
    emit tunnelSectionChanged();
  }
  tunnelUuidMessages_[ip] = QStringLiteral("设备已回读 %1").arg(uuid);
  tunnelStatus_->setText(QStringLiteral("%1 · %2").arg(ip, tunnelUuidMessages_.value(ip)));
  QTimer::singleShot(0, this, &AppWindow::refreshTunnelDevices);
}

bool AppWindow::tunnelFixExpired(const QString& key, const TunnelFix& fix) const
{
  const auto expired = [this, &fix](const QString& id) {
    const auto d = tunnelDevices_.constFind(id);
    return d == tunnelDevices_.cend() || d->positionExpired || d->lastExpiredMs >= fix.startedMs;
  };
  return expired(key) || std::any_of(fix.references.cbegin(), fix.references.cend(), expired) ||
      std::any_of(fix.wallReferences.cbegin(), fix.wallReferences.cend(), expired);
}

void AppWindow::updateTunnelAvailability(qint64 now)
{
  for (auto it=tunnelDevices_.begin(); it!=tunnelDevices_.end(); ++it) {
    if (tunnelOnlineIps_.contains(it.key())) {
      if (it->offlineSinceMs >= 0 && it->hiddenOnMap && !it->skippedInLastBatch) {
        it->hiddenOnMap = false;
        tunnelMapFitted_ = false;
      }
      if (it->positionExpired) {
        it->canRelocate = it->confirmed && it->role == TunnelRole::AdvancingAnchor;
        if (it->role == TunnelRole::AdvancingAnchor && tunnelMeasuringKey_ != it.key())
          tunnelFixes_.remove(it.key());
        tracePosition("position_online", {{"station",it.key()},{"section","availability"}});
      }
      it->offlineSinceMs = -1;
      it->positionExpired = false;
    } else if (it->offlineSinceMs < 0) {
      it->offlineSinceMs = now;
    } else if (!it->positionExpired && now-it->offlineSinceMs >= offlineExpiryMs) {
      it->lastExpiredMs = now;
      it->positionExpired = true;
      tracePosition("position_expired", {{"station",it.key()},{"offline_ms",now-it->offlineSinceMs},{"section","availability"}});
    }
  }
}

void AppWindow::refreshRobotImu()
{
  const auto now = navigationNow();
  QStringList cards;
  const bool live = sock_->state() == QAbstractSocket::ConnectedState;
  if (!live) robotImu_.clear();
  bool refreshMap=false;
  for(auto it=navigation_.begin();it!=navigation_.end();++it) {
    const auto ip=tunnelOnlineIps_.value(it.key());
    const bool busy = tunnelOtaBusy(it.key());
    const bool online = live && !ip.isEmpty() && lastSensors_.contains(ip) &&
        tunnelKeyForIp(ip) == it.key() && !tunnelConflictingKeys_.contains(it.key()) &&
        !tunnelUuidUpdates_.contains(ip) && projectAllows(ip) && tunnelDevices_.value(it.key()).role == TunnelRole::Robot;
    it->setDeviceContext(it.key(), online, busy);
    if (!online || busy) it->interrupt(busy ? tr("正在升级") : tr("设备不可用"), now);
    it->tick(now);
    for (const auto& detail : it->takeDiagnostics()) {
      const auto message = QStringLiteral("[IMU] ") + detail;
      appendLog(message);
      if (auto* archive = SessionArchive::instance()) archive->operation(message);
    }
    refreshMap |= it->active();
  }
  if(refreshMap && tunnelTabs_->currentWidget()==tunnelMapPage_ && !uwbView_->isHistoryDisplayed()) renderTunnelMap();
  for (int row = 0; row < tunnelDeviceRows_.size(); ++row) {
    auto* actions = tunnelDevicesTable_->cellWidget(row,6);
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
    const bool locked=session!=navigation_.cend() && session->stage!=RobotNavigation::Failed && session->stage!=RobotNavigation::Idle;
    auto* rate=controls->findChild<QSpinBox*>("imuRate");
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
          .arg(QDateTime::fromMSecsSinceEpoch(navigationWallTime(state.received)).toString("HH:mm:ss.zzz"));
    }
    label->setText(text);
    const auto fix = tunnelFixes_.value(key);
    QString coords = fix.updatedMs ? tr("X %1  Y %2").arg(fix.position.x(),0,'f',2).arg(fix.position.y(),0,'f',2) : tr("X —  Y —（未定位）");
    coords += tr("  Z %1 m").arg(tunnelDevices_.value(key).height,0,'f',2);
    if (fix.updatedMs && QDateTime::currentMSecsSinceEpoch()-fix.updatedMs > positionLifetimeMs) coords += tr(" · 位置过期");
    auto nav=navigation_.constFind(key);
    if(nav!=navigation_.cend() && nav->active()) {
      coords=tr("X %1  Y %2 m").arg(nav->displayed().x(),0,'f',2).arg(nav->displayed().y(),0,'f',2);
      if(nav->headingValid(now)) coords+=tr(" · 航向 %1°").arg(nav->heading(),0,'f',1);
      coords+='\n'+nav->status(now);
    }
    if(imuDebug_ && (nav==navigation_.cend() || !nav->active())) coords=tr("DEBUG · 尚无 IMU 定位");
    if (state.received || state.deadline || (nav!=navigation_.cend() && nav->active())) cards << key + '\n' + coords + '\n' + text;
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
            for (QString& anchor : it->rangingAnchors) if (anchor == suffix) anchor = key;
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
  updateTunnelAvailability(availabilityTimeMs());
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
    const QString ip = tunnelOnlineIps_.value(uuid);
    if (ip.isEmpty() && !tunnelConflictingKeys_.contains(uuid)) tunnelOtaWasOffline_.insert(uuid);
    const auto session = fastSessions_.value(ip);
    const bool replacement = !session.isEmpty() &&
        (ip != otaFlashIp_.value(uuid) || session != otaFlashSession_.value(uuid));
    if (controlTargetValid(ip, uuid) && (replacement || tunnelOtaWasOffline_.contains(uuid)) &&
        !ip_uuid_display_.value(ip).isEmpty() && ip_uuid_display_.value(ip) == uuid) {
      tunnelOtaWasOffline_.remove(uuid);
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

void AppWindow::showRemeasureMap(const QMap<QString,QPointF>& positions, bool optimized)
{
  const bool starting = !remeasureMap_;
  if (!starting && remeasureMap_->optimized == optimized && remeasureMap_->positions == positions) return;
  remeasureMap_ = RemeasureMap{positions, optimized};
  if (starting) {
    emit remeasureMapActiveChanged(true);
    if (auto* pulse = tunnelMapPage_->findChild<QTimer*>("fusionMapPulse")) pulse->stop();
    tunnelMapPage_->setProperty("flashTicks", 0);
    tunnelMapPage_->setProperty("fusionFlashUuid", QVariant());
    tunnelTabs_->setCurrentWidget(tunnelMapPage_);
    showFusionLocalMap();
  }
  if (optimized) {
    if (auto* info = findChild<QMessageBox*>("fusionPointDetails")) info->close();
  }
  renderTunnelMap(true);
}

void AppWindow::closeRemeasureMap()
{
  if (!remeasureMap_) return;
  remeasureMap_.reset();
  emit remeasureMapActiveChanged(false);
  renderTunnelMap(true);
  uwbView_->setRemeasurePreview({}, false);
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
  auto* initial = makePoints(tr("初始基站"), QColor("#dc322f"), QCPScatterStyle::ssSquare);
  const bool current = remeasureMap_ || tunnelMapLayers_ == CurrentMap;
  auto* anchors = makePoints(tr("首次人工定位"), QColor("#08752d"), QCPScatterStyle::ssSquare);
  auto* optimized = makePoints(tr("一键重新推进"), QColor("#28a745"), QCPScatterStyle::ssDisc);
  auto* measured = makePoints(tr("全部重新推进"), QColor("#8b49bd"), QCPScatterStyle::ssTriangle);
  auto* candidates = makePoints(QStringLiteral("待确认基站"), QColor("#b86d12"), QCPScatterStyle::ssDiamond);
  auto* robots = makePoints(QStringLiteral("机器狗"), QColor("#2563ba"), QCPScatterStyle::ssDisc);
  auto* stale = makePoints(QStringLiteral("位置过期"), QColor("#7a8493"), QCPScatterStyle::ssCross);
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  const auto request = tunnelMapPage_->property("fusionFlashUuid").toString();
  if (!request.isEmpty()) {
    auto target = tunnelDevices_.find(request);
    if (!remeasureMap_ && target != tunnelDevices_.end()) target->hiddenOnMap = false;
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
    annotation->setProperty("deviceKey", label);
    annotation->setText(label);
    annotation->setColor(graph->pen().color());
  };
  int points = 0;
  for (auto it = tunnelDevices_.cbegin(); it != tunnelDevices_.cend(); ++it) {
    const QString label = it.key();
    // All redraws (including the periodic refresh) must use the same batch.
    if (remeasureMap_) {
      const auto point = remeasureMap_->positions.constFind(label);
      if (point == remeasureMap_->positions.cend()) continue;
      addPoint(it->role == TunnelRole::InitialAnchor ? initial : measured, point.value(), label);
      ++points;
      continue;
    }
    if (current && it->hiddenOnMap) continue;
    if(current && !it->positionExpired && it->role==TunnelRole::Robot) {
      const auto nav=navigation_.constFind(label);
      if(nav!=navigation_.cend() && nav->active() && !tunnelConflictingKeys_.contains(label)) {
        const auto& samples=nav->debug?nav->comparison:nav->track;
        const auto pos=nav->displayed();
        const QColor color(nav->debug || nav->showingEstimate()?"#d97706":"#138466");
        auto* path=new QCPCurve(tunnelPlot_->xAxis,tunnelPlot_->yAxis);
        path->removeFromLegend(); path->setPen(QPen(color,2));
        int index=0;
        for(const auto& point:samples) path->addData(index++,point.x(),point.y());
        addPoint(nav->fresh(navigationNow())?robots:stale,pos,label);
        if(nav->headingValid(navigationNow())) {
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
    if (!current && it->role == TunnelRole::AdvancingAnchor) {
      if (!it->confirmed) continue;
      QVector<QPair<QCPGraph*,QPointF>> layers;
      if ((tunnelMapLayers_ & ManualMap) && it->hasManualPosition())
        layers.append({anchors,it->firstPosition()});
      if ((tunnelMapLayers_ & HistoryMap) && !it->history.batch.isEmpty())
        layers.append({optimized,it->history.position});
      if ((tunnelMapLayers_ & RemeasuredMap) && !it->remeasured.batch.isEmpty())
        layers.append({measured,it->remeasured.position});
      if (layers.isEmpty()) continue;
      for (int i=0; i+1<layers.size(); ++i) {
        const auto& point = layers[i].second;
        layers[i].first->addData(point.x(),point.y());
        auto* link = new QCPItemLine(tunnelPlot_);
        link->setProperty("comparisonStation",label);
        link->start->setCoords(point);
        link->end->setCoords(layers[i+1].second);
        link->setPen(QPen(QColor("#64847c"),1,Qt::DashLine));
        link->setLayer("grid");
      }
      addPoint(layers.last().first,layers.last().second,label);
      ++points;
      continue;
    }
    if (it->positionExpired && (it->confirmed || tunnelFixes_.contains(label)) &&
        (current || it->role!=TunnelRole::InitialAnchor)) {
      addPoint(stale, it->confirmed ? it->position : tunnelFixes_.value(label).position, label);
      ++points;
      continue;
    }
    if (it->confirmed) {
      auto* graph = anchors;
      if (it->role==TunnelRole::InitialAnchor) graph=initial;
      else if (!it->optimizationBatch.isEmpty())
        graph=it->optimizationBatch==it->remeasured.batch ? measured : optimized;
      addPoint(graph,it->position,label);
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
    if (it->role==TunnelRole::AdvancingAnchor && fix->applyWall) {
      auto* pair=new QCPCurve(tunnelPlot_->xAxis,tunnelPlot_->yAxis);
      pair->removeFromLegend();
      pair->setPen(QPen(QColor("#8269aa"),1,Qt::DashLine));
      pair->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCross,8));
      pair->setData(QVector<double>{0,1},QVector<double>{fix->rawPosition.x(),fix->wallPoint.x()},
                    QVector<double>{fix->rawPosition.y(),fix->wallPoint.y()},true);
    }
    auto* graph = it->role == TunnelRole::AdvancingAnchor ? candidates
        : now - fix->updatedMs > positionLifetimeMs ? stale : robots;
    addPoint(graph, fix->position, label);
    ++points;
  }
  for (auto* graph : {candidates,robots,stale})
    if (!current && !graph->dataCount()) graph->removeFromLegend();
  for (auto* graph : {anchors,optimized,measured}) {
    if (graph->dataCount()>0) continue;
    const int layer = graph==anchors ? ManualMap : graph==optimized ? HistoryMap : RemeasuredMap;
    if (!current && (tunnelMapLayers_ & layer)) graph->setName(graph->name()+tr("（暂无结果）"));
    else graph->removeFromLegend();
  }
  if (fit || (!tunnelMapFitted_ && points > 0)) {
    tunnelMapZoom_->fit();
    tunnelMapFitted_ = points > 0;
  }
  // An existing wall can depend on an earlier survey.
  const auto route=remeasureMap_ ? TunnelRouteState{} : tunnelRouteState();
  const auto section=route.config.lineEnabled && !tunnel_forced::load(workSettings()).enabled ? route.current : tunnel_geometry::Section{};
  for (const auto& wall : section.walls) {
    if (!wall.valid) continue;
    if (current && std::any_of(wall.anchors.cbegin(), wall.anchors.cend(),
        [this](const QString& id) { return tunnelDevices_.value(id).hiddenOnMap; })) continue;
    auto* line=new QCPItemStraightLine(tunnelPlot_);
    line->point1->setCoords(wall.centre);
    line->point2->setCoords(wall.centre+wall.tangent);
    line->setPen(QPen(QColor("#729293"),1,Qt::DashLine));
    line->setLayer("grid");
  }
  tunnelPlot_->replot(remeasureMap_ && fit ? QCustomPlot::rpImmediateRefresh : QCustomPlot::rpRefreshHint);
  syncFusionMap();
}

bool AppWindow::tunnelOtaBusy(const QString& uuid) const
{
  const auto phase = tunnelOtaPhases_.value(uuid);
  return phase == QStringLiteral("uploading") || phase == QStringLiteral("flashing") ||
      phase == QStringLiteral("version_check");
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
    otaFlashIp_[uuid] = ip;
    otaFlashSession_[uuid] = fastSessions_.value(ip);
    stagedSlot_.remove(uuid);
    tunnelOtaWatchUntil_[uuid] = QDateTime::currentMSecsSinceEpoch() + 90000;
  } else if (state == QStringLiteral("uploading")) {
    otaUploadSession_[uuid] = fastSessions_.value(ip);
    stagedSlot_.remove(uuid);
    tunnelOtaWatchUntil_[uuid] = QDateTime::currentMSecsSinceEpoch() + 45000;
  } else if (state == QStringLiteral("staged") || state == "unconfirmed" || state == QStringLiteral("failed")) {
    tunnelOtaWatchUntil_.remove(uuid);
  }
  if (!message.isEmpty() && tunnelOtaStatus_) tunnelOtaStatus_->setText(QStringLiteral("%1 · %2").arg(uuid, message));
}

void AppWindow::updateTunnelVersion(const QString& ip, const QString& version)
{
  const QString uuid = tunnelKeyForIp(ip);
  if (uuid.isEmpty() || version.isEmpty() || !controlTargetValid(ip, uuid)) return;
  tunnelVersions_[uuid] = version;
  const QString phase = tunnelOtaPhases_.value(uuid);
  if (phase == QStringLiteral("version_check") || phase == QStringLiteral("unknown")) {
    tunnelOtaPhases_[uuid] = QStringLiteral("checked");
    tunnelOtaMessages_[uuid] = QStringLiteral("设备报告版本 %1，请与目标版本核对").arg(version);
    tunnelOtaWatchUntil_.remove(uuid);
  }
}

#include "ResidentRound.inc"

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
  const qint64 expected = qint64(trackingInterval(workSettings())) * robots.size();
  for (const auto& key : robots) {
    auto nav = navigation_.find(key);
    if (nav != navigation_.end()) {
      const int strategy = int(tunnelDevices_.value(key).trackingStrategy) + 4; // V2 strategy namespace
      nav->setExpectedPeriodMs(expected, strategy);
    }
  }
  tunnelRobotIndex_ %= robots.size();
  measureTunnelTarget(robots.at(tunnelRobotIndex_++), false);
}

void AppWindow::tracePosition(QString event, QJsonObject values)
{
  if (!uwbViewDebugEnabled_ || !projectDebugLog_) return;
  if (!debugNetworkBatch_.isEmpty() && values.value("section")!="availability")
    values["batch_id"] = debugNetworkBatch_;
  if (!debugMeasurementId_.isEmpty() && !values.contains("measurement_id") && values.value("section")!="availability") {
    values["measurement_id"] = debugMeasurementId_;
    if (!values.contains("target")) values["target"] = tunnelMeasuringKey_;
    if (!values.contains("round")) values["round"] = debugMeasurementRound_;
  }
  static const QSet<QString> decisions{"network_start","network_result","network_cancelled","network_applied","section_changed", "section_rejected", "side_review",
      "wall_constraint", "section_candidate", "section_no_fix", "anchor_confirmed", "anchor_cancelled", "position_expired", "position_online"};
  if (!decisions.contains(event)) {
    projectDebugLog_->record(event, values);
    return;
  }
  values["event"] = event;
  values["time"] = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
  values["project_id"] = projectId_;
  projectDebugLog_->record(event, values);
  if (sock_ && sock_->state()==QAbstractSocket::ConnectedState) {
    sendJson({{"kind","request"},{"id","tunnel-log-"+QUuid::createUuid().toString(QUuid::Id128)},
              {"action","log_tunnel_decision"},{"params",values}});
  }
}

void AppWindow::measureTunnelTarget(const QString& uuid, bool advancing, const QString& partner)
{
  if (tunnelMeasuring_ || uwbAutoSessionActive_ || calibrationSessionActive_ ||
      singleUwbMeasureWait_.active || !tunnelUuidUpdates_.isEmpty()) return;
  if (partner.isEmpty()) networkStatus_.remove(uuid);
  // Snapshot settings once for the entire measurement.
  QSettings fusion(workSettings(),QSettings::IniFormat);
  const auto positive = [&fusion](const QString& key, double fallback) {
    const double value = fusion.value(key, fallback).toDouble();
    return std::isfinite(value) && value > 0 ? value : fallback;
  };
  const double maximumResidualMeters = positive(QStringLiteral("Fusion/residual"), 0.5);
  const double maximumRepeatErrorMeters = positive(QStringLiteral("Fusion/repeat"), 0.75);
  const auto model=advancing && partner.isEmpty()?tunnel_forced::load(workSettings()):tunnel_forced::Config{};
  const bool freeStation=tunnel_forced::isFree(model,uuid);
  tunnel_forced::Axis axis;
  if (freeStation) tunnelFixes_.remove(uuid);
  if (model.enabled && !freeStation) {
    tunnelFixes_.remove(uuid);
    const auto issue=tunnel_forced::axisFor(model,forcedSites(tunnelDevices_,tunnelConflictingKeys_,tunnelDuplicateUuidKeys_),uuid,axis);
    if (!issue.isEmpty()) {
      tunnelMeasureMessages_[uuid]=issue;
      tunnelStatus_->setText(issue);
      QMessageBox::warning(this,tr("强制隧道"),issue);
      return;
    }
  }
  auto route=advancing && !model.enabled ? tunnelRouteState(uuid) : TunnelRouteState{};
  const double width=route.config.widthEnabled ? route.config.widthFor(uuid).width : 0;
  const qint64 startedMs = availabilityTimeMs();
  tunnel_geometry::Section section = advancing ? route.current : tunnelSection();
  if (model.enabled && !freeStation) {
    section.mode="forced"; section.id=QString("forced-%1").arg(axis.segment);
    section.forward=axis.u; section.across=tunnel_forced::right(axis.u);
  }
  QVector<QVector<RangeObservation>> roundRanges;
  QJsonArray surveyRanges;
  const bool pairOnly = !partner.isEmpty();
  QElapsedTimer elapsed;elapsed.start();
  const int period=trackingInterval(workSettings());
  const bool realtime = !advancing && !pairOnly && tunnelTrackedRobots_.contains(uuid);
  const auto missedBeforeRanging = [&] {
    auto nav=navigation_.find(uuid);
    if (realtime && nav!=navigation_.end()) nav->markMissedRound();
  };
  auto* status = pairOnly ? tunnelCommandStatus_ : tunnelStatus_;
  const auto showStatus = [this, status, uuid, pairOnly](const QString& text) {
    status->setText(text);
    if (!pairOnly) tunnelMeasureMessages_[uuid] = text;
  };
  if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState) {
    showStatus(QStringLiteral("上位机后端未连接。"));
    missedBeforeRanging();
    return;
  }
  const QString targetIp = tunnelOnlineIps_.value(uuid);
  const QString targetAddr = normalizeUuid6(ip_uuid_suffix_.value(targetIp));
  const auto target = tunnelDevices_.value(uuid);
  const bool robot = !advancing && !pairOnly;
  const bool allAnchors = robot && target.trackingStrategy == TunnelTrackingStrategy::AllAnchors;
  if (targetAddr.size() != 6 || targetIp.isEmpty() || !lastSensors_.contains(targetIp) || !projectAllows(targetIp) ||
      tunnelOtaBusy(uuid) || tunnelConflictingKeys_.contains(uuid) ||
      (!pairOnly && target.role != (advancing ? TunnelRole::AdvancingAnchor : TunnelRole::Robot))) {
    showStatus(QStringLiteral("设备离线、升级中或缺少可用的测距地址。"));
    missedBeforeRanging();
    return;
  }
  QVector<UwbDeviceEntry> devices{{targetIp, targetAddr}};
  QHash<QString, QString> keysByIp{{targetIp, uuid}};
  const bool manual = advancing && target.manualRanging;
  const bool automatic = advancing && !manual && !pairOnly;
  const auto measurementEpoch = projectEpoch_;
  const auto measurementCalibration = property("workspaceCalibrationVersion").toString();
  const QString selectionMode = manual ? "manual" : "auto";
  QJsonObject selection;
  if (pairOnly) {
    const QString ip = tunnelOnlineIps_.value(partner);
    const QString address = normalizeUuid6(ip_uuid_suffix_.value(ip));
    if (address.size() == 6 && lastSensors_.contains(ip) && projectAllows(ip) && !tunnelOtaBusy(partner)) {
      devices.push_back({ip, address});
    }
  } else if (manual) {
    const auto reject = [&](const QString& reason) {
      showStatus(reason);
      tracePosition("section_no_fix", {{"target", uuid}, {"section", section.id},
          {"selection_mode", selectionMode}, {"requested", QJsonArray::fromStringList(target.rangingAnchors)},
          {"reason", reason}});
    };
    if (target.rangingAnchors.size() < 3) {
      reject(tr("请在「设备及分工」为 %1 手动选择至少 3 台参考基站。").arg(uuid));
      return;
    }
    AnchorGeometry geometry;
    const auto origin = tunnelDevices_.value(target.rangingAnchors.first()).position;
    for (const auto& key : target.rangingAnchors) {
      const auto issue = rangingAnchorIssue(key);
      if (!issue.isEmpty()) {
        reject(tr("手动参考基站 %1 %2，请在「设备及分工」重新选站。").arg(key, issue));
        return;
      }
      const auto ip = tunnelOnlineIps_.value(key);
      devices.push_back({ip, normalizeUuid6(ip_uuid_suffix_.value(ip))});
      keysByIp.insert(ip, key);
      geometry.add(tunnelDevices_.value(key).position - origin);
    }
    if (!geometry.usable()) {
      reject(tr("手动参考基站重合或接近共线，请在「设备及分工」选择分布更分散的基站。"));
      return;
    }
  } else {
    const auto fix = tunnelFixes_.value(uuid);
    QVector<UwbDeviceEntry> online;
    for (auto it = tunnelOnlineIps_.cbegin(); it != tunnelOnlineIps_.cend(); ++it) {
      if (it.key() == uuid || !rangingAnchorIssue(it.key()).isEmpty()) continue;
      const QString shortId = normalizeUuid6(ip_uuid_suffix_.value(it.value()));
      online.push_back({it.value(), shortId});
      keysByIp.insert(it.value(), it.key());
    }
    const auto pointFor = [this, &keysByIp](const UwbDeviceEntry& device) {
      return tunnelDevices_.value(keysByIp.value(device.ip)).position;
    };
    if (advancing && (section.id.startsWith("exit-") || tunnel_selection::useLocalReferences(
            section.mode, section.walls[0].valid, section.walls[1].valid))) {
      const auto metadata = [this, &keysByIp](const UwbDeviceEntry& device) {
        const auto ref = tunnelDevices_.constFind(keysByIp.value(device.ip));
        return tunnel_selection::Reference{ref->position, ref->fixedAtMs,
                                           ref->role == TunnelRole::AdvancingAnchor};
      };
      const auto latest = tunnel_selection::sortLocal(
          online, metadata, target.confirmed ? &target.position : nullptr, targetAddr);
      selection["reference_strategy"] = target.confirmed ? "previous_position"
          : latest.isEmpty() ? "initial_centroid" : "uuid_neighbor";
      if (!latest.isEmpty()) selection["reference_origin_uuid6"] = latest;
    } else {
      std::stable_sort(online.begin(), online.end(), [advancing, &pointFor, &fix, &section](const auto& a, const auto& b) {
        const auto pa = pointFor(a);
        const auto pb = pointFor(b);
        if (advancing || fix.updatedMs == 0) {
          const double alongA=QPointF::dotProduct(pa,section.forward), alongB=QPointF::dotProduct(pb,section.forward);
          if (alongA==alongB) return a.uuid6<b.uuid6;
          return advancing ? alongA>alongB : alongA<alongB;
        }
        const auto distance = [&fix](const QPointF& position) {
          const auto delta = position - fix.position;
          return QPointF::dotProduct(delta, delta);
        };
        return distance(pa) < distance(pb);
      });
    }
    if (!allAnchors) tunnel_selection::improveGeometry(online, pointFor);
    devices += (allAnchors || automatic) ? online : online.mid(0, quickAnchorCount);
  }
  if (devices.size() < (pairOnly ? 2 : 4)) {
    showStatus(pairOnly ? QStringLiteral("等待两台设备上线并退出 OTA。")
        : QStringLiteral("%1 缺少至少 3 个在线参考基站。").arg(uuid));
    missedBeforeRanging();
    return;
  }
  QHash<quint16, int> addresses;
  for (const auto& ip : lastSensors_) {
    bool valid = false;
    const auto address = normalizeUuid6(ip_uuid_suffix_.value(ip)).right(4).toUShort(&valid, 16);
    if (valid) ++addresses[address];
  }
  for (int index = 0; index < devices.size(); ++index) {
    const auto& device = devices.at(index);
    const auto address = device.uuid6.right(4).toUShort(nullptr, 16);
    if (addresses.value(address) != 1) {
      if (automatic && index > quickAnchorCount) continue;
      showStatus(QStringLiteral("参与定位的设备存在重复的 UWB 短地址，请核对在线设备 UUID。"));
      missedBeforeRanging();
      return;
    }
  }

  tunnelMeasuring_ = true;
  tunnelMeasuringKey_ = uuid;
  tunnelRangeStage_ = QStringLiteral("准备测距");
  for (auto* button : tunnelOtaButtons_) button->setEnabled(false);
  refreshTunnelDeviceRows(tunnelDeviceRows_, QDateTime::currentMSecsSinceEpoch());
  QVector<int> stations;
  for (int i = 1; i < devices.size(); ++i)
    if (!automatic || addresses.value(devices.at(i).uuid6.right(4).toUShort(nullptr, 16)) == 1) stations << i;
  const auto initialSchedule = [&] {
    return buildAnchoredAutoUwbSchedule(0, automatic ? stations.mid(0, quickAnchorCount) : stations, {}, 1);
  };
  auto schedule = initialSchedule();
  const int repetitions = advancing ? tunnel_rounds::configuredCount() : 1;
  const int requiredRounds = advancing ? tunnel_rounds::required(repetitions) : 1;
  QMap<int, QString> referenceByGroup;
  QHash<int, QString> ipByGroup;
  const auto registerStation = [&](const AutoUwbScheduleItem& item) {
    const auto& ip = devices.at(item.targetIndex).ip;
    referenceByGroup.insert(item.group, pairOnly ? partner : keysByIp.value(ip));
    ipByGroup.insert(item.group, ip);
  };
  for (const auto& item : schedule) registerStation(item);
  QStringList attemptedReferences;
  const auto currentDevice = [&](const QString& key, const UwbDeviceEntry& entry) {
    const auto info = tunnelDevices_.value(key);
    if (info.positionExpired || info.lastExpiredMs >= startedMs || !rangingStationIssue(key).isEmpty() ||
        tunnelOnlineIps_.value(key) != entry.ip || tunnelKeyForIp(entry.ip) != key ||
        normalizeUuid6(ip_uuid_suffix_.value(entry.ip)) != entry.uuid6) return false;
    for (const auto& ip : lastSensors_)
      if (ip != entry.ip && normalizeUuid6(ip_uuid_suffix_.value(ip)).right(4) == entry.uuid6.right(4)) return false;
    return true;
  };
  debugMeasurementId_ = QUuid::createUuid().toString(QUuid::Id128);
  debugMeasurementRound_ = 0;
  if (advancing) {
    selection["selection_mode"] = selectionMode;
    selection["range_anchors"] = QJsonArray::fromStringList(referenceByGroup.values());
    if (manual) selection["requested"] = QJsonArray::fromStringList(target.rangingAnchors);
  }
  if (uwbViewDebugEnabled_) {
    QJsonArray selected;
    for (const auto& item : schedule) selected.append(QJsonObject{{"group", item.group},
        {"station", referenceByGroup.value(item.group)}, {"ip", ipByGroup.value(item.group)}});
    QJsonObject start{{"mode", pairOnly ? "pair" : advancing ? "advancing" : "robot"},
        {"rounds", repetitions}, {"required_rounds", requiredRounds}, {"target_z_m", target.height}, {"selected", selected},
        {"max_rmse_m", maximumResidualMeters}, {"max_repeat_error_m", maximumRepeatErrorMeters},
        {"wall_width_m", width}, {"calibration_version", property("workspaceCalibrationVersion").toString()}};
    for (auto it = selection.begin(); it != selection.end(); ++it) start.insert(it.key(), it.value());
    tracePosition("measurement_start", start);
  }
  const auto rangingStart = navigationNow();
  // A ranging round may process nested Qt events. Never fuse across a project,
  // calibration or device change, even if a replacement has the same IP.
  const auto rangingSessions = fastSessions_;
  const auto robotRoundCurrent = [&] {
    if (!robot) return true;
    if (measurementEpoch != projectEpoch_ ||
        measurementCalibration != property("workspaceCalibrationVersion").toString() ||
        (realtime && !tunnelTrackedRobots_.contains(uuid))) return false;
    for (const auto& device : devices) {
      const auto session = rangingSessions.value(device.ip);
      if (!session.isEmpty() && fastSessions_.value(device.ip) != session) return false;
      if (normalizeUuid6(ip_uuid_suffix_.value(device.ip)) != device.uuid6) return false;
    }
    return lastSensors_.contains(targetIp) && projectAllows(targetIp) &&
        tunnelKeyForIp(targetIp)==uuid && tunnelOnlineIps_.value(uuid)==targetIp &&
        !tunnelConflictingKeys_.contains(uuid) && !tunnelOtaBusy(uuid);
  };
  QVector<QPointF> positions;
  QStringList references;
  QString lastRoundDetails;
  QString summary;
  bool pairSucceeded = false;
  RoundEstimate best;
  QJsonArray roundResults, acceptedRoundIds;
  for (int round = 0; round < repetitions; ++round) {
    debugMeasurementRound_ = round + 1;
    if (automatic && round > 0) {
      schedule = initialSchedule();
      referenceByGroup.clear();
      ipByGroup.clear();
      for (const auto& item : schedule) registerStation(item);
    }
    const int plannedCount = schedule.size();
    const QString roundText = realtime
        ? QStringLiteral("%1 · %2").arg(uuid, !allAnchors ? QStringLiteral("四站快速定位") : QStringLiteral("全站扫描"))
        : QStringLiteral("%1 · 第 %2/%3 轮").arg(uuid).arg(round + 1).arg(repetitions);
    const auto completedText = roundResults.isEmpty() ? QString() : '\n' + roundResultsText(roundResults);
    status->setText(roundText + QStringLiteral(" · 准备测距") + completedText);
    QMap<int, QString> states;
    const auto rangeFeedback = [&, this](int group, const QString& state) {
      const QString reference = referenceByGroup.value(group);
      if (uwbViewDebugEnabled_) tracePosition("pair_progress", {{"group", group}, {"station", reference}, {"state", state}});
      const QString caption = group > plannedCount
          ? tr("换站补测 %1/%2").arg(group-plannedCount).arg(tunnel_link::supplementsPerRound)
          : QStringLiteral("测距 %1/%2").arg(group).arg(schedule.size());
      tunnelRangeStage_ = caption;
      const int row = tunnelDeviceRows_.indexOf(targetIp);
      if (row >= 0) {
        if (auto* cell = tunnelDevicesTable_->item(row, 2)) cell->setText(caption);
      }
      const QString current = QStringLiteral("%1 · %2 · %3").arg(caption, reference, state);
      states[group] = QStringLiteral("%1 %2").arg(reference, state);
      lastRoundDetails = states.values().join(QStringLiteral(" | "));
      status->setText(pairOnly ? roundText + QStringLiteral("\n") + current
                               : roundText + QStringLiteral(" · ") + caption + QStringLiteral("\n") + lastRoundDetails + completedText);
      if (!pairOnly) {
        tunnelMapRangeStatus_->setText(roundText + QStringLiteral("\n") + current);
        tunnelMapRangeStatus_->show();
      }
    };
    UwbSerialPairControl robotControl;
    robotControl.running = [&, this] {
      if (automatic && (measurementEpoch != projectEpoch_ ||
          measurementCalibration != property("workspaceCalibrationVersion").toString() ||
          !currentDevice(uuid, devices.first()))) return false;
      return (!realtime || tunnelTrackedRobots_.contains(uuid)) && projectAllows(targetIp) && tunnelOnlineIps_.value(uuid) == targetIp &&
          lastSensors_.contains(targetIp) && sock_ && sock_->state() == QAbstractSocket::ConnectedState &&
          !tunnelConflictingKeys_.contains(uuid) && !tunnelOtaBusy(uuid) && !calibrationSessionActive_;
    };
    robotControl.stationAvailable = [&, this](int group) {
      const auto reference = referenceByGroup.value(group);
      const auto ip = ipByGroup.value(group);
      if (automatic) return tunnelDevices_.value(reference).confirmed &&
          currentDevice(reference, devices.at(schedule.at(group-1).targetIndex));
      return projectAllows(ip) && lastSensors_.contains(ip) && tunnelOnlineIps_.value(reference) == ip &&
          tunnelDevices_.value(reference).confirmed && !tunnelConflictingKeys_.contains(reference) &&
          !tunnelOtaBusy(reference);
    };
    UwbAutoRunReport report;
    const qint64 roundStart = navigationNow();
    runAutoUwbRanging(devices, 4, false, false, false, schedule, roundText, 4, &report, rangeFeedback,
                      pairOnly ? nullptr : &robotControl);
    if (report.cancelled || !report.completed) {
      summary = QStringLiteral("测距中断");
      break;
    }
    if (manual) {
      for (const auto& item : schedule) {
        if (!robotControl.stationAvailable(item.group)) {
          summary = tr("手动参考基站 %1 已不可用，请重新选站。").arg(referenceByGroup.value(item.group));
          break;
        }
      }
      if (!summary.isEmpty()) break;
    }
    if (advancing && !robotControl.running()) {
      summary = tr("推进基站已离线或不可用，测距中断");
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
    if (automatic) {
      // Keep only the preference order between rounds. Every baseline used
      // for this solve must have a fresh observation in the current round.
      QVector<int> attempted, successful;
      for (int remaining = tunnel_link::supplementsPerRound; ; --remaining) {
        attempted.clear();
        successful.clear();
        QVector<QPointF> points;
        for (const auto& item : schedule) {
          attempted.append(item.targetIndex);
          const auto info = tunnelDevices_.value(referenceByGroup.value(item.group));
          if (!robotControl.stationAvailable(item.group) ||
              !tunnel_link::validDistance(report.rangesByGroup.value(item.group), info.height-target.height)) continue;
          successful.append(item.targetIndex);
          points.append(info.position);
        }
        if (!remaining || points.size()+remaining < 3 || !tunnel_link::needsSupplement(points)) break;
        QVector<int> eligible;
        QVector<QPointF> candidates;
        for (int index : stations) {
          if (attempted.contains(index)) continue;
          const auto& entry = devices.at(index);
          const auto key = keysByIp.value(entry.ip);
          const auto info = tunnelDevices_.value(key);
          if (!info.confirmed || !currentDevice(key, entry)) continue;
          eligible.append(index);
          candidates.append(info.position);
        }
        const int choice = tunnel_link::chooseBackup(points, candidates);
        if (choice < 0 || points.size()+eligible.size() < 3) break;
        const AutoUwbScheduleItem extra{1, int(schedule.size()+1), 0, eligible.at(choice), 4};
        schedule.append(extra);
        registerStation(extra);
        tracePosition("reference_supplement", {{"group",extra.group},{"station",referenceByGroup.value(extra.group)},
            {"valid_before",points.size()},{"reason",points.size()<3 ? "missing_ranges" : "poor_geometry"}});
        UwbAutoRunReport supplement;
        runAutoUwbRanging(devices,4,false,false,false,{extra},roundText+tr(" · 换站补测"),4,
                          &supplement,rangeFeedback,&robotControl);
        if (supplement.cancelled || !supplement.completed || !robotControl.running()) {
          summary = tr("换站补测中断");
          break;
        }
        if (supplement.rangesByGroup.contains(extra.group)) {
          report.rangesByGroup.insert(extra.group,supplement.rangesByGroup.value(extra.group));
          report.originalByGroup.insert(extra.group,supplement.originalByGroup.value(extra.group));
          report.rangeTimeByGroup.insert(extra.group,supplement.rangeTimeByGroup.value(extra.group));
        }
      }
      if (!summary.isEmpty()) break;
      stations = tunnel_link::nextOrder(stations,attempted,successful);
      for (const auto& key : referenceByGroup)
        if (!attemptedReferences.contains(key)) attemptedReferences.append(key);
      selection["range_anchors"] = QJsonArray::fromStringList(attemptedReferences);
    }
    QVector<RangeObservation> ranges;
    QJsonArray roundObservations;
    QStringList used;
    const qint64 roundEnd = navigationNow();
    qint64 receivedOffsetSum = 0;
    qint64 firstRangeMs = roundEnd;
    int timedCount = 0;
    for (const auto& pair : schedule) {
      const QString key = referenceByGroup.value(pair.group);
      const auto info = tunnelDevices_.value(key);
      const auto value = report.rangesByGroup.constFind(pair.group);
      const bool received = value != report.rangesByGroup.cend();
      const double distance = received ? value.value() : 0;
      const qint64 receivedMs = report.rangeTimeByGroup.value(pair.group);
      const bool inRound = receivedMs >= roundStart && receivedMs <= roundEnd;
      const double dz = info.height - target.height;
      QString skip;
      if (!robotControl.stationAvailable(pair.group)) skip = "station_unavailable";
      else if (!received) skip = "no_result";
      else if (!std::isfinite(distance) || distance <= std::abs(dz)) skip = "invalid_distance_or_height";
      if (uwbViewDebugEnabled_) {
        QJsonObject obs{{"group", pair.group}, {"station", key}, {"anchor_x_m", info.position.x()},
            {"anchor_y_m", info.position.y()}, {"anchor_z_m", info.height}, {"target_z_m", target.height},
            {"dz_m", dz}, {"source", "uwb_v2.distance"},
            {"used", skip.isEmpty()}, {"skip_reason", skip}};
        if (received) {
          obs["distance_m"] = distance;
          obs["navigation_received_ms"] = receivedMs;
          obs["received_in_round"] = inRound;
        }
        if (skip.isEmpty()) obs["horizontal_squared_m2"] = distance * distance - dz * dz;
        tracePosition("observation", obs);
      }
      if (!skip.isEmpty()) continue;
      ranges.push_back({info.position, dz, distance});
      if (inRound) {
        receivedOffsetSum += receivedMs-roundStart;
        firstRangeMs = std::min(firstRangeMs,receivedMs);
        ++timedCount;
      }
      if (advancing) roundObservations.append(QJsonObject{{"station",key},{"round",round+1},
          {"original",report.originalByGroup.value(pair.group)},{"distance_m",distance},{"anchor_z_m",info.height},{"anchor_fixed_ms",info.fixedAtMs},
          {"anchor_x_m",info.position.x()},{"anchor_y_m",info.position.y()}});
      used << key;
    }
    QPointF position;
    double residual = 0;
    QJsonObject equations;
    const bool solved = solvePlanarPosition(ranges, position, residual,
                                            uwbViewDebugEnabled_ ? &equations : nullptr, advancing);
    const bool passed = solved && residual <= maximumResidualMeters;
    if (solved && (!best.number || residual < best.rmse)) {
      const qint64 receivedMean = timedCount && timedCount==ranges.size()
          ? roundStart + receivedOffsetSum/timedCount : 0;
      best = {round+1, position, residual, receivedMean, int(ranges.size()), timedCount,
              receivedMean ? firstRangeMs : roundStart};
    }
    if (advancing) {
      QJsonObject result{{"round",round+1},{"pass",passed},{"reference_count",ranges.size()}};
      if (automatic) {
        result["attempted_anchors"] = QJsonArray::fromStringList(referenceByGroup.values());
        result["used_anchors"] = QJsonArray::fromStringList(used);
        result["supplement_count"] = schedule.size()-plannedCount;
      }
      if (solved) {
        result["rmse_m"] = residual;
        result["x_m"] = position.x();
        result["y_m"] = position.y();
      }
      roundResults.append(result);
    }
    if (uwbViewDebugEnabled_) {
      equations["method"] = advancing ? "height_corrected_planar_slant_gauss_newton"
                                      : "height_corrected_planar_linear_least_squares";
      equations["anchors_in_order"] = QJsonArray::fromStringList(used);
      equations["solved"] = solved;
      equations["pass"] = passed;
      equations["max_rmse_m"] = maximumResidualMeters;
      if (solved) {
        equations["x_m"] = position.x();
        equations["y_m"] = position.y();
        equations["range_rmse_m"] = residual;
        QJsonArray errors;
        for (const auto& r : ranges) {
          const auto delta = position - r.anchor;
          errors.append(std::hypot(delta.x(), delta.y(), r.heightDifference) - r.distance);
        }
        equations["predicted_minus_measured_m"] = errors;
      }
      tracePosition("planar_solve", equations);
    }
    if (advancing && !passed) continue;
    if (!solved) {
      summary = QStringLiteral("有效参考站 %1 个，距离不足或几何条件不满足").arg(ranges.size());
      break;
    }
    if (residual > maximumResidualMeters) {
      summary = QStringLiteral("残差 %1 m，超过 %2 m 限值").arg(residual, 0, 'f', 2).arg(maximumResidualMeters);
      break;
    }
    if (advancing) {
      acceptedRoundIds.append(round+1);
      roundRanges << ranges;
      for (const auto& observation : roundObservations) surveyRanges.append(observation);
    }
    positions << position;
    for (const auto& anchor : used) if (!references.contains(anchor)) references << anchor;
  }
  if (robot && !robotRoundCurrent()) {
    positions.clear();
    summary = tr("设备、跟踪或工程配置已变更，已丢弃本轮测距");
  }
  bool positionAccepted = false;
  QJsonObject decision;
  if (advancing) {
    decision = {{"rounds",repetitions},{"required_rounds",requiredRounds},{"max_rmse_m",maximumResidualMeters},
                {"accepted_rounds",positions.size()},{"accepted_round_ids",acceptedRoundIds},{"round_results",roundResults}};
    for (auto it = selection.begin(); it != selection.end(); ++it) decision.insert(it.key(), it.value());
    if (roundResults.size()==repetitions && positions.size()<requiredRounds)
      summary = tr("合格轮次不足，请重新测量");
  }
  const bool completed = advancing ? roundResults.size()==repetitions : !positions.isEmpty();
  if (!pairOnly && completed && positions.size() >= requiredRounds) {
    QPointF mean;
    for (const auto& point : positions) mean += point;
    mean /= positions.size();
    const bool repeatsAgree = std::all_of(positions.cbegin(), positions.cend(), [mean, maximumRepeatErrorMeters](const QPointF& point) {
      return std::hypot(point.x() - mean.x(), point.y() - mean.y()) <= maximumRepeatErrorMeters;
    });
    if (uwbViewDebugEnabled_) {
      QJsonArray deviations;
      for (const auto& point : positions) deviations.append(std::hypot(point.x()-mean.x(), point.y()-mean.y()));
      tracePosition("repeat_check", {{"mean_x_m", mean.x()}, {"mean_y_m", mean.y()}, {"deviations_m", deviations},
          {"accepted_round_ids",acceptedRoundIds},
          {"max_repeat_error_m", maximumRepeatErrorMeters}, {"pass", repeatsAgree}});
    }
    const auto worstResidual=[&](QPointF p) {
      double worst=0;
      for (const auto& ranges:roundRanges) worst=std::max(worst,rangeResidual(ranges,p));
      return worst;
    };
    QPointF strictPoint;
    QString failure;
    if (model.enabled && !freeStation && repeatsAgree) {
      failure=tunnel_forced::solve(axis,uuid,best.position,target.height,surveyRanges,acceptedRoundIds,maximumResidualMeters,strictPoint);
      if (failure.isEmpty() && !(worstResidual(strictPoint)<=maximumResidualMeters)) failure=tr("强制点跨轮残差超限，请核对侧别、宽度和交点后复测。");
    }
    if (!failure.isEmpty()) {
      summary=tr("强制隧道 · ")+failure;
    } else if (advancing && worstResidual(best.position)>maximumResidualMeters) {
      summary=tr("初算点跨轮残差超限，请重新测量");
    } else if (repeatsAgree) {
      positionAccepted = true;
      tunnelDevices_[uuid].hiddenOnMap = false;
      auto& fix = tunnelFixes_[uuid];
      fix.startedMs = startedMs;
      fix.position = best.position;
      fix.residual = best.rmse;
      fix.references = references;
      fix.updatedMs = QDateTime::currentMSecsSinceEpoch();
      if (freeStation) {
        fix.rawPosition=best.position;
        fix.hasWall=fix.applyWall=false;
        fix.wallReferences.clear();
        fix.wallNote=tr("自由基站 · 不受隧道约束");
        fix.measurementId=debugMeasurementId_;
        decision["forced_config"]=QString::fromUtf8(tunnel_forced::encode(model));
        decision["mode"]="free"; decision["constraint_mode"]=tr("自由基站");
        decision["free_rmse_m"]=worstResidual(best.position); decision["selected_round"]=best.number;
        decision["target_z_m"]=target.height; decision["measurement_id"]=debugMeasurementId_;
        fix.survey=decision; fix.survey["observations"]=surveyRanges;
      } else if (model.enabled) {
        fix.position=fix.wallPoint=strictPoint;
        fix.rawPosition=best.position;
        fix.hasWall=fix.applyWall=true;
        fix.wallReferences=axis.refs;
        fix.measurementId=debugMeasurementId_;
        fix.residual=worstResidual(strictPoint);
        fix.segment=section.id;
        fix.wallNote=tr("强制隧道 · 第 %1 段 · %2").arg(axis.segment).arg(model.sides[uuid]?tr("右侧"):tr("左侧"));
        decision["forced_config"]=QString::fromUtf8(tunnel_forced::encode(model));
        decision["section"]=section.id; decision["mode"]=section.mode;
        decision["constraint_mode"]=tr("强制隧道"); decision["selected_round"]=best.number;
        decision["candidate_wall"]=true; decision["used_width"]=true;
        decision["free_rmse_m"]=worstResidual(best.position); decision["candidate_rmse_m"]=fix.residual;
        decision["correction_m"]=QLineF(best.position,strictPoint).length();
        decision["raw_x_m"]=best.position.x(); decision["raw_y_m"]=best.position.y();
        decision["target_z_m"]=target.height; decision["measurement_id"]=debugMeasurementId_;
        fix.survey=decision; fix.survey["observations"]=surveyRanges;
      } else if (advancing) {
        route.samples[uuid].point=best.position;
        auto local=tunnel_route::analyze(route.config,route.base,route.samples).value(uuid);
        if ((route.config.lineEnabled || route.config.widthEnabled) &&
            local.side==tunnel_route::Unknown && target.routeSide==tunnel_route::Unknown &&
            local.section.walls[0].valid && local.section.walls[1].valid) {
          bool ok=false;
          const QStringList options{tr("保留初算点"),tr("左侧"),tr("右侧")};
          const auto choice=QInputDialog::getItem(this,tr("核对推进站侧别"),tr("左右距离接近，请核对现场侧别。"),
                                                  options,0,false,&ok);
          if (ok && options.indexOf(choice)>0) {
            route.samples[uuid].side=options.indexOf(choice)-1;
            local=tunnel_route::analyze(route.config,route.base,route.samples).value(uuid);
          }
        }
        section=local.section;
        decision["selected_round"] = best.number;
        fix.rawPosition = best.position;
        fix.measurementId = debugMeasurementId_;
        fix.survey = decision;
        fix.survey["measurement_id"] = debugMeasurementId_;
        fix.survey["section"] = section.id;
        fix.survey["mode"] = section.mode;
        fix.survey["raw_x_m"]=best.position.x();
        fix.survey["raw_y_m"]=best.position.y();
        fix.survey["heading_deg"]=section.heading;
        fix.survey["route_side"]=local.side;
        fix.survey["route_warning"]=local.warning;
        fix.survey["target_z_m"] = target.height;
        fix.survey["observations"] = surveyRanges;
        fix.residualIncreased = false;
        fix.wallDeviation = 0;
        fix.segment = section.id;
        fix.hasWall = false;
        fix.applyWall = false;
        fix.wallReferences.clear();
        const auto& cfg=route.config;
        const bool snap=local.canSnap(cfg);
        const auto raw=fix.rawPosition;
        const auto before=worstResidual(raw);
        fix.residual=before;
        fix.wallPoint=raw;
        fix.wallNote=local.status(cfg);
        QString fallback;
        if (snap) {
          const auto& wall=section.walls[local.side];
          fix.wallPoint=section.project(local.side,raw);
          fix.wallReferences=wall.anchors;
          fix.wallDeviation=local.deviation;
          fix.survey["side"]=local.side?"right":"left";
          fix.survey["line_dx"]=wall.tangent.x();
          fix.survey["line_dy"]=wall.tangent.y();
          fix.survey["wall_refs"]=QJsonArray::fromStringList(wall.anchors);
        } else if (local.band.weight>0 && std::abs(local.band.excess(raw))>1e-8) {
          // Fit the selected round with fixed controls and two free coordinates.
          // All accepted rounds independently check the candidate below.
          tunnel_network::Stations stations;
          stations[uuid]={raw,{},target.height,false,local.band};
          QVector<tunnel_network::Range> edges;
          for (const auto& entry:surveyRanges) {
            const auto o=entry.toObject();
            if (o["round"].toInt()!=best.number) continue;
            const auto ref=o["station"].toString();
            stations[ref]={{o["anchor_x_m"].toDouble(),o["anchor_y_m"].toDouble()},
                           {},o["anchor_z_m"].toDouble(),true};
            edges.append({uuid,ref,o["distance_m"].toDouble()});
          }
          const auto result=tunnel_network::optimize(stations,edges,maximumResidualMeters).value(uuid);
          if (result.accepted) fix.wallPoint=result.position;
          else fallback=result.reason.isEmpty()?tr("宽度优化失败"):result.reason;
        }
        const double after=worstResidual(fix.wallPoint);
        if (fallback.isEmpty()) fallback=local.rejection(raw,fix.wallPoint,snap,before,after,maximumResidualMeters);
        fix.hasWall=snap || QLineF(raw,fix.wallPoint).length()>1e-8;
        fix.applyWall=fix.hasWall && fallback.isEmpty();
        if (fix.applyWall) {
          fix.position=fix.wallPoint;
          fix.residual=after;
          fix.wallReferences+=local.band.references;
          fix.wallReferences.removeDuplicates();
        } else {
          fix.wallReferences.clear();
          if (!fallback.isEmpty()) fix.wallNote+=" · "+fallback+tr("，保留初算点");
        }
        auto info=local.record(cfg,raw,fix.wallPoint,snap,before,after,fallback);
        for (auto it=info.begin();it!=info.end();++it) {
          fix.survey[it.key()]=it.value();
          decision[it.key()]=it.value();
        }
        info["section"]=section.id;
        info["side"]=fix.survey["side"];
        info["anchors"]=fix.survey["wall_refs"];
        info["heading_deg"]=section.heading;
        tracePosition("wall_constraint",info);
      }
      if (!advancing) {
        // Use the selected solution's own ranges, even when later repeats finished much later.
        auto nav=navigation_.find(uuid);
        if (nav!=navigation_.end() && nav->active() && rangingStart>=nav->started) {
          const auto finished = navigationNow();
          const bool timed = best.receivedMeanMs>=rangingStart && best.receivedMeanMs<=finished;
          const auto observationMs = timed ? best.receivedMeanMs : rangingStart + (finished-rangingStart)/2;
          const auto previousCorrection = nav->corrected;
          nav->observe(fix.position, fix.residual, observationMs, finished, realtime, best.firstRangeMs);
          if (uwbViewDebugEnabled_) {
            tracePosition("navigation_observation", {
                {"round",best.number},{"target",uuid},{"used_stations",best.usedCount},
                {"timed_stations",best.timedCount},{"time_source",timed ? "mean_ui_receive" : "ranging_midpoint"},
                {"observation_ms",observationMs},{"first_range_ms",best.firstRangeMs},{"age_ms",finished-observationMs},
                {"x_m",fix.position.x()},{"y_m",fix.position.y()},{"rmse_m",fix.residual},
                {"corrected_now",nav->corrected==observationMs && nav->corrected!=previousCorrection},
                {"candidate",nav->pendingMs==observationMs},{"last_correction_ms",nav->corrected},
                {"last_measurement_ms",nav->measuredMs},{"heading_valid",nav->headingValid(finished)},
                {"status",nav->status(finished)}});
          }
        }
        fix.history << mean;
        if (fix.history.size() > 120) fix.history.removeFirst();
      }
      summary = QStringLiteral("%1：X %2 m / Y %3 m · 残差 %4 m · 参考 %5%6")
          .arg(uuid).arg(fix.position.x(), 0, 'f', 2).arg(fix.position.y(), 0, 'f', 2)
          .arg(fix.residual, 0, 'f', 2).arg(references.join(QStringLiteral("、")),
               advancing ? QStringLiteral(" · 等待确认") : references.size() == 3 ? QStringLiteral(" · 三站定位") : QString());
      if (advancing) {
        summary += " · " + fix.wallNote;
        decision["note"] = fix.wallNote;
        decision["raw_x_m"] = fix.rawPosition.x();
        decision["raw_y_m"] = fix.rawPosition.y();
        decision["x_m"] = fix.position.x();
        decision["y_m"] = fix.position.y();
      }
    } else {
      summary = tr("合格轮次间坐标偏差过大，请重新测量");
    }
  }
  if (advancing) {
    decision["section"] = section.id;
    decision["mode"] = section.mode;
    if (!positionAccepted) {
      tunnelFixes_.remove(uuid);
      decision["reason"] = summary;
      summary = uuid + " · " + summary;
      if (best.number) {
        summary += tr("\n仅预览 · 第%1轮 X %2 m / Y %3 m").arg(best.number)
            .arg(best.position.x(),0,'f',3).arg(best.position.y(),0,'f',3);
        decision["preview_round"] = best.number;
      }
    }
    summary += '\n' + roundDecisionText(decision);
    tracePosition(positionAccepted ? "section_candidate" : "section_no_fix", decision);
  }
  if (uwbViewDebugEnabled_) {
    decision["accepted"] = pairOnly ? pairSucceeded : positionAccepted;
    decision["status"] = summary;
    decision["elapsed_ms"] = elapsed.elapsed();
    decision["accepted_rounds"] = positions.size();
    tracePosition("measurement_end", decision);
  }
  debugMeasurementId_.clear();
  debugMeasurementRound_ = 0;
  if (robot && realtime && !positionAccepted) {
    auto nav = navigation_.find(uuid);
    if (nav != navigation_.end() && nav->active() && rangingStart>=nav->started) nav->markMissedRound();
  }
  tunnelMeasuring_ = false;
  tunnelMeasuringKey_.clear();
  tunnelRangeStage_.clear();
  tunnelMapRangeStatus_->hide();
  for (auto* button : tunnelOtaButtons_) button->setEnabled(true);
  if (!lastRoundDetails.isEmpty() && (!pairOnly || !pairSucceeded)) {
    summary += QStringLiteral("\n") + lastRoundDetails;
  }
  showStatus(summary);
  refreshTunnelDevices();
  renderTunnelMap(advancing && positionAccepted);
  if(realtime && tunnelTrackingTimer_->isActive() && !tunnelTrackedRobots_.isEmpty()){
    fastScheduled_=true;
    tunnelTrackingTimer_->start(int(std::max<qint64>(0,period-elapsed.elapsed())));
  }
}

#include "FusionStations.inc"
#include "FusionOperations.inc"
#include "TunnelNetworkDialog.inc"
#include "RangeJointDialog.inc"
