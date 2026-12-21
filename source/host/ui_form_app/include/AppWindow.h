#pragma once
#include <QListWidget>
#include "RobotNavigation.h"
#include <QDialog>
#include <QMainWindow>
#include <QTcpSocket>
#include <QJsonObject>
#include <QJsonDocument>
#include <QTimer>
#include <QDateTime>
#include <QHash>
#include <QSet>
#include <QQueue>
#include <QMap>
#include <QPointer>
#include <QStringList>
#include <QUrl>
#include <QVector>
#include <QPoint>
#include <map>
#include <functional>
#include <optional>
#include <vector>
#include <utility>
#include <cstdint>
#include <QPointF>
#include "AgentToolHost.h"
#include "waveform_plot_helper_light.h"
#include "PositionXyPage.h"
#include "form_edge.h" // Ui_MainWindow
class OtaDialog;
class SdUploadDialog;
class AgentClient;
class AgentDockWidget;
class AgentToolExecutor;
class QLabel;
class QCheckBox;
class QDialog;
class QEvent;
class QCloseEvent;
class QEventLoop;
class QMessageBox;
class QMouseEvent;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QProcess;
class QPluginLoader;
class QScrollArea;
class QTableWidget;
class QTextBrowser;
class QTextTable;
class QWidget;
class IUwbApp;
class UwbView;
class ProjectDebugLog;
class TunnelMapZoom;
class SystemFilePlotHostPage;
class DeviceSettingsPanel;

class AppWindow : public QMainWindow, public AgentToolHost {
  Q_OBJECT
public:
  AppWindow(QWidget* parent=nullptr);
  ~AppWindow() override;

  QJsonObject agentGetOnlineDevices(bool refreshFirst = false);
  QJsonObject agentResolveUiWorkflow(const QJsonObject& args) const;
  QJsonObject agentInspectUiAction(const QJsonObject& args) const;
  QJsonObject agentExecuteUiAction(const QJsonObject& args);
  QJsonObject agentSendAtTemplate(const QJsonObject& args);
  QJsonObject agentRunSensorCollectionCycleTest(const QJsonObject& args);
  QJsonObject agentGetSensorCollectionStatus(bool refreshFirst = false) const;
  QJsonObject agentControlSensorCollection(const QJsonObject& args);
  QJsonObject agentQuerySensorBattery(const QJsonObject& args);
  QJsonObject agentGetKnownBaseStationsTool() const;
  QJsonObject agentGetRecentLogs(int maxLines = 40) const;
  QJsonObject agentPreviewAutoUwbMeasure(const QJsonObject& args) const;
  QJsonObject agentStartAutoUwbMeasure(const QJsonObject& args);
  QJsonObject agentGetAutoUwbSessionState() const;

protected:
  bool eventFilter(QObject* watched, QEvent* event) override;
  void closeEvent(QCloseEvent* event) override;

private slots:
  void doConnect();
  void onConnected();
  void onDisconnected();
  void onReadyRead();
  void onErrorOccurred(QAbstractSocket::SocketError);
  void sendHello();
  void requestList();
  void onSyncDevs();
  void onChooseCmdTemplate();
  void onSendAll();
  void onSendOne();
  void onUdpBrod();
  void onServerManageClicked();
  void onServerStatusClicked();
  void onServerLogsClicked();
  void onDownloadServerDataClicked();
  void onSetSampleRateClicked();
  void onSetGainClicked();
  void onSetSleepClicked();
  void onSetOffsetClicked();
  void onLedFlashClicked();
  void onSendOtaClicked();
  void onOtaFlashClicked();
  void onSaveDataClicked();
  // WIFI 管理新增四个按钮
  void onChangeParaClicked();
  void onRequestVersionClicked();
  void onPushButton6Clicked();
  void onPpsTimeClicked();
  void onPollConfigurationClicked();
  void onCancelPollClicked();
  void onChangeSsidClicked();
  void onSendConfigClicked();
  void onSelectAllParaClicked();
  void onSelectConditionClicked();
  void onSetCsvClicked();
  void onChooseUuidClicked();
  void onUuidRequestClicked();
  void onSetUuidClicked();
  void onSendUwbClicked();
  void onHammerModeClicked();
  void onCalibrationModeClicked();
  void onScanModeClicked();
  void onConditionPrevClicked();
  void onConditionNextClicked();
  void openIpPicker2AndApply();
  void onToggleDataIncoming();
  void onDeviceStatusAnchorClicked(const QUrl& url);
  // 自动增益调节模式
  void onAdjustmentModeClicked();
  void onModifyTriggerClicked();
  void onChooseXyClicked();
  void onDrawXyClicked();
  void onResetXyClicked();

private:
  friend class AgentToolExecutor;

  struct UwbBaseStationConfig;

