#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QSet>

#include <atomic>
#include <thread>

#include "ShellCommand.h"

class QTimer;
class QTcpSocket;
class ApplicationManager;

class CloudAgentController : public QObject {
  Q_OBJECT
public:
  CloudAgentController(ApplicationManager& manager,
                       const QString& cloudHost,
                       quint16 cloudPort,
                       const QString& boardId,
                       const QString& boardToken,
                       QObject* parent = nullptr);

  int run();

private:
  void startConsoleInput();
  void stopConsoleInput();
  void consoleInputLoop();
  void executeConsoleLine(const QString& line);
  void connectToCloud();
  void sendRegistration();
  void sendHeartbeat();
  void sendStatusSnapshot();
  void sendDeviceStatusReport(const QJsonArray& devices, const QString& reason);
  void sendDeviceStatusReportFromBackendEvent(const QJsonObject& payload);
  void sendDeviceStatusReportFromStatusDetail(const QJsonObject& detail);
  bool sendJson(const QJsonObject& message);
  bool tryTakeJson(QJsonObject* message);
  void sendCommandResult(const QString& commandId,
                         const QStringList& args,
                         int exitCode,
                         const QString& stdoutText,
                         const QString& stderrText,
                         const QJsonObject& detail = QJsonObject());
  void handleJsonMessage(const QJsonObject& message);
  void handleCommandMessage(const QJsonObject& message);
  void handleServiceActionMessage(const QJsonObject& message);
  void handleBackendRequestMessage(const QJsonObject& message);
  bool ensureBackendProxyConnected(QString* errorMessage = nullptr);
  void restoreBackendArchiveStream();
  void sendBackendProxyRequest(const QString& cloudRequestId,
                               const QString& clientId,
                               const QJsonObject& payload);
  void releaseBackendProxyForLocalCommand();
  void resumeBackendProxyAfterLocalCommand();
  void failPendingBackendProxyRequests(const QString& messageText);
  void handleBackendProxyReadyRead();
  bool tryTakeBackendProxyJson(QJsonObject* message);
  void forwardBackendProxyMessage(const QJsonObject& payload);
  bool forwardUwbResultAsRange(const QJsonObject& payload);
  void sendBackendMessageToClient(const QString& clientId,
                                  const QJsonObject& payload,
                                  const QString& id = QString());
  void sendSensorStatusMirror(const QJsonObject& payload);
  void acknowledgeBackendDelivery(const QJsonObject& payload);
  void reportComponentException(const QString& category, const QString& message);
  void forwardSensorDataToCloudStorage(const QJsonObject& payload);
  void sendBackendProxyError(const QString& cloudRequestId,
                             const QString& clientId,
                             const QString& messageText);
  QStringList resolveCommandArgs(const QJsonObject& message,
                                 QString* localOutput,
                                 bool* shouldExit,
                                 bool* ok);

  ApplicationManager& manager_;
  QString cloudHost_;
  quint16 cloudPort_ = 0;
  QString boardId_;
  QString boardToken_;
  QTcpSocket* socket_ = nullptr;
  QTcpSocket* backendProxySocket_ = nullptr;
  QTimer* reconnectTimer_ = nullptr;
  QTimer* heartbeatTimer_ = nullptr;
  QTimer* statusTimer_ = nullptr;
  QByteArray rxBuffer_;
  QByteArray backendProxyRxBuffer_;
  QHash<QString, QString> backendRequestClientById_;
  QSet<QString> backendStatusRequestIds_;
  QSet<QString> backendDeliveryAckRequestIds_;
  QSet<QString> backendInternalRequestIds_;
  QSet<QString> backendProxyClientIds_;
  ShellCommand::Mode shellMode_ = ShellCommand::Mode::Normal;
  ShellCommand::Mode consoleMode_ = ShellCommand::Mode::Normal;
  int pendingConsoleOtaFlashSlot_ = 0;
  QStringList pendingConsoleOtaFirmwareCandidates_;
  QStringList pendingConsoleOtaFirmwareArgs_;
  int pendingRemoteOtaFlashSlot_ = 0;
  std::thread consoleThread_;
  std::atomic<bool> stopping_{false};
  qint64 lastCloudBackpressureLogMs_ = 0;
  quint64 droppedCloudStreamMessages_ = 0;
};