  void initializeAgentPanel();
  void applyNativeQtStyle(bool enabled);
  void initializeSystemFilePlotHostPage();
  void initializeUwbPluginTab();
  void loadUwbPluginTab();
  bool setupUwbViewTab();
  bool applyUwbViewConfig();
  QJsonObject buildUwbConfigPayload() const;
  void sendUwbConfigToCloud(bool quiet = true);
  QJsonObject buildUwbRangePayload(quint32 selfAddr, quint32 targetAddr, double distance, qint64 sourceTimestampMs) const;
  void sendUwbRangeToCloud(quint32 selfAddr, quint32 targetAddr, double distance, qint64 sourceTimestampMs);
  void sendUwbCloudPayloadReliable(QJsonObject payload, const QString& messageId, const QString& kind, bool quiet = true);
  void flushPendingUwbCloudMessages();
  bool handleUwbCloudControlPayload(const QJsonObject& envelope, const QJsonObject& payload);
  void feedUwbRangeToView(quint32 selfAddr, quint32 targetAddr, double distance,
                          qint64 sourceTimestampMs = 0, quint32 channel = 0);
  void flushUwbViewRangeQueue();
  void rebuildUwbViewRangeQueueIndex();
  void clearUwbViewRuntimeBuffers();
  void beginUwbViewRangeSession(const QString& reason);
  void feedUwbCoordinatesToView(const QJsonObject& payload);
  void archiveUwbRawRange(quint32 selfAddr,
                          quint32 targetAddr,
                          double rawDistance,
                          double finalDistance,
                          int measureChannel,
                          qint64 sourceTimestampMs,
                          const QString& sourceMode,
                          const QString& sourceIp = QString());
  void archiveCalibrationMeasurement(int testGroup,
                                     const QString& uuid6,
                                     double measuredDistanceMeters,
                                     double trueDistanceMeters);
  void loadCalibrationArchiveMeasurements();
  void archiveUwbCoordinateSnapshot(const QJsonObject& payload, const QString& sourceMode);
  void syncUwbHammerPointFromPositionCsv(bool quiet = true);
  void locateUwbHammerPoint(const QString& uuid6);
  void syncUwbViewOnlineDevices();
  QWidget* createUwbIsolatedProcessPage(const QString& exePath);
  void stopUwbIsolatedProcess();
  void onAgentToolCallRequested(const QString& callId, const QString& toolName, const QJsonObject& args);
  void handleAppAboutToQuit();
  void processPendingSocketMessages();
  void recoverControlStream(const QString& reason, const QByteArray& sample = QByteArray());
  void resetConnectionRuntimeState(const QString& reason);
  void updateConnectionBadges(const QString& text, const QString& state);
  QString connectionModeStatusText(const QString& statusText) const;
  void rememberBackendHost(const QString& host);
  void configureCloudGatewayModeFromArguments();
  void sendCloudLogin();
  void handleCloudEnvelope(const QJsonObject& envelope, bool* consumed);
  void sendCloudGatewayEnvelope(const QJsonObject& envelope);
  void sendCloudDeliveryAck(const QJsonObject& envelope, const QString& defaultHop);
  void sendLocalBackendDeliveryAck(const QJsonObject& payload);
  void requestCloudBoardList();
  void requestCloudStatusReport(bool quiet = true);
  void handleCloudStatusReportSnapshot(const QJsonObject& envelope);
  void updateCloudBoardList(const QJsonArray& boards, bool allowAutoSelect = true);
  bool selectCloudBoard(const QString& boardId, bool notify = true);
  QJsonObject currentCloudBoardObject(const QJsonArray& boards) const;
  void showServerStatusDialog(const QJsonObject& envelope);
  void showServerLogsDialog(const QJsonObject& envelope);
  void sendServiceAction(const QString& target, const QString& action);
  void showServiceActionResult(const QJsonObject& envelope);
  void handleServerDataFiles(const QJsonObject& envelope);
  void handleServerDataChunk(const QJsonObject& envelope);
  void requestNextServerDataChunk();
  void flushPendingMainLog();
  void enqueueStatusLineForUi(const QString& line);
  void flushStatusLinesForUi();
  void appendUwbLog(const QString& s, bool withTimestamp = false);
  void appendUwbAutoScopedLog(const QString& s, bool withTimestamp = false);
  void extendAgentFeedbackMirrorWindow(int ms = 30000);
  void mirrorAgentFeedbackLine(const QString& text, bool force = false);
  void scheduleAlarmUiRefresh();
  void scheduleDeviceStatsUiRefresh();
  void recordDeviceEventLog(const QString& eventType, const QString& displayText);
  void flushDeviceEventLogs();
  void updateDeviceStatsOverview(int totalDeviceCount, int onlineDeviceCount, int registeredUuidCount, qint64 packetCount, qint64 rxBytes);
  void refreshDeviceStatsLiveDuration();
  void renderDeviceStatsDetail();
  void updateAlarmOverview();
  void renderAlarmDetail();
  void appendAlarmRecord(const QString& uuidOrDevice, const QString& time, const QString& message);
  void appendSensorStatusCsvRow(const QJsonObject& data);
  void flushPendingSensorStatusCsvRows();
  void exportPendingSensorStatusXlsx();
  void clearUiRuntimeWaveCache(bool recreateDir);
  QStringList effectiveKnownBaseStationUuids() const;
  QVector<UwbBaseStationConfig> effectiveKnownBaseStations() const;
  QString deviceWaveCacheFilePath(const QString& ip, const QString& uuid6 = QString()) const;
  void appendWaveCacheFrame(const QString& ip,
                            const QString& uuid6,
                            quint64 timestampUs,
                            int bitDepth,
                            const QByteArray& rawPayload,
                            quint32 packetTimeMs,
                            quint32 samplesEffective);
  void saveFilteredRealtimeDat();
  void flushPendingWaveCacheWrites();
  void openWaveFilesWithSystemPlot(const QStringList& files);
  void showDeviceWaveHistory(const QString& ip, const QString& uuid6 = QString());
  void maybePromptOtaFlashAfterUpload();
  void triggerOtaSdFlashForTargets(const QStringList& targets, int slot, bool useBroadcastRequest);
  void resetOtaUploadSession(const QStringList& targets);
  void refreshOtaOverallProgress();
  void startNextOtaUploadBatch();
  void resendOtaToTarget(const QString& ip);
  void enqueueOtaResends(const QStringList& ips);
  void dispatchNextOtaResend();

  struct CachedDeviceStatsRow {
    QString ip;
    QString uuid6;
    QString connectedAtText;
    double onlineDurationSec = 0.0;
    qint64 datPackets = 0;
    qint64 rxBytes = 0;
    qint64 batteryMv = -1;
    double estimatedRuntimeHours = -1.0;
    bool connected = false;
  };

  struct DeviceStatsRowWidgets {
    QTableWidgetItem* serialItem = nullptr;
    QTableWidgetItem* statusItem = nullptr;
    QTableWidgetItem* uuidItem = nullptr;
    QTableWidgetItem* ipItem = nullptr;
    QTableWidgetItem* connectedAtItem = nullptr;
    QTableWidgetItem* durationItem = nullptr;
    QWidget* batteryCell = nullptr;
    QProgressBar* batteryBar = nullptr;
    QLabel* batteryLabel = nullptr;
    QWidget* sampleCell = nullptr;
    QLabel* sampleLabel = nullptr;
    QPushButton* historyButton = nullptr;
  };

  struct PositionStatusSnapshot {
    QString ip;
    QString uuid6;
    QString timeText;
    qint64 batteryMv = -1;
    int gain = 0;
    int isSampling = -1;
    quint32 stateWord = 0;
    bool hasStateWord = false;
    QString phase;
    QString acquisition;
    QString network;
    QString timeSync;
    QString storage;
    QString ota;
    QString power;
    QString uwb;
    bool outputSd = false;
    bool outputTcp = false;
    bool hasFault = false;
  };

  QString deviceStatsStableKey(const QString& ip, const QString& uuid6) const;
  CachedDeviceStatsRow& upsertCachedDeviceStatsRow(const QString& ip, const QString& uuid6);

  struct UwbDeviceEntry {
    QString ip;
    QString uuid6;
  };

  struct UwbBaseStationConfig {
    QString uuid6;
    double x = 0.0;
    double y = 0.0;
  };

  enum class TunnelRole { Robot, InitialAnchor, AdvancingAnchor, Unknown };
  enum class TunnelTrackingStrategy { FourAnchors, AllAnchors };

  enum TunnelLayer { CurrentMap = 0, ManualMap = 1, HistoryMap = 2, RemeasuredMap = 4 };
  struct NetworkSolution {
    QString batch;
    QPointF position;
  };
  struct TunnelDevice {
    QJsonObject survey;
    QString optimizationBatch;
    NetworkSolution history, remeasured;
    QJsonObject liveSurvey;
    bool hasManualPosition() const {
      return confirmed && (survey["source"] != "automatic" ||
          (liveSurvey["manual_x"].isDouble() && liveSurvey["manual_y"].isDouble()));
    }
    QPointF firstPosition() const {
      if (hasManualPosition() && liveSurvey["manual_x"].isDouble() && liveSurvey["manual_y"].isDouble())
        return {liveSurvey["manual_x"].toDouble(),liveSurvey["manual_y"].toDouble()};
      return {survey["original_x"].toDouble(liveSurvey["manual_x"].toDouble(position.x())),
              survey["original_y"].toDouble(liveSurvey["manual_y"].toDouble(position.y()))};
    }
    TunnelRole role = TunnelRole::Unknown;
    TunnelTrackingStrategy trackingStrategy = TunnelTrackingStrategy::FourAnchors;
    int routeSide = -1; // -1 automatic, 0 left, 1 right, 2 unassigned
    bool manualRanging = false;
    QStringList rangingAnchors;
    bool confirmed = false;
    // Live availability belongs to this workspace session, not the saved survey.
    qint64 offlineSinceMs = -1;
    qint64 lastExpiredMs = -1;
    bool positionExpired = false;
    bool hiddenOnMap = false;
    bool skippedInLastBatch = false;
    bool canRelocate = false;
    QPointF position;
    double height = 0.0;
    qint64 fixedAtMs = 0;
    QStringList references;
  };

  struct TunnelFix {
    qint64 startedMs = 0;
    QJsonObject survey;
    QPointF rawPosition, wallPoint;
    bool hasWall = false;
    bool applyWall = false;
    QString segment, wallNote, measurementId;
    double wallDeviation = 0;
    bool residualIncreased = false;
    QStringList wallReferences;
    QPointF position;
    double residual = 0.0;
    QStringList references;
    qint64 updatedMs = 0;
    QVector<QPointF> history;
  };

  struct TunnelUuidUpdate {
    QString before;
    QString requested;
    QString requestId;
    qint64 deadlineMs = 0;
    qint64 nextReadMs = 0;
    bool beforeUnique = false;
  };

  void initializeTunnelPages();
  void installFusionOperations();
  void installFusionStations(class QVBoxLayout*);
  void syncFusionMap();
  void showFusionLocalMap();
  void refreshTunnelDevices();
  void updateTunnelAvailability(qint64 now);
  bool tunnelFixExpired(const QString& key, const TunnelFix& fix) const;
  void renderTunnelMap(bool fit = false);
  TunnelRole tunnelRoleFromUuid(const QString& uuid) const;
  QString tunnelKeyForIp(const QString& ip) const;
  void refreshTunnelDeviceRows(const QStringList& ips, qint64 now);
  void createTunnelDeviceRow(int row, const QString& ip, const QString& key);
  QString rangingStationIssue(const QString& key) const;
  QString rangingAnchorIssue(const QString& key) const;
  void setRangingAnchors(const QString& key, bool manual, const QStringList& anchors);
  void showRangingAnchors(const QString& key, QWidget* button);
  void requestTunnelUuidUpdate(const QString& ip, const QString& value);
  void handleTunnelUuidResponse(const QJsonObject& response);
  void confirmTunnelUuid(const QString& ip, const QString& uuid);
  void sendTunnelExactAt(const QString& ip, const QByteArray& command, const QString& requestId);
  void changeTunnelRole(const QString& key, TunnelRole role);
  void invalidateTunnelFix(const QString& key);
  void locateTunnelDevice(const QString& key);
  void setTunnelRobotTracking(const QString& key, bool enabled);
  struct TunnelRouteState;
  TunnelRouteState tunnelRouteState(const QString& target = {}, const QPointF* raw = nullptr) const;
  QString tunnelRouteSummary() const;
  void invalidateTunnelRouteCandidates();
  struct TunnelSection;
  TunnelSection tunnelSection(const QString& exclude = {}, bool fixedOnly = false) const;
  void configureTunnelSection();
  void setTunnelSection(const QString& mode, double heading, const QStringList& left, const QStringList& right);
  void confirmTunnelAnchor(const QString& key);
  void sendTunnelControlCommand(bool all);
  void refreshControlFilter();
  QLineEdit* controlSearch_ = nullptr;
  QLabel* controlCount_ = nullptr;
  void updateCommandProgress();
  void startOtaUpload(const QStringList& targets, const QString& file, int slot, int packetSize);
  bool controlTargetValid(const QString& ip, const QString& key) const;
  QMap<QString, QString> controlTargets(bool all) const;
  void runControlOta(bool all, bool flash, const QString& file, int slot);
  QDialog* commandProgress_ = nullptr;
  QListWidget* commandRows_ = nullptr;
  QDialog* flashProgress_ = nullptr;
  QTableWidget* flashRows_ = nullptr;
  QMap<QString, QString> uploadIdentities_;
  QHash<QString, QStringList> flashRequests_;
  quint64 flashBatch_ = 0;
  void chooseTunnelRangePair();
  bool saveTunnelDevices(const QByteArray& stagedRoute = {});
  struct NetworkMeasurement;
  bool measureTunnelNetwork(NetworkMeasurement& measurement);
  void optimizeTunnelNetwork(bool remeasure = false);
  QPointer<QDialog> remeasureDialog_;
  struct RemeasureMap {
    QMap<QString,QPointF> positions;
    bool optimized = false;
  };
  std::optional<RemeasureMap> remeasureMap_;
  void showRemeasureMap(const QMap<QString,QPointF>& positions, bool optimized = false);
  void closeRemeasureMap();
  int tunnelMapLayers_ = CurrentMap;
  QString debugNetworkBatch_;
  void runTunnelRound();
  void measureTunnelTarget(const QString& uuid, bool advancing, const QString& partner = {});
  void setTunnelOtaState(const QString& ip, const QString& state, const QString& message);
  void updateTunnelVersion(const QString& ip, const QString& version);
  QStringList tunnelSelectedIps(QTableWidget* table) const;
  bool tunnelOtaBusy(const QString& uuid) const;

  QTableWidget* tunnelDevicesTable_ = nullptr;
  QTableWidget* tunnelOtaTable_ = nullptr;
  QLabel* tunnelStatus_ = nullptr;
  QLabel* tunnelOtaStatus_ = nullptr;
  QLabel* tunnelCommandStatus_ = nullptr;
  QLabel* tunnelMapRangeStatus_ = nullptr;
  struct ImuState {
    QJsonObject sample;
    qint64 received = 0, deadline = 0;
    int hz = -1, selectedHz = 10, pendingHz = -1;
    QString error;
  };
  QHash<QString, ImuState> robotImu_;
  bool imuDebug_ = false;
  QHash<QString, RobotNavigation> navigation_;
  void openNavigation(const QString& key);
  void stopNavigation(const QString& key);
  void requestImu(const QString& key, int hz);
  QLabel* imuOverlay_ = nullptr;
  void refreshRobotImu();
  QLineEdit* tunnelCommand_ = nullptr;
  quint64 tunnelCommandBatch_ = 0;
  struct TunnelCommandTarget { int row; QString ip; QString label; };
  QHash<QString, TunnelCommandTarget> tunnelPendingCommandRows_; // request ID -> target snapshot
  QStringList tunnelCommandResults_;
  QCustomPlot* tunnelPlot_ = nullptr;
  TunnelMapZoom* tunnelMapZoom_ = nullptr;
  bool fusionSampling_ = false;
  bool fusionRowsRunning_ = false;
  int fusionChannel_ = 4;
  QString fusionRequestId_;
  QJsonObject fusionReply_;
  QEventLoop* fusionReplyLoop_ = nullptr;
  void installDistanceRows(QWidget* page);
  bool measureFusionPair(const QString&,const QString&,int,QJsonArray&,QString&,bool&);
  bool calibrationRequest(const QString&,const QJsonObject&);
  QJsonArray appliedCalibration_;
  QWidget* makeFusionScan();
  QString projectRoot_, projectId_, projectEpoch_;
  QSet<QString> projectMembers_;
  QJsonObject pendingScans_; // six decimal digits -> original label, first scan time
  struct ScanMatch {
    QString key, ip, issue;
    bool conflict = false;
  };
  ScanMatch matchScan(const QString& label) const;
  QString registerScan(const QString& label, const ScanMatch& match);
  QString locateScan(const QString& label, const ScanMatch& match);
  bool saveScanRegistry(const QSet<QString>& members, const QJsonObject& pending);
  void bindPendingScans();
  bool scanSaveFailed_ = false;
  bool projectReady_ = false;
  QLabel* projectBadge_ = nullptr;
  QTableWidget* projectTable_ = nullptr;
  QString workRoot() const;
  QString workSettings() const;
  void loadTunnelDevices();
  void updateProjectPanel();
  bool changeProject(QString path, bool create);
  bool editMembers(QStringList ids, bool add);
  bool projectBusy() const;
  bool projectAllows(const QString& ip) const;
  void syncProject();
  void projectLog(const QString& text) const;
  void projectControls(QWidget* page, QVBoxLayout* layout);
Q_SIGNALS:
  void workspaceChanged();
  void tunnelSectionChanged();
  void remeasureMapActiveChanged(bool active);
private:
  void installFusionPages();
  void installFusionMeasure(QWidget* calibration, QWidget* control);
  QTabWidget* tunnelTabs_ = nullptr;
  QWidget* tunnelMapPage_ = nullptr;
  QTimer* tunnelTrackingTimer_ = nullptr;
  QStringList tunnelDeviceRows_;
  QMap<QString, QString> tunnelKeysByIp_;
  QMap<QString, QString> tunnelOnlineIps_;
  QSet<QString> tunnelDuplicateUuidKeys_;
  QSet<QString> tunnelConflictingKeys_;
  QHash<QString, TunnelUuidUpdate> tunnelUuidUpdates_;
  QHash<QString, QString> tunnelUuidMessages_;
  quint64 tunnelUuidRequestSerial_ = 0;
  QSet<QString> tunnelTrackedRobots_;
  QString tunnelMeasuringKey_;
  QString tunnelRangeStage_;
  struct NetworkStatus {
    QString stage, reason;
    int tasks = 0, failed = 0, anomalies = 0, retries = 0, extra = 0;
    QString label(const QString& fallback) const;
    QString detail() const;
    QJsonObject statistics() const;
  };
  QHash<QString, NetworkStatus> networkStatus_;
  QHash<QString, QString> tunnelMeasureMessages_;
  QHash<QString, TunnelDevice> tunnelDevices_;
  QHash<QString, TunnelFix> tunnelFixes_;
  QHash<QString, QString> tunnelVersions_;
  QHash<QString, QString> tunnelOtaMessages_;
  QHash<QString, QString> tunnelOtaPhases_;
  QHash<QString, qint64> tunnelOtaWatchUntil_;
  QSet<QString> tunnelOtaWasOffline_;
  QHash<QString, QString> otaFlashSession_, otaFlashIp_, otaUploadSession_;
  QHash<QString, quint64> lastSensorGeneration_;
  QHash<QString, int> stagedSlot_;
  static qint64 navigationNow();
  static qint64 navigationWallTime(qint64 timestamp);
  bool acceptDeviceEvent(const QString& event, const QJsonObject& data);
  QHash<QString, QString> tunnelOtaUuidsByIp_;
  QVector<QPushButton*> tunnelOtaButtons_;
  bool tunnelMeasuring_ = false;
  bool tunnelMapFitted_ = false;
  int tunnelRobotIndex_ = 0;

  struct AlarmRecord {
    QString uuidOrDevice;
    QString timeText;
    QString message;
  };

  struct AutoUwbScheduleItem {
    int round = 0;
    int group = 0;
    int senderIndex = 0;
    int targetIndex = 0;
    quint8 measureChannel = 0;
  };

  struct UwbAutoRunReport {
    bool started = false;
    bool completed = false;
    bool cancelled = false;
    bool sendGroupsInParallel = false;
    bool usedCustomSchedule = false;
    int selectedDeviceCount = 0;
    int sessionDeviceCount = 0;
    int totalTaskCount = 0;
    int totalRoundCount = 0;
    int successCount = 0;
    QHash<int, double> rangesByGroup;
    QHash<int, qint64> rangeTimeByGroup; // navigationNow() when the accepted result reached the UI.
    int failedCount = 0;
    quint8 measureChannel = 0;
    qint64 elapsedMs = 0;
    QString scheduleDescription;
    QString note;
  };

  struct UwbSerialPairControl {
    std::function<bool()> running;
    std::function<bool(int)> stationAvailable;
  };

  QHash<QString,QString> fastSessions_, fastCapable_;
  QSet<QString> fastParticipants_;
  std::function<void(const QJsonObject&, qint64)> fastReceive_;
  std::function<void(const QJsonObject&, qint64)> residentReceive_;
  void runResidentRound(const QVector<UwbDeviceEntry>&, const QVector<AutoUwbScheduleItem>&,
                        const UwbSerialPairControl&, UwbAutoRunReport&,
                        const std::function<void(int,const QString&)>&);
  int fastSequence_ = 0;
  bool fastScheduled_ = false;
  bool runFastRound(const QVector<UwbDeviceEntry>&, const QVector<AutoUwbScheduleItem>&,
                    const UwbSerialPairControl&, UwbAutoRunReport&,
                    const std::function<void(int,const QString&)>&);

  struct AutoUwbRetryContext {
    QString senderIp;
    QString senderUuid;
    QString targetIp;
    QString targetUuid;
    QString pollIp;
    QString pollUuid;
    QString responderIp;
    QString responderUuid;
    QString resultIp;
    quint32 resultTargetAddr = 0;
    quint32 targetAddr = 0;
    int round = 0;
    int group = 0;
    int attempt = 0;
    qint64 deadlineMs = 0;
    bool active = false;
    bool alarmRetryUsed = false;
    bool resendScheduled = false;
    int resendToken = 0;
    int failureCount = 0;
    int maxFailureCount = 3;
    bool terminalFailure = false;
    QString terminalReason;
    QString feedbackCmd;
    QString feedbackMessage;
  };

  struct SingleUwbMeasureWaitContext {
    bool active = false;
    QString hostIp;
    QString hostUuid;
    QString slaveIp;
    QString slaveUuid;
    QString feedbackCmd;
    QString feedbackMessage;
  };

  struct PendingUwbCommandResponse {
    bool ready = false;
    bool ok = false;
    qint64 receivedMs = 0;
    QString errorMessage;
  };

  struct CachedUwbResultEntry {
    double distance = -100.0;
    qint64 backendEventMs = 0;
    qint64 uiReceivedMs = 0;
    qint64 navigationReceivedMs = 0;
  };

  void appendLog(const QString& s);
  void appendWaveDebug(const QString& s);
  void enqueueAutoBatteryRequest(const QString& ip, bool force = false);
  void sendJson(const QJsonObject& o);
  QString requestDebounceKey(const QJsonObject& o) const;
  bool shouldDisplayStatusLine(const QString& text);
  void applyRawTemplateToTextEdit(const QString& raw);
  QByteArray buildAtPacketFromText(const QString& text) const;
  QByteArray parseHexTextEdit() const;
  QString pickTargetIp();
  void setSelectedIp2(const QString& ip);
  void setSelectedIps2(const QStringList& ips);
  void updateAlarmUnreadBadge();
  void markAlarmUnread();
  void clearAlarmUnread();
  QString normalizeUuid6(QString src) const;
  QSet<QString> connectedPositionUuids() const;
  void installPositionXyPlotInteractions();
  void schedulePositionXyPlotRefresh();
  void refreshPositionXyPlot(bool resetAxes = false);
  int findPositionEntryIndexAtPixel(const QPoint& pixelPos) const;
  QString positionStatusTooltipText(const QString& uuid6) const;
  QString positionStatusHistoryIp(const QString& uuid6) const;
  void updatePositionStatusCache(const QJsonObject& data);
  void ensurePositionStatusPopup();
  void showPositionStatusPopup(const QString& uuid6, const QString& text, const QPoint& globalPos);
  void schedulePositionStatusPopupHide();
  void cancelPositionStatusPopupHide();
  bool updatePositionStatusCacheFromStatusLine(const QString& line);
  void hidePositionStatusTooltip();
  void refreshHoveredPositionStatusTooltip();
  void processPositionXyHoverUpdate();
  void requestPositionStatusPacket(const QString& uuid6);
  void onPositionXyPlotMouseMove(QMouseEvent* event);
  void onPositionXyPlotMousePress(QMouseEvent* event);
  QString describeUwbCommand(quint16 commandCode) const;
  QString findCurrentUwbIpByUuid(const QString& uuid6, const QString& fallbackIp = QString()) const;
  UwbDeviceEntry resolveCurrentUwbDevice(const UwbDeviceEntry& device) const;
  bool sendUwbCommandWithRequestId(const QString& senderIp,
                                   const QString& targetUuid,
                                   quint16 commandCode,
                                   quint32 channelValue,
                                   const QString& requestId,
                                   QString* errorMessage = nullptr);
  QString makeUwbResultKey(const QString& senderIp, quint32 targetAddr) const;
  void clearCachedUwbResult(const QString& senderIp, quint32 targetAddr);
  void cacheUwbResult(const QString& senderIp,
                      quint32 targetAddr,
                      double distance,
                      qint64 backendEventMs = 0,
                      qint64 uiReceivedMs = 0,
                      qint64 navigationReceivedMs = 0);
  bool takeCachedUwbResult(const QString& senderIp,
                           quint32 targetAddr,
                           double* distanceOut,
                           qint64* backendEventMs = nullptr,
                           qint64* uiReceivedMs = nullptr,
                           qint64* navigationReceivedMs = nullptr);
  void appendAutoUwbFeedback(const QString& line);
  void ensureCalibrationUwb2FeedbackDialog();
  void appendCalibrationUwb2Feedback(const QString& line);
  void setCalibrationUwb2SummaryRows(const QVector<QStringList>& rows);
  void clearCalibrationUwb2Feedback();
  void ensureSyncTestTableDialog();
  void appendSyncTestSample(const QJsonObject& data, const QString& sourceName);
  void exportSyncTestTableCsv();
  void clearSyncTestTable();
  bool isUwbRxErrorAlarm(const QJsonObject& data) const;
  void handleAutoUwbCmdError(const QJsonObject& data);
  void handleAutoUwbMeasureFeedback(const QJsonObject& data);
  bool isSensitiveUiFlowActive() const;
  void showSafeWarning(QWidget* parent, const QString& title, const QString& text);
  void showSafeInformation(QWidget* parent, const QString& title, const QString& text);
  void showSafeMessageBox(QWidget* parent, QMessageBox::Icon icon, const QString& title, const QString& text);
  void ensureSdUploadDialogVisible();
  void prepareSdUploadDialogForNewUpload(int timeoutSeconds = 120);
  void requestFinishAllSdUploads(const QString& source = QStringLiteral("unknown"));
  void resendSdUploadToTargets(const QStringList& targets, const QString& source);
  void beginSingleUwbMeasureWait(const QString& hostIp,
                                 const QString& hostUuid,
                                 const QString& slaveIp,
                                 const QString& slaveUuid);
  void clearSingleUwbMeasureWait();
  void handleSingleUwbMeasureFeedback(const QJsonObject& data);
  bool takeSingleUwbMeasureFeedback(QString* reason = nullptr);
  bool waitForSingleUwbCommandResponse(const QString& requestId,
                                       int timeoutMs,
                                       qint64* receivedMs = nullptr,
                                       QString* errorMessage = nullptr);
  void clearAutoUwbRetryContexts();
  void markUwbDeviceRestart(const QString& ip);
  int currentUwbDeviceEpoch(const QString& ip) const;
  bool waitForActiveAutoUwbResult(const QString& senderIp, quint32 targetAddr, double* distanceOut,
                                  QString* reason = nullptr, qint64* navigationReceivedMs = nullptr);
  bool waitForUwbUuidRefresh(int waitMs = 1500);
  bool waitForCalibrationAck(int expectedDeviceCount,
                             int timeoutMs,
                             bool requireDeviceCountMatch = false,
                             int* receivedDeviceCount = nullptr,
                             QString* ackText = nullptr,
                             QString* ackHex = nullptr);
  bool waitForCalibrationChannelAck(const QString& expectedHex,
                                    int timeoutMs,
                                    QString* ackText = nullptr,
                                    QString* ackHex = nullptr);
  void prepareCalibrationChannelAckWait(const QString& expectedHex);
  bool calibrationMeasurementsComplete() const;
  void scheduleCalibrationMeasureEnd(int delayMs = 50);
  void sendCalibrationMeasureEnd(bool manualTrigger);
  void sendUwbMeasureDoneNotification(bool ok,
                                      int deviceCount,
                                      int distanceCount,
                                      const QString& requestId,
                                      const QString& scopeTag,
                                      const QString& contextText = QString());
  void sendUwbHostControlPacket(const QByteArray& payload,
                                const QString& requestId,
                                const QString& responseLabel = QString());
  bool selectHammerModeTargets(const QVector<UwbDeviceEntry>& devices,
                               const QString& anchorUuid,
                               QVector<int>* stationTargetIndicesOut,
                               QVector<int>* randomTargetIndicesOut,
                               QStringList* stationUuidsOut,
                               QStringList* randomUuidsOut,
                               QString* errorMessage) const;
  int uwbRandomTargetsPerRound() const;
  void setUwbRandomTargetsPerRound(int value);
  bool sendUwbCommand(const QString& senderIp, const QString& targetUuid, quint16 commandCode, QString* errorMessage);
  bool sendUwbCommand(const QString& senderIp, const QString& targetUuid, quint16 commandCode, quint32 remainPara = 0, QString* errorMessage = nullptr);
  bool waitForUwbResult(const QString& senderIp,
                        quint32 targetAddr,
                        int timeoutMs,
                        double* distanceOut,
                        QString* reason = nullptr,
                        qint64* backendEventMs = nullptr,
                        qint64* uiReceivedMs = nullptr);
  void runAutoUwbRanging(const QVector<UwbDeviceEntry>& devices,
                         quint16 flag,
                         bool sendGroupsInParallel,
                         bool skipResetBefore = false,
                         bool skipResetAfter = false,
                         const QVector<AutoUwbScheduleItem>& scheduleOverride = {},
                         const QString& scheduleDescription = QString(),
                         quint8 measureChannel = 0,
                         UwbAutoRunReport* reportOut = nullptr,
                         const std::function<void(int, const QString&)>& rangeFeedback = {},
                         const UwbSerialPairControl* serialControl = nullptr);
  QVector<AutoUwbScheduleItem> buildParallelAutoUwbSchedule(const QVector<UwbDeviceEntry>& devices,
                                                            int channelCount = 4) const;
  QVector<AutoUwbScheduleItem> buildSequentialAutoUwbSchedule(int deviceCount) const;
  QVector<AutoUwbScheduleItem> buildAnchoredAutoUwbSchedule(int anchorIndex,
                                                            const QVector<int>& stationTargetIndices,
                                                            const QVector<int>& randomTargetIndices,
                                                            int randomTargetsPerRound) const;
  QStringList resolveUiActionTargets(bool groupSend,
                                     bool promptWhenMissing = true,
                                     const QString& missingTargetTitle = QStringLiteral("缺少目标IP"),
                                     const QString& missingTargetText = QStringLiteral("请在设备选择器选择/填写目标IP")) const;
  bool sendStructuredSensorAtCommandRequest(const QString& templateName,
                                            const QString& paramToken,
                                            const QStringList& targets,
                                            bool applyToAll,
                                            const QString& requestId);
  inline bool should_send_to_ip(const QString& ip) const {
    return selectedPollingIps_.isEmpty() || selectedPollingIps_.contains(ip);
  }
  QVector<UwbDeviceEntry> collectUwbDevices(bool includeWithoutUuid = false) const;

private:
  qint64 writeSocketFrame(const QString& channel, const QByteArray& frame);
  struct CalibrationArchiveMeasurement {
    QString uuid6;
    double measuredDistanceMeters = 0.0;
    double trueDistanceMeters = 0.0;
    double offsetMeters = 0.0;
  };

  Ui_MainWindow ui_;
  QTcpSocket* sock_{};
  QPluginLoader* uwbPluginLoader_ = nullptr;
  IUwbApp* uwbPlugin_ = nullptr;
  QWidget* uwbPluginView_ = nullptr;
  QScrollArea* uwbPluginScrollArea_ = nullptr;
  QWidget* uwbPluginPlaceholder_ = nullptr;
  UwbView* uwbView_ = nullptr;
  bool uwbViewConfigApplied_ = false;
  struct UwbViewRangeFeedItem {
    quint32 selfAddr{0};
    quint32 targetAddr{0};
    double distance{0.0};
    qint64 sourceTimestampMs{0};
    qint64 queuedAtMs{0};
    quint32 channel{0};
  };
  QHash<QString, qint64> recentUwbViewFeedKeys_;
  QVector<UwbViewRangeFeedItem> uwbViewRangeQueue_;
  QHash<QString, int> uwbViewRangeQueueIndexByPair_;
  QTimer* uwbViewRangeFlushTimer_ = nullptr;
  quint64 uwbViewEnqueuedCount_ = 0;
  quint64 uwbViewDeliveredCount_ = 0;
  quint64 uwbViewSolvedCount_ = 0;
  quint64 uwbViewDroppedCount_ = 0;
  quint64 uwbViewBlockedByConfigCount_ = 0;
  qint64 uwbViewLastOverloadLogMs_ = 0;
  QString activeHammerLocalizationUuid_;
  QHash<quint32, double> activeHammerLocalizationRanges_;
  bool hasDynamicHammerPoint_ = false;
  ProjectDebugLog* projectDebugLog_ = nullptr;
  QString debugMeasurementId_;
  int debugMeasurementRound_ = 0;
  void tracePosition(QString event, QJsonObject values = {});
  bool uwbViewDebugEnabled_ = false;
  quint64 uwbCloudRangeSentCount_ = 0;
  quint64 uwbCloudRangeSkippedCount_ = 0;
  qint64 uwbCloudLastRangeLogMs_ = 0;
  bool uwbCloudConfigPending_ = false;
  QString uwbCloudSessionId_;
  QString uwbCloudSolveSessionId_;
  quint64 uwbCloudConfigVersion_ = 0;
  quint64 uwbCloudRangeSeq_ = 0;
  QString uwbCloudMeasureSessionId_;
  QTimer* uwbCloudRetryTimer_ = nullptr;
  struct PendingUwbCloudMessage {
    QJsonObject envelope;
    QString kind;
    int attempts = 0;
    qint64 nextSendMs = 0;
    qint64 createdMs = 0;
  };
  QHash<QString, PendingUwbCloudMessage> pendingUwbCloudMessages_;
  int uwbPluginTabIndex_ = -1;
  bool uwbPluginLoadAttempted_ = false;
  QProcess* uwbProcess_ = nullptr;
  QByteArray rx_;
  bool processingSocketMessages_ = false;
  bool socketMessagePumpScheduled_ = false;
  quint16 control_port_ = 54320;
  QString current_backend_host_ = QStringLiteral("127.0.0.1");
  QStringList backend_host_history_ = {QStringLiteral("127.0.0.1"), QStringLiteral("192.168.137.201")};
  bool cloud_gateway_mode_ = false;
  bool cloud_gateway_logged_in_ = false;
  QString cloud_gateway_host_ = QStringLiteral("111.229.149.41");
  quint16 cloud_gateway_port_ = 55420;
  QString cloud_gateway_username_;
  QString cloud_gateway_password_;
  QString cloud_gateway_token_;
  QString cloud_gateway_board_id_ = QStringLiteral("h618-dev");
  QString cloud_gateway_client_id_ = QStringLiteral("uwb-host-01");
  QJsonArray cloud_gateway_boards_;
  QSet<QString> cloud_alarm_delivery_ids_;
  QString pending_server_download_name_;
  QString pending_server_download_path_;
  qint64 pending_server_download_offset_ = 0;
  qint64 pending_server_download_size_ = 0;
  QStringList lastSensors_;
  QString selected_ip2_;
  QHash<QString, QString> ip_uuid_suffix_;
  QHash<QString, QString> ip_uuid_display_;
  QHash<QString, QString> pendingUwbHostControlRequests_;
  QHash<QString, qint64> recentRequestMsByKey_;
  bool pending_open_ip_picker2_ = false;
  QStringList selected_ips2_;
  QSet<QString> selectedPollingIps_;
  QSet<QString> autoBatteryRequestedIps_;
  QQueue<QString> autoBatteryRequestQueue_;
  QSet<QString> autoBatteryQueuedIps_;
  QSet<QString> autoBatteryForcedIps_;
  QTimer* autoBatteryRequestTimer_ = nullptr;
  bool autoBatteryAfterUuid_ = false;
  bool udpReconnectFollowUpActive_ = false;
  quint64 udpReconnectFollowUpGeneration_ = 0;
  bool pending_select_all_para_ = false;

  // 数据接收总开关：false 时 UI 不处理 wave_samples
  bool data_stream_enabled_ = true;
  // backend UWB range-record persistence switch; does not affect ranging or forwarding
  bool uwb_range_log_enabled_ = true;

  // 参数收集/导出（select_all_para）
  struct ParamState {
    QString uuid;
    QMap<QString, QString> cfgKV;
    qint64 batteryMv = -1;
    int secondaryGainValue = -1;
    bool hasPps = false;
  };
  struct ParamFlags { bool cfg=false; bool uuid=false; bool bat=false; bool gain=false; bool pps=false; };
  bool collectingParams_ = false;
  QMap<QString, ParamState> paramStates_; // key: ip
  QMap<QString, ParamFlags> paramFlags_;  // key: ip
  QTimer* paramsTimer_ = nullptr;
  QTimer* mainLogFlushTimer_ = nullptr;
  QTimer* statusLineUiFlushTimer_ = nullptr;
  QTimer* deviceEventLogFlushTimer_ = nullptr;
  QTimer* deviceStatsUiRefreshTimer_ = nullptr;
  QTimer* deviceStatsLiveDurationTimer_ = nullptr;
  QTimer* alarmUiRefreshTimer_ = nullptr;
  QTimer* xyPositionRefreshTimer_ = nullptr;
  QTimer* xyPositionHoverTimer_ = nullptr;
  QTimer* sensorStatusCsvFlushTimer_ = nullptr;
  QTimer* sensorStatusXlsxExportTimer_ = nullptr;
  bool sensorStatusXlsxExportInProgress_ = false;
  bool sensorStatusXlsxExportPending_ = false;
  bool sensorStatusXlsxExportDisabled_ = false;
  QStringList pendingMainLogLines_;
  QStringList pendingStatusLineUi_;
  QString lastBackendExceptionKey_;
  qint64 lastBackendExceptionShownMs_ = 0;
  int suppressedBackendExceptionCount_ = 0;
  int droppedStatusLineUi_ = 0;
  QHash<QString, int> pendingDeviceEventCounts_;
  QHash<QString, QStringList> pendingDeviceEventExamples_;
  QStringList pendingSensorStatusCsvRows_;
  bool sensorStatusCsvHeaderChecked_ = false;
  bool sensorStatusCsvLegacyRenamed_ = false;
  void collectParamLine(const QString& line);
  void updateBatteryCacheFromLogLine(const QString& line);
  void finishParamExport();
  void doSecondChanceRetry();
  void scheduleWavePlotRefresh(bool force = false);
  void flushWavePlotRefresh(bool force = false);

  // 条件查看（select_condition）
  QWidget* conditionView_ = nullptr;
  QTableWidget* conditionTable_ = nullptr;
  QTextTable* statusPacketTextTable_ = nullptr;
  QHash<QString, int> statusPacketTableRows_;
  QStringList conditionFiles_;
  int conditionIndex_ = 0;
  void renderCurrentCondition();

  // 多设备波形缓存：设备IP -> [ timestamp_us, samples_u16, pps_flag ]
  std::map<std::string, std::vector<WaveFrameLight>> multiWaveCache_;
  QTimer* waveRefreshTimer_ = nullptr;
  QTimer* waveCacheFlushTimer_ = nullptr;
  QHash<QString, QByteArray> pendingWaveCacheWrites_;
  qsizetype pendingWaveCacheBytes_{0};
  bool wavePlotDirty_ = false;
  QHash<QString, QMap<quint64, double>> waveEffectiveSamplesByIp_;
  QHash<QString, QMap<quint64, double>> wavePacketMsByIp_;
  QHash<QString, int> waveGainOverrideByIp_;

  // OTA 进度窗口
  OtaDialog* otaDlg_ = nullptr;
  QStringList otaUploadTargets_;
  QSet<QString> otaUploadCompletedTargets_;
  int otaUploadSlot_ = 0;
  QString otaUploadFirmwareB64_;
  int otaUploadPacketSize_ = 5 * 1024;
  QStringList otaPendingBatchTargets_;
  QStringList otaActiveBatchTargets_;
  int otaUploadBatchSize_ = 10;
  int otaUploadCurrentBatchIndex_ = 0;
  int otaUploadTotalBatchCount_ = 0;
  bool otaUploadTrackingActive_ = false;
  bool otaUploadFlashPromptShown_ = false;
  QQueue<QString> otaResendQueue_;
  QTimer* otaResendTimer_ = nullptr;
  // SD 上传统计窗口
  SdUploadDialog* sdDlg_ = nullptr;
  bool sdDialogClosedByUser_ = false;
  // 上一次收到的 SD 上传统计是否仍处于活动状态。用于识别新一轮上传，
  // 避免上一轮点击“结束”后把关闭状态带到下一轮。
  bool sdUploadActiveLastSeen_ = false;
  // 仅在用户主动发送 AT+FILE 0x1FFF 后短时间内自动弹窗
  bool sdAutoShowRequested_ = false;
  QDateTime sdAutoShowExpire_;

  SystemFilePlotHostPage* systemFilePlotHostPage_ = nullptr;

  // 自动调节模式状态
  bool adjustment_mode_on_ = false;
  int adjust_cooldown_ms_ = 1200;
  bool waveDebugEnabled_ = false;
  quint64 waveDebugReceived_ = 0;
  quint64 waveDebugCached_ = 0;
  qint64 waveDebugLastReceivedMs_ = 0;
  qint64 waveDebugLastCachedMs_ = 0;
  QString waveDebugPath_;

  // 报警页签未读计数（红色徽标）
  int alarmTabIndex_ = -1;
  int alarmUnreadCount_ = 0;
  QPointer<QLabel> alarmUnreadBadge_;
  QLabel* configDeviceCountValue_ = nullptr;
  DeviceSettingsPanel* deviceSettingsPanel_ = nullptr;
  QLabel* configUuidCountValue_ = nullptr;
  QLabel* configPacketCountValue_ = nullptr;
  QLabel* configBytesCountValue_ = nullptr;
  QLabel* configOverviewBadge_ = nullptr;
  QLabel* configOverviewFooter_ = nullptr;
  QCheckBox* autoStaStatusPollCheck_ = nullptr;
  QCheckBox* nativeQtStyleCheck_ = nullptr;
  bool nativeQtStyleEnabled_ = false;
  QString savedWindowStyleSheet_;
  QVector<QPair<QPointer<QWidget>, QString>> savedWidgetStyleSheets_;
  QCheckBox* rawHexBytesCheck_ = nullptr;
  QCheckBox* rawByteDecodeCheck_ = nullptr;
  QLabel* deviceStatsEmptyLabel_ = nullptr;
  QWidget* deviceStatsTablesHost_ = nullptr;
  QTableWidget* deviceStatsLeftTable_ = nullptr;
  QTableWidget* deviceStatsRightTable_ = nullptr;
  QHash<QString, CachedDeviceStatsRow> cachedDeviceStatsRows_;
  QHash<QString, PositionStatusSnapshot> latestPositionStatusByUuid_;
  QHash<QString, qint64> latestBatteryMvByIp_;
  QHash<QString, qint64> latestBatteryUpdatedMsByIp_;
  QVector<DeviceStatsRowWidgets> deviceStatsLeftRowWidgets_;
  QVector<DeviceStatsRowWidgets> deviceStatsRightRowWidgets_;
  QLabel* alarmCountValue_ = nullptr;
  QLabel* alarmDeviceCountValue_ = nullptr;
  QLabel* alarmLatestTimeValue_ = nullptr;
  QLabel* alarmUnreadValue_ = nullptr;
  QLabel* alarmOverviewBadge_ = nullptr;
  QLabel* alarmOverviewFooter_ = nullptr;
  QLabel* alarmEmptyLabel_ = nullptr;
  QTableWidget* alarmTable_ = nullptr;
  QVector<AlarmRecord> alarmRecords_;

  QHash<QString, QVector<CachedUwbResultEntry>> uwbPendingResults_;
  QHash<QString, PendingUwbCommandResponse> pendingSingleUwbCommandResponses_;
  QHash<QString, AutoUwbRetryContext> uwbAutoRetryContexts_;
  AgentClient* agentClient_ = nullptr;
  AgentToolExecutor* agentToolExecutor_ = nullptr;
  QPointer<AgentDockWidget> agentDockWidget_;
  qint64 agentFeedbackMirrorUntilMs_ = 0;
  qint64 lastAgentFeedbackMirrorMs_ = 0;
  QString lastAgentFeedbackMirrorKey_;
  SingleUwbMeasureWaitContext singleUwbMeasureWait_;
  QHash<QString, int> uwbDeviceEpochs_;
  QString uwbTimeSyncMasterIp_;
  QString uwbTimeSyncMasterUuid_;
  QStringList uwbBaseStationUuids_;
  QVector<UwbBaseStationConfig> uwbBaseStations_;
  // 最近一次云端坐标快照中的设备坐标，仅保留本次运行，用于标定自动匹配。
  QHash<QString, QPointF> latestUwbTagCoordinatesByUuid_;
  PositionXyPageData xyPositionPageData_;
  QPointer<QCustomPlot> xyPositionPlot_;
  QPointer<QWidget> positionStatusPopup_;
  QPointer<QLabel> positionStatusPopupLabel_;
  QPointer<QPushButton> positionStatusPopupHistoryButton_;
  QPointer<QPushButton> positionStatusPopupCloseButton_;
  QPointer<QTimer> positionStatusPopupHideTimer_;
  QString positionStatusPopupDismissedUuid_;
  QString hoveredPositionUuid_;
  QPoint hoveredPositionTooltipGlobalPos_;
  QString hoveredPositionTooltipText_;
  QPoint pendingPositionHoverPixelPos_;
  QPoint pendingPositionHoverGlobalPos_;
  QPointer<QDialog> scanModeDialog_;
  QPointer<QDialog> scanModeReportDialog_;
  QPointer<QTextBrowser> scanModeReportBrowser_;
  QPointer<QDialog> uwbAutoFeedbackDialog_;
  QPointer<QLabel> uwbAutoFeedbackLabel_;
  QPointer<QPlainTextEdit> uwbAutoFeedbackText_;
  QPointer<QLabel> uwbAutoProgressTextLabel_;
  QPointer<QProgressBar> uwbAutoProgressBar_;
  QPointer<QTableWidget> uwbAutoSummaryTable_;
  QPointer<QPushButton> uwbAutoResendFailedBtn_;
  QPointer<QPushButton> uwbAutoPauseBtn_;
  QPointer<QPushButton> uwbAutoCancelBtn_;
  QPointer<QPushButton> uwbAutoCloseBtn_;
  QEventLoop* uwbWaitLoop_ = nullptr;
  bool uwbAutoCancelled_ = false;
  bool uwbAutoPaused_ = false;
  bool uwbAutoBoundaryControlMode_ = false;
  bool uwbAutoStopAfterRoundRequested_ = false;
  bool uwbAutoSessionActive_ = false;
  UwbAutoRunReport lastUwbAutoRunReport_;
  bool hasLastUwbAutoRunReport_ = false;
  QJsonObject lastUwbAutoRequestArgs_;
  qint64 lastUwbAutoStateUpdatedMs_ = 0;
  qint64 lastUwbResearchFigureSaveMs_ = 0;
  int uwbAutoSessionSerial_ = 0;
  int uwbAutoRetryCompletionSerial_ = 0;
  QPointer<QMessageBox> activeSafeMessageBox_;
  QString lastSafeMessageKey_;
  qint64 lastSafeMessageMs_ = 0;
  QEventLoop* calibrationAckWaitLoop_ = nullptr;
  bool calibrationAckReceived_ = false;
  int calibrationAckDeviceCount_ = -1;
  QString calibrationAckText_;
  QString calibrationAckHex_;
  QEventLoop* calibrationChannelAckWaitLoop_ = nullptr;
  bool calibrationChannelAckReceived_ = false;
  QString calibrationChannelAckExpectedHex_;
  QString calibrationChannelAckText_;
  QString calibrationChannelAckHex_;
  bool calibrationSessionActive_ = false;
  QPointer<QLabel> calibrationStatusLabel_;
  bool calibrationMeasureEndSent_ = false;
  bool calibrationMeasureEndPending_ = false;
  QString calibrationAnchorUuid_;
  QSet<int> calibrationExpectedCoords_;
  QHash<quint32, int> calibrationCoordByTargetAddr_;
  QHash<int, QString> calibrationUuidByCoord_;
  QHash<int, QVector<double>> calibrationSamplesByCoord_;
  QHash<int, QVector<CalibrationArchiveMeasurement>> calibrationArchiveMeasurements_;
  QHash<int, double> calibrationUwb2ResultsByCoord_;
  QHash<QString, QJsonObject> calibrationBackendResultsByKey_;
  bool calibrationUwb2BatchReported_ = false;
  QPointer<QDialog> calibrationUwb2FeedbackDialog_;
  QPointer<QTableWidget> calibrationUwb2FeedbackTable_;
  QPointer<QPlainTextEdit> calibrationUwb2FeedbackText_;
  QPointer<QDialog> syncTestDialog_;
  QPointer<QTableWidget> syncTestTable_;
  QPointer<QLabel> syncTestSummaryLabel_;
  QHash<qint64, int> syncTestGroupNumberBySecond_;
  QHash<qint64, int> syncTestNextOrdinalBySecond_;
  QHash<QString, int> syncTestRowByGroupDevice_;
  QSet<QString> syncTestWrittenRowKeys_;
  int syncTestNextGroupNumber_ = 1;
  bool syncTestCsvInitialized_ = false;
  bool syncTestCsvPathLogged_ = false;
  quint64 syncTestNextSequence_ = 1;
  bool syncTestSequenceInitialized_ = false;
  QString lastStatusLineText_;
  qint64 lastStatusLineMs_ = 0;
};
