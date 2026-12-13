#include "CloudAgentController.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QNetworkProxy>
#include <QProcess>
#include <QThread>
#include <QTcpSocket>
#include <QTimer>

#include <iostream>
#include <string>

#include "ApplicationManager.h"
#include "CommandExecutor.h"

namespace {

const QString kUwbHostClientId = QStringLiteral("uwb-host-01");
const QString kUwbCloudClientId = QStringLiteral("uwb-cloud-01");
constexpr qint64 kCloudTxSoftLimitBytes = 8ll * 1024ll * 1024ll;
constexpr qint64 kCloudTxHardLimitBytes = 16ll * 1024ll * 1024ll;

bool isDroppableCloudStreamMessage(const QJsonObject& message) {
  const QString type = message.value(QStringLiteral("type")).toString();
  if (type == QStringLiteral("sensor_data")) return true;
  if (type != QStringLiteral("backend_message")) return false;
  const QJsonObject payload = message.value(QStringLiteral("payload")).toObject();
  if (payload.value(QStringLiteral("kind")).toString() != QStringLiteral("event")) return false;
  const QString event = payload.value(QStringLiteral("event")).toString();
  return event == QStringLiteral("sensor_dat_frame")
      || event == QStringLiteral("wave_samples")
      || event == QStringLiteral("raw_sensor_bytes");
}

bool serviceActionAllowed(const QString& value) {
  return value == QStringLiteral("start")
      || value == QStringLiteral("stop")
      || value == QStringLiteral("restart")
      || value == QStringLiteral("status");
}

QString serviceNameForTarget(const QString& target) {
  if (target == QStringLiteral("backend")) return QStringLiteral("split-backend.service");
  if (target == QStringLiteral("headless")) return QStringLiteral("split-headless.service");
  return QString();
}

QByteArray packTcpJsonFrame(const QJsonObject& message) {
  const QByteArray payload = QJsonDocument(message).toJson(QJsonDocument::Compact);
  const quint32 size = static_cast<quint32>(payload.size());
  QByteArray frame;
  frame.resize(4);
  frame[0] = static_cast<char>((size >> 24) & 0xFF);
  frame[1] = static_cast<char>((size >> 16) & 0xFF);
  frame[2] = static_cast<char>((size >> 8) & 0xFF);
  frame[3] = static_cast<char>(size & 0xFF);
  frame += payload;
  return frame;
}

}

CloudAgentController::CloudAgentController(ApplicationManager& manager,
                                           const QString& cloudHost,
                                           quint16 cloudPort,
                                           const QString& boardId,
                                           const QString& boardToken,
                                           QObject* parent)
  : QObject(parent),
    manager_(manager),
    cloudHost_(cloudHost.trimmed()),
    cloudPort_(cloudPort),
    boardId_(boardId.trimmed().isEmpty() ? QStringLiteral("h618-dev") : boardId.trimmed()),
    boardToken_(boardToken.trimmed()),
    socket_(new QTcpSocket(this)),
    backendProxySocket_(new QTcpSocket(this)),
    reconnectTimer_(new QTimer(this)),
    heartbeatTimer_(new QTimer(this)),
    statusTimer_(new QTimer(this)) {
  socket_->setProxy(QNetworkProxy::NoProxy);
  backendProxySocket_->setProxy(QNetworkProxy::NoProxy);
  // Device-side TCP keepalive detection is intentionally disabled.
  // socket_->setSocketOption(QAbstractSocket::KeepAliveOption, 1);
  // backendProxySocket_->setSocketOption(QAbstractSocket::KeepAliveOption, 1);
  reconnectTimer_->setSingleShot(true);
  reconnectTimer_->setInterval(3000);
  heartbeatTimer_->setInterval(15000);
  statusTimer_->setInterval(30000);

  connect(reconnectTimer_, &QTimer::timeout, this, &CloudAgentController::connectToCloud);
  connect(heartbeatTimer_, &QTimer::timeout, this, &CloudAgentController::sendHeartbeat);
  connect(statusTimer_, &QTimer::timeout, this, &CloudAgentController::sendStatusSnapshot);
  connect(socket_, &QTcpSocket::connected, this, &CloudAgentController::sendRegistration);
  connect(socket_, &QTcpSocket::readyRead, this, [this]() {
    rxBuffer_ += socket_->readAll();
    QJsonObject message;
    while (tryTakeJson(&message)) {
      handleJsonMessage(message);
    }
  });
  connect(socket_, &QTcpSocket::disconnected, this, [this]() {
    rxBuffer_.clear();
    heartbeatTimer_->stop();
    statusTimer_->stop();
    backendProxyClientIds_.clear();
    backendRequestClientById_.clear();
    restoreBackendArchiveStream();
    std::cerr << "cloud TCP disconnected; reconnecting ..." << std::endl;
    reconnectTimer_->start();
  });
  connect(socket_, QOverload<QAbstractSocket::SocketError>::of(&QTcpSocket::errorOccurred), this, [this]() {
    std::cerr << "cloud TCP error: " << socket_->errorString().toStdString() << std::endl;
    if (socket_->state() == QAbstractSocket::UnconnectedState && !reconnectTimer_->isActive()) {
      reconnectTimer_->start();
    }
  });
  connect(backendProxySocket_, &QTcpSocket::readyRead, this, &CloudAgentController::handleBackendProxyReadyRead);
  connect(backendProxySocket_, &QTcpSocket::disconnected, this, [this]() {
    reportComponentException(QStringLiteral("backend_connection"),
      QStringLiteral("headless 与 backend 控制连接断开，将自动重连"));
    failPendingBackendProxyRequests(QStringLiteral("backend control connection was closed"));
    backendStatusRequestIds_.clear();
    backendInternalRequestIds_.clear();
    backendProxyRxBuffer_.clear();
    QTimer::singleShot(3000, this, [this]() {
      if (stopping_.load() || backendProxySocket_->state() == QAbstractSocket::ConnectedState) return;
      QString errorMessage;
      if (!ensureBackendProxyConnected(&errorMessage)) {
        std::cerr << "failed to reconnect sensor-status mirror: "
                  << errorMessage.toStdString() << std::endl;
      } else {
        sendStatusSnapshot();
      }
    });
  });
}

int CloudAgentController::run() {
  if (cloudHost_.isEmpty() || cloudPort_ == 0) {
    std::cerr << "invalid cloud TCP endpoint; set [cloud] host/port or use --cloud-host/--cloud-port" << std::endl;
    return 2;
  }

  const bool allowStartBackend = manager_.shouldAutoStartBackend();
  if (!manager_.ensureBackendAvailable(allowStartBackend)) {
    return 1;
  }
  manager_.releaseBackendControlConnection();

  connectToCloud();
  startConsoleInput();
  const int rc = QCoreApplication::exec();
  stopConsoleInput();
  return rc;
}

void CloudAgentController::startConsoleInput() {
  if (consoleThread_.joinable()) return;
  stopping_.store(false);
  consoleThread_ = std::thread(&CloudAgentController::consoleInputLoop, this);
}

void CloudAgentController::stopConsoleInput() {
  stopping_.store(true);
  if (consoleThread_.joinable()) {
    consoleThread_.detach();
  }
}

void CloudAgentController::consoleInputLoop() {
  std::cout
    << "\n"
    << "Cloud agent console is ready.\n"
    << "Type ping, status, list, LED 0, DATA 1, help, or quit.\n"
    << "Remote cloud commands can still arrive while this console is open.\n"
    << std::endl;

  std::string line;
  while (!stopping_.load()) {
    std::cout << "cloud> ";
    std::cout.flush();
    if (!std::getline(std::cin, line)) {
      break;
    }
    const QString qtLine = QString::fromStdString(line);
    QMetaObject::invokeMethod(this, [this, qtLine]() {
      executeConsoleLine(qtLine);
    }, Qt::QueuedConnection);
  }
}

void CloudAgentController::executeConsoleLine(const QString& line) {
  const QString normalizedAnswer = line.trimmed().toLower();
  if (!pendingConsoleOtaFirmwareCandidates_.isEmpty()) {
    bool indexOk = false;
    const int selectedIndex = line.trimmed().toInt(&indexOk);
    if (indexOk && selectedIndex >= 1 && selectedIndex <= pendingConsoleOtaFirmwareCandidates_.size()) {
      QStringList rerunArgs{QStringLiteral("ota"), QStringLiteral("send")};
      QStringList selectedArgs = pendingConsoleOtaFirmwareArgs_;
      if (!selectedArgs.isEmpty()) selectedArgs[0] = pendingConsoleOtaFirmwareCandidates_.at(selectedIndex - 1);
      rerunArgs << selectedArgs;
      pendingConsoleOtaFirmwareCandidates_.clear();
      pendingConsoleOtaFirmwareArgs_.clear();

      const bool allowStartBackend = manager_.shouldAutoStartBackend();
      releaseBackendProxyForLocalCommand();
      if (!manager_.ensureBackendAvailable(allowStartBackend)) {
        resumeBackendProxyAfterLocalCommand();
        std::cerr << "backend control channel is unavailable" << std::endl;
        return;
      }
      const CommandExecutor::CommandRunResult selectedResult = manager_.executeCommand(rerunArgs);
      manager_.releaseBackendControlConnection();
      resumeBackendProxyAfterLocalCommand();
      if (!selectedResult.stdoutText.isEmpty()) std::cout << selectedResult.stdoutText.toStdString();
      if (!selectedResult.stderrText.isEmpty()) std::cerr << selectedResult.stderrText.toStdString();
      if (selectedResult.detail.value(QStringLiteral("otaFlashPrompt")).toBool(false)) {
        pendingConsoleOtaFlashSlot_ = selectedResult.detail.value(QStringLiteral("otaFlashSlot")).toInt();
      }
      return;
    }
    std::cout << "Firmware selection canceled." << std::endl;
    pendingConsoleOtaFirmwareCandidates_.clear();
    pendingConsoleOtaFirmwareArgs_.clear();
  }

  if (pendingConsoleOtaFlashSlot_ > 0
      && (normalizedAnswer == QStringLiteral("yes") || normalizedAnswer == QStringLiteral("y"))) {
    const bool allowStartBackend = manager_.shouldAutoStartBackend();
    releaseBackendProxyForLocalCommand();
    if (!manager_.ensureBackendAvailable(allowStartBackend)) {
      resumeBackendProxyAfterLocalCommand();
      std::cerr << "backend control channel is unavailable" << std::endl;
      pendingConsoleOtaFlashSlot_ = 0;
      return;
    }
    const CommandExecutor::CommandRunResult flashResult = manager_.executeCommand({
      QStringLiteral("ota"),
      QStringLiteral("flash"),
      QString::number(pendingConsoleOtaFlashSlot_)
    });
    manager_.releaseBackendControlConnection();
    resumeBackendProxyAfterLocalCommand();
    if (!flashResult.stdoutText.isEmpty()) std::cout << flashResult.stdoutText.toStdString();
    if (!flashResult.stderrText.isEmpty()) std::cerr << flashResult.stderrText.toStdString();
    pendingConsoleOtaFlashSlot_ = 0;
    return;
  }
  if (pendingConsoleOtaFlashSlot_ > 0
      && (normalizedAnswer == QStringLiteral("no") || normalizedAnswer == QStringLiteral("n"))) {
    std::cout << "OTA flash skipped." << std::endl;
    pendingConsoleOtaFlashSlot_ = 0;
    return;
  }
  if (pendingConsoleOtaFlashSlot_ > 0) {
    pendingConsoleOtaFlashSlot_ = 0;
  }

  const ShellCommandResolution resolution = ShellCommand::resolve(line, &consoleMode_);
  if (!resolution.localOutput.isEmpty()) {
    std::cout << resolution.localOutput.toStdString() << std::endl;
  }
  if (resolution.shouldExit) {
    std::cout << "Leaving cloud agent console." << std::endl;
    QMetaObject::invokeMethod(QCoreApplication::instance(), "quit", Qt::QueuedConnection);
    return;
  }
  if (!resolution.handled || resolution.args.isEmpty()) return;

  const bool allowStartBackend = manager_.shouldAutoStartBackend();
  releaseBackendProxyForLocalCommand();
  if (!manager_.ensureBackendAvailable(allowStartBackend)) {
    resumeBackendProxyAfterLocalCommand();
    std::cerr << "backend control channel is unavailable" << std::endl;
    return;
  }

  const CommandExecutor::CommandRunResult result = manager_.executeCommand(resolution.args);
  manager_.releaseBackendControlConnection();
  resumeBackendProxyAfterLocalCommand();
  if (!result.stdoutText.isEmpty()) std::cout << result.stdoutText.toStdString();
  if (!result.stderrText.isEmpty()) std::cerr << result.stderrText.toStdString();
  if (result.detail.value(QStringLiteral("otaFirmwareSelectionRequired")).toBool(false)) {
    pendingConsoleOtaFirmwareCandidates_.clear();
    const QJsonArray candidates = result.detail.value(QStringLiteral("otaFirmwareCandidates")).toArray();
    for (const QJsonValue& value : candidates) pendingConsoleOtaFirmwareCandidates_ << value.toString();
    pendingConsoleOtaFirmwareArgs_.clear();
    const QJsonArray originalArgs = result.detail.value(QStringLiteral("otaOriginalArgs")).toArray();
    for (const QJsonValue& value : originalArgs) pendingConsoleOtaFirmwareArgs_ << value.toString();
  }
  if (result.detail.value(QStringLiteral("otaFlashPrompt")).toBool(false)) {
    pendingConsoleOtaFlashSlot_ = result.detail.value(QStringLiteral("otaFlashSlot")).toInt();
  }
}

void CloudAgentController::connectToCloud() {
  if (socket_->state() != QAbstractSocket::UnconnectedState) {
    socket_->abort();
  }
  std::cout << "cloud TCP agent connecting to " << cloudHost_.toStdString()
            << ':' << cloudPort_ << " as board " << boardId_.toStdString() << " ..." << std::endl;
  socket_->connectToHost(cloudHost_, cloudPort_);
}

void CloudAgentController::sendRegistration() {
  QJsonObject message;
  message.insert(QStringLiteral("type"), QStringLiteral("register_board"));
  message.insert(QStringLiteral("boardId"), boardId_);
  if (!boardToken_.isEmpty()) message.insert(QStringLiteral("token"), boardToken_);
  message.insert(QStringLiteral("agent"), QStringLiteral("headless_app"));
  message.insert(QStringLiteral("transport"), QStringLiteral("tcp-json-frame"));
  message.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(message);
  sendHeartbeat();
  sendStatusSnapshot();
  heartbeatTimer_->start();
  statusTimer_->start();
  std::cout << "cloud TCP agent registration sent." << std::endl;
}

void CloudAgentController::sendHeartbeat() {
  QJsonObject message;
  message.insert(QStringLiteral("type"), QStringLiteral("heartbeat"));
  message.insert(QStringLiteral("boardId"), boardId_);
  message.insert(QStringLiteral("agent"), QStringLiteral("headless_app"));
  message.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(message);
}

void CloudAgentController::sendStatusSnapshot() {
  if (backendProxySocket_ && backendProxySocket_->state() != QAbstractSocket::ConnectedState) {
    QString errorMessage;
    if (!ensureBackendProxyConnected(&errorMessage)) {
      std::cerr << "failed to connect sensor-status mirror to backend: "
                << errorMessage.toStdString() << std::endl;
    }
  }
  if (backendProxySocket_ && backendProxySocket_->state() == QAbstractSocket::ConnectedState) {
    const QString requestId = QStringLiteral("headless-status-%1").arg(QDateTime::currentMSecsSinceEpoch());
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("request"));
    request.insert(QStringLiteral("id"), requestId);
    request.insert(QStringLiteral("action"), QStringLiteral("status_snapshot"));
    request.insert(QStringLiteral("params"), QJsonObject{{QStringLiteral("refreshFirst"), true}});
    backendStatusRequestIds_.insert(requestId);
    if (backendProxySocket_->write(packTcpJsonFrame(request)) < 0) {
      backendStatusRequestIds_.remove(requestId);
      std::cerr << "failed to request periodic backend status: "
                << backendProxySocket_->errorString().toStdString() << std::endl;
      return;
    }
    backendProxySocket_->flush();
    QTimer::singleShot(10000, this, [this, requestId]() {
      backendStatusRequestIds_.remove(requestId);
    });
    return;
  }
  const CommandExecutor::CommandRunResult result = manager_.executeCommand({QStringLiteral("backend"), QStringLiteral("status")});
  manager_.releaseBackendControlConnection();
  resumeBackendProxyAfterLocalCommand();
  QJsonObject message;
  message.insert(QStringLiteral("type"), QStringLiteral("status_report"));
  message.insert(QStringLiteral("boardId"), boardId_);
  message.insert(QStringLiteral("ok"), result.exitCode == 0);
  message.insert(QStringLiteral("exitCode"), result.exitCode);
  message.insert(QStringLiteral("stdout"), result.stdoutText);
  message.insert(QStringLiteral("stderr"), result.stderrText);
  if (!result.detail.isEmpty()) message.insert(QStringLiteral("detail"), result.detail);
  message.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(message);
  if (!result.detail.isEmpty()) sendDeviceStatusReportFromStatusDetail(result.detail);
}

void CloudAgentController::sendDeviceStatusReport(const QJsonArray& devices, const QString& reason) {
  if (devices.isEmpty()) return;
  QJsonObject message;
  message.insert(QStringLiteral("type"), QStringLiteral("device_status_report"));
  message.insert(QStringLiteral("boardId"), boardId_);
  message.insert(QStringLiteral("reason"), reason);
  message.insert(QStringLiteral("devices"), devices);
  message.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(message);
}

void CloudAgentController::sendDeviceStatusReportFromBackendEvent(const QJsonObject& payload) {
  if (payload.value(QStringLiteral("kind")).toString() != QStringLiteral("event")) return;
  const QJsonObject data = payload.value(QStringLiteral("data")).toObject();
  if (data.isEmpty()) return;

  const QString uuidSuffix = data.value(QStringLiteral("uuid_suffix")).toString(
    data.value(QStringLiteral("uuidSuffix")).toString(
      data.value(QStringLiteral("uuid")).toString())).trimmed();
  if (uuidSuffix.isEmpty()) return;

  QJsonObject device;
  device.insert(QStringLiteral("uuidSuffix"), uuidSuffix);
  device.insert(QStringLiteral("uuid_suffix"), uuidSuffix);
  const QString uuidFull = data.value(QStringLiteral("uuid_full")).toString(
    data.value(QStringLiteral("uuidFull")).toString()).trimmed();
  if (!uuidFull.isEmpty()) {
    device.insert(QStringLiteral("uuidFull"), uuidFull);
    device.insert(QStringLiteral("uuid_full"), uuidFull);
  }
  const QString ip = data.value(QStringLiteral("ip")).toString().trimmed();
  if (!ip.isEmpty()) device.insert(QStringLiteral("ip"), ip);
  const QString state = data.value(QStringLiteral("state")).toString().trimmed().toLower();
  const bool online = state != QStringLiteral("disconnected") && state != QStringLiteral("offline");
  device.insert(QStringLiteral("online"), online);
  device.insert(QStringLiteral("lastSeenMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  device.insert(QStringLiteral("sourceEvent"), payload.value(QStringLiteral("event")).toString());

  QJsonArray devices;
  devices.append(device);
  sendDeviceStatusReport(devices, QStringLiteral("backend_event"));
}

void CloudAgentController::sendDeviceStatusReportFromStatusDetail(const QJsonObject& detail) {
  const QJsonObject response = detail.value(QStringLiteral("response")).toObject();
  const QJsonObject result = response.value(QStringLiteral("result")).toObject();
  QJsonArray devices;

  const QJsonObject grouped = result.value(QStringLiteral("devices")).toObject();
  const QJsonArray groupedDevices = grouped.value(QStringLiteral("devices")).toArray();
  for (const QJsonValue& value : groupedDevices) {
    if (value.isObject()) devices.append(value.toObject());
  }

  const QJsonArray flatDevices = result.value(QStringLiteral("devices")).toArray();
  for (const QJsonValue& value : flatDevices) {
    if (value.isObject()) devices.append(value.toObject());
  }

  sendDeviceStatusReport(devices, QStringLiteral("backend_status"));
}

bool CloudAgentController::sendJson(const QJsonObject& message) {
  if (!socket_ || socket_->state() != QAbstractSocket::ConnectedState) return false;

  const bool droppable = isDroppableCloudStreamMessage(message);
  const qint64 pendingBytes = socket_->bytesToWrite();
  if (droppable && pendingBytes >= kCloudTxSoftLimitBytes) {
    ++droppedCloudStreamMessages_;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (nowMs - lastCloudBackpressureLogMs_ >= 10000) {
      std::cerr << "cloud TX backpressure: dropped " << droppedCloudStreamMessages_
                << " stream message(s), pending=" << pendingBytes << " bytes" << std::endl;
      droppedCloudStreamMessages_ = 0;
      lastCloudBackpressureLogMs_ = nowMs;
    }
    return false;
  }
  if (pendingBytes >= kCloudTxHardLimitBytes) {
    std::cerr << "cloud TX hard limit reached; reconnecting to bound memory, pending="
              << pendingBytes << " bytes" << std::endl;
    socket_->abort();
    return false;
  }

  const QByteArray frame = packTcpJsonFrame(message);
  if (frame.size() > kCloudTxHardLimitBytes ||
      pendingBytes + frame.size() > kCloudTxHardLimitBytes) {
    if (droppable) {
      ++droppedCloudStreamMessages_;
      return false;
    }
    std::cerr << "cloud control frame exceeds bounded TX capacity; reconnecting" << std::endl;
    socket_->abort();
    return false;
  }
  // QTcpSocket drains asynchronously; avoiding flush() per frame lets Qt and
  // the kernel batch writes, which materially lowers CPU/syscall cost at scale.
  return socket_->write(frame) == frame.size();
}

bool CloudAgentController::tryTakeJson(QJsonObject* message) {
  while (rxBuffer_.size() >= 4) {
    quint32 size = static_cast<quint8>(rxBuffer_[0]);
    size = (size << 8) | static_cast<quint8>(rxBuffer_[1]);
    size = (size << 8) | static_cast<quint8>(rxBuffer_[2]);
    size = (size << 8) | static_cast<quint8>(rxBuffer_[3]);
    if (size == 0 || size > 16u * 1024u * 1024u) {
      rxBuffer_.clear();
      return false;
    }
    if (rxBuffer_.size() < 4 + static_cast<int>(size)) return false;

    const QByteArray payload = rxBuffer_.mid(4, static_cast<int>(size));
    rxBuffer_.remove(0, 4 + static_cast<int>(size));

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
      return false;
    }
    if (message) *message = document.object();
    return true;
  }
  return false;
}

void CloudAgentController::sendCommandResult(const QString& commandId,
                                             const QStringList& args,
                                             int exitCode,
                                             const QString& stdoutText,
                                             const QString& stderrText,
                                             const QJsonObject& detail) {
  QJsonArray argsArray;
  for (const QString& arg : args) argsArray.append(arg);

  QJsonObject message;
  message.insert(QStringLiteral("type"), QStringLiteral("command_result"));
  message.insert(QStringLiteral("id"), commandId);
  message.insert(QStringLiteral("boardId"), boardId_);
  message.insert(QStringLiteral("ok"), exitCode == 0);
  message.insert(QStringLiteral("exitCode"), exitCode);
  message.insert(QStringLiteral("stdout"), stdoutText);
  message.insert(QStringLiteral("stderr"), stderrText);
  message.insert(QStringLiteral("args"), argsArray);
  if (!detail.isEmpty()) message.insert(QStringLiteral("detail"), detail);
  message.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(message);
}

bool CloudAgentController::ensureBackendProxyConnected(QString* errorMessage) {
  if (backendProxySocket_->state() == QAbstractSocket::ConnectedState) return true;

  backendProxyRxBuffer_.clear();
  backendProxySocket_->abort();
  const RuntimeConfig& cfg = manager_.runtimeConfig();
  QString host = cfg.controlEndpoint.host.trimmed();
  if (host.isEmpty() || host == QStringLiteral("0.0.0.0") || host == QStringLiteral("::") || host == QStringLiteral("[::]")) {
    host = QStringLiteral("127.0.0.1");
  }
  const quint16 port = static_cast<quint16>(cfg.controlEndpoint.port);
  if (port == 0) {
    if (errorMessage) *errorMessage = QStringLiteral("backend control port is not configured");
    return false;
  }
  backendProxySocket_->connectToHost(host, port);
  if (!backendProxySocket_->waitForConnected(3000)) {
    if (errorMessage) *errorMessage = backendProxySocket_->errorString();
    return false;
  }
  // The headless bridge archives complete DAT frames and does not render
  // waveform previews.  Explicitly select that stream role so backend avoids
  // encoding and forwarding both representations of every sensor packet.
  const QString streamRequestId = QStringLiteral("headless-stream-options-%1")
    .arg(QDateTime::currentMSecsSinceEpoch());
  QJsonObject streamRequest;
  streamRequest.insert(QStringLiteral("kind"), QStringLiteral("request"));
  streamRequest.insert(QStringLiteral("id"), streamRequestId);
  streamRequest.insert(QStringLiteral("action"), QStringLiteral("set_options"));
  streamRequest.insert(QStringLiteral("params"), QJsonObject{
    {QStringLiteral("ui_wave_samples"), false},
    {QStringLiteral("sensor_dat_frames"), true},
    {QStringLiteral("ui_raw_sensor_bytes"), false}
  });
  backendInternalRequestIds_.insert(streamRequestId);
  if (backendProxySocket_->write(packTcpJsonFrame(streamRequest)) < 0) {
    backendInternalRequestIds_.remove(streamRequestId);
    if (errorMessage) *errorMessage = backendProxySocket_->errorString();
    backendProxySocket_->abort();
    return false;
  }
  backendProxySocket_->flush();
  return true;
}

void CloudAgentController::restoreBackendArchiveStream() {
  if (!backendProxySocket_ || backendProxySocket_->state() != QAbstractSocket::ConnectedState) return;
  const QString requestId = QStringLiteral("headless-archive-options-%1")
    .arg(QDateTime::currentMSecsSinceEpoch());
  QJsonObject request;
  request.insert(QStringLiteral("kind"), QStringLiteral("request"));
  request.insert(QStringLiteral("id"), requestId);
  request.insert(QStringLiteral("action"), QStringLiteral("set_options"));
  request.insert(QStringLiteral("params"), QJsonObject{
    {QStringLiteral("ui_wave_samples"), false},
    {QStringLiteral("sensor_dat_frames"), true},
    {QStringLiteral("ui_raw_sensor_bytes"), false}
  });
  backendInternalRequestIds_.insert(requestId);
  if (backendProxySocket_->write(packTcpJsonFrame(request)) < 0) {
    backendInternalRequestIds_.remove(requestId);
  }
}

void CloudAgentController::sendBackendProxyRequest(const QString& cloudRequestId,
                                                   const QString& clientId,
                                                   const QJsonObject& payload) {
  QString errorMessage;
  if (!ensureBackendProxyConnected(&errorMessage)) {
    sendBackendProxyError(cloudRequestId, clientId, QStringLiteral("failed to connect to backend: %1").arg(errorMessage));
    return;
  }
  const QString backendRequestId = payload.value(QStringLiteral("id")).toString(cloudRequestId).trimmed();
  if (!backendRequestId.isEmpty()) backendRequestClientById_.insert(backendRequestId, clientId);
  if (!clientId.isEmpty()) backendProxyClientIds_.insert(clientId);
  if (!backendRequestId.isEmpty() && !clientId.isEmpty()) {
    QTimer::singleShot(30000, this, [this, backendRequestId, clientId]() {
      const auto it = backendRequestClientById_.constFind(backendRequestId);
      if (it == backendRequestClientById_.constEnd() || it.value() != clientId) return;
      backendRequestClientById_.remove(backendRequestId);
      sendBackendProxyError(backendRequestId, clientId, QStringLiteral("backend request timed out after 30 seconds"));
    });
  }

  if (backendProxySocket_->write(packTcpJsonFrame(payload)) < 0) {
    sendBackendProxyError(cloudRequestId, clientId, QStringLiteral("failed to write backend request: %1").arg(backendProxySocket_->errorString()));
    return;
  }
  backendProxySocket_->flush();
}

void CloudAgentController::releaseBackendProxyForLocalCommand() {
  if (!backendProxySocket_) return;
  if (backendProxySocket_->state() == QAbstractSocket::UnconnectedState) return;
  failPendingBackendProxyRequests(QStringLiteral("backend proxy was paused for local headless command"));
  backendProxyRxBuffer_.clear();
  backendProxySocket_->abort();
  QThread::msleep(150);
}

void CloudAgentController::resumeBackendProxyAfterLocalCommand() {
  if (!backendProxySocket_) return;
  if (backendProxySocket_->state() == QAbstractSocket::ConnectedState) return;
  QThread::msleep(150);
  QString errorMessage;
  if (!ensureBackendProxyConnected(&errorMessage)) {
    std::cerr << "failed to resume sensor-status mirror: "
              << errorMessage.toStdString() << std::endl;
    return;
  }
  sendStatusSnapshot();
}

void CloudAgentController::failPendingBackendProxyRequests(const QString& messageText) {
  if (backendRequestClientById_.isEmpty()) return;
  const auto pending = backendRequestClientById_;
  backendRequestClientById_.clear();
  for (auto it = pending.constBegin(); it != pending.constEnd(); ++it) {
    sendBackendProxyError(it.key(), it.value(), messageText);
  }
}

void CloudAgentController::handleBackendRequestMessage(const QJsonObject& message) {
  const QString cloudRequestId = message.value(QStringLiteral("id")).toString(QStringLiteral("backend-request-without-id"));
  const QString clientId = message.value(QStringLiteral("clientId")).toString();
  const QJsonObject payload = message.value(QStringLiteral("payload")).toObject();
  if (payload.isEmpty()) {
    sendBackendProxyError(cloudRequestId, clientId, QStringLiteral("backend_request payload is empty"));
    return;
  }

  if (payload.value(QStringLiteral("kind")).toString() == QStringLiteral("coords")) {
    QSet<QString> targets;
    const QString dstClient = payload.value(QStringLiteral("dstClient")).toString().trimmed();
    if (!dstClient.isEmpty()) targets.insert(dstClient);
    targets.insert(kUwbHostClientId);
    for (const QString& knownClient : backendProxyClientIds_) {
      if (!knownClient.trimmed().isEmpty()) targets.insert(knownClient.trimmed());
    }
    for (const QString& target : targets) {
      sendBackendMessageToClient(target, payload, cloudRequestId);
    }
    return;
  }

  if (payload.value(QStringLiteral("kind")).toString() == QStringLiteral("config")) {
    QJsonObject configPayload = payload;
    if (!configPayload.contains(QStringLiteral("srcClient"))) {
      configPayload.insert(QStringLiteral("srcClient"), clientId.trimmed().isEmpty() ? kUwbHostClientId : clientId.trimmed());
    }
    sendBackendMessageToClient(kUwbCloudClientId, configPayload, cloudRequestId);
    return;
  }

  if (backendProxySocket_->state() != QAbstractSocket::ConnectedState) {
    const bool allowStartBackend = manager_.shouldAutoStartBackend();
    if (!manager_.ensureBackendAvailable(allowStartBackend)) {
      sendBackendProxyError(cloudRequestId, clientId, QStringLiteral("backend control channel is unavailable"));
      return;
    }
    manager_.releaseBackendControlConnection();
    QThread::msleep(150);
  }
  sendBackendProxyRequest(cloudRequestId, clientId, payload);
}

void CloudAgentController::handleBackendProxyReadyRead() {
  backendProxyRxBuffer_ += backendProxySocket_->readAll();
  QJsonObject payload;
  while (tryTakeBackendProxyJson(&payload)) {
    forwardBackendProxyMessage(payload);
  }
}

bool CloudAgentController::tryTakeBackendProxyJson(QJsonObject* message) {
  while (backendProxyRxBuffer_.size() >= 4) {
    quint32 size = static_cast<quint8>(backendProxyRxBuffer_[0]);
    size = (size << 8) | static_cast<quint8>(backendProxyRxBuffer_[1]);
    size = (size << 8) | static_cast<quint8>(backendProxyRxBuffer_[2]);
    size = (size << 8) | static_cast<quint8>(backendProxyRxBuffer_[3]);
    if (size == 0 || size > 16u * 1024u * 1024u) {
      backendProxyRxBuffer_.clear();
      return false;
    }
    if (backendProxyRxBuffer_.size() < 4 + static_cast<int>(size)) return false;
    const QByteArray payloadBytes = backendProxyRxBuffer_.mid(4, static_cast<int>(size));
    backendProxyRxBuffer_.remove(0, 4 + static_cast<int>(size));

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(payloadBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
      return false;
    }
    if (message) *message = document.object();
    return true;
  }
  return false;
}

void CloudAgentController::sendBackendMessageToClient(const QString& clientId,
                                                      const QJsonObject& payload,
                                                      const QString& id) {
  if (clientId.trimmed().isEmpty() || payload.isEmpty()) return;
  QJsonObject message;
  message.insert(QStringLiteral("type"), QStringLiteral("backend_message"));
  message.insert(QStringLiteral("boardId"), boardId_);
  message.insert(QStringLiteral("clientId"), clientId.trimmed());
  if (!id.trimmed().isEmpty()) message.insert(QStringLiteral("id"), id.trimmed());
  message.insert(QStringLiteral("ok"), true);
  message.insert(QStringLiteral("payload"), payload);
  message.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  if (!socket_ || socket_->state() != QAbstractSocket::ConnectedState) {
    std::cerr << "cloud TCP not connected; drop backend_message for "
              << clientId.trimmed().toStdString() << std::endl;
    return;
  }
  sendJson(message);
}

void CloudAgentController::sendSensorStatusMirror(const QJsonObject& payload) {
  if (payload.isEmpty() || !socket_ || socket_->state() != QAbstractSocket::ConnectedState) return;
  QJsonObject mirror;
  mirror.insert(QStringLiteral("type"), QStringLiteral("backend_message"));
  mirror.insert(QStringLiteral("boardId"), boardId_);
  mirror.insert(QStringLiteral("sensorStatusMirror"), true);
  mirror.insert(QStringLiteral("payload"), payload);
  mirror.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(mirror);
}

void CloudAgentController::reportComponentException(const QString& category, const QString& messageText) {
  if (!socket_ || socket_->state() != QAbstractSocket::ConnectedState) return;
  QJsonObject report;
  report.insert(QStringLiteral("type"), QStringLiteral("component_exception"));
  report.insert(QStringLiteral("boardId"), boardId_);
  report.insert(QStringLiteral("component"), QStringLiteral("headless"));
  report.insert(QStringLiteral("category"), category);
  report.insert(QStringLiteral("message"), messageText);
  report.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(report);
}

void CloudAgentController::acknowledgeBackendDelivery(const QJsonObject& payload) {
  if (!payload.value(QStringLiteral("requires_ack")).toBool(false)) return;
  const QString deliveryId = payload.value(QStringLiteral("delivery_id")).toString().trimmed();
  if (deliveryId.isEmpty()) return;

  if (backendProxySocket_ && backendProxySocket_->state() == QAbstractSocket::ConnectedState) {
    const QString requestId = QStringLiteral("delivery-ack-%1").arg(deliveryId);
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("request"));
    request.insert(QStringLiteral("id"), requestId);
    request.insert(QStringLiteral("action"), QStringLiteral("delivery_ack"));
    request.insert(QStringLiteral("params"), QJsonObject{
      {QStringLiteral("delivery_id"), deliveryId},
      {QStringLiteral("hop"), QStringLiteral("backend_to_headless")},
      {QStringLiteral("status"), QStringLiteral("OK")}
    });
    backendDeliveryAckRequestIds_.insert(requestId);
    backendProxySocket_->write(packTcpJsonFrame(request));
    backendProxySocket_->flush();
  }

  QJsonObject ack;
  ack.insert(QStringLiteral("type"), QStringLiteral("delivery_ack"));
  ack.insert(QStringLiteral("boardId"), boardId_);
  ack.insert(QStringLiteral("deliveryId"), deliveryId);
  ack.insert(QStringLiteral("hop"), QStringLiteral("backend_to_headless"));
  ack.insert(QStringLiteral("status"), QStringLiteral("OK"));
  ack.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(ack);
}

bool CloudAgentController::forwardUwbResultAsRange(const QJsonObject& payload) {
  if (payload.value(QStringLiteral("kind")).toString() != QStringLiteral("event") ||
      payload.value(QStringLiteral("event")).toString() != QStringLiteral("uwb_result")) {
    return false;
  }

  const QJsonObject data = payload.value(QStringLiteral("data")).toObject();
  if (data.isEmpty()) return false;

  const quint32 selfAddr = static_cast<quint32>(data.value(QStringLiteral("self_addr")).toDouble());
  const quint32 targetAddr = static_cast<quint32>(data.value(QStringLiteral("target_addr")).toDouble());
  const double distance = data.value(QStringLiteral("distance")).toDouble();
  const int channel = data.value(QStringLiteral("channel")).toInt(0);
  const qint64 timestampMs = data.contains(QStringLiteral("backend_event_ms"))
    ? static_cast<qint64>(data.value(QStringLiteral("backend_event_ms")).toDouble())
    : static_cast<qint64>(QDateTime::currentMSecsSinceEpoch());

  if (selfAddr == 0 || targetAddr == 0 || !(distance > 0.0)) return false;

  QJsonObject range;
  range.insert(QStringLiteral("kind"), QStringLiteral("range"));
  range.insert(QStringLiteral("a"), static_cast<double>(targetAddr));
  range.insert(QStringLiteral("b"), static_cast<double>(selfAddr));
  range.insert(QStringLiteral("d"), distance);
  if (data.contains(QStringLiteral("raw_distance"))) {
    const double rawDistance = data.value(QStringLiteral("raw_distance")).toDouble();
    if (rawDistance > 0.0) range.insert(QStringLiteral("raw_d"), rawDistance);
  }
  range.insert(QStringLiteral("ch"), channel);
  range.insert(QStringLiteral("ts"), timestampMs);
  range.insert(QStringLiteral("srcClient"), kUwbHostClientId);

  const QString id = QStringLiteral("range-%1").arg(timestampMs);
  QSet<QString> targets;
  targets.insert(kUwbCloudClientId);
  targets.insert(kUwbHostClientId);
  for (const QString& clientId : backendProxyClientIds_) {
    if (!clientId.trimmed().isEmpty()) targets.insert(clientId.trimmed());
  }
  for (const QString& target : targets) {
    sendBackendMessageToClient(target, range, id);
  }
  return true;
}

void CloudAgentController::forwardBackendProxyMessage(const QJsonObject& payload) {
  acknowledgeBackendDelivery(payload);
  const QString kind = payload.value(QStringLiteral("kind")).toString();
  const QString eventName = payload.value(QStringLiteral("event")).toString();
  const bool sensorStatusEvent = kind == QStringLiteral("event") &&
    (eventName == QStringLiteral("sensor_uuid") ||
     eventName == QStringLiteral("sensor_battery") ||
     eventName == QStringLiteral("sensor_status") ||
     eventName == QStringLiteral("sensor_runtime_status") ||
     eventName == QStringLiteral("sensor_offline") ||
     eventName == QStringLiteral("sensor_disconnected"));

  // Persist sensor state independently of WebServer/backend proxy subscribers.
  if (sensorStatusEvent) sendSensorStatusMirror(payload);

  QSet<QString> sentClientIds;
  auto sendToClient = [this, &payload, &sentClientIds](const QString& clientId) {
    if (clientId.isEmpty()) return;
    if (sentClientIds.contains(clientId)) return;
    sentClientIds.insert(clientId);
    QJsonObject message;
    message.insert(QStringLiteral("type"), QStringLiteral("backend_message"));
    message.insert(QStringLiteral("boardId"), boardId_);
    message.insert(QStringLiteral("clientId"), clientId);
    message.insert(QStringLiteral("payload"), payload);
    message.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
    sendJson(message);
  };

  if (kind == QStringLiteral("response")) {
    const QString responseId = payload.value(QStringLiteral("id")).toString();
    if (backendInternalRequestIds_.remove(responseId)) return;
    if (backendDeliveryAckRequestIds_.remove(responseId)) {
      QJsonObject ack;
      ack.insert(QStringLiteral("type"), QStringLiteral("delivery_ack"));
      ack.insert(QStringLiteral("boardId"), boardId_);
      ack.insert(QStringLiteral("deliveryId"), payload.value(QStringLiteral("result")).toObject()
        .value(QStringLiteral("delivery_id")).toString());
      ack.insert(QStringLiteral("hop"), QStringLiteral("headless_to_backend_ack_confirmed"));
      ack.insert(QStringLiteral("status"), payload.value(QStringLiteral("status")).toString() == QStringLiteral("ok")
        ? QStringLiteral("OK") : QStringLiteral("ERROR"));
      ack.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
      sendJson(ack);
      return;
    }
    if (backendStatusRequestIds_.remove(responseId)) {
      const bool ok = payload.value(QStringLiteral("status")).toString() == QStringLiteral("ok");
      QJsonObject detail;
      detail.insert(QStringLiteral("command"), QStringLiteral("backend status"));
      detail.insert(QStringLiteral("ok"), ok);
      detail.insert(QStringLiteral("response"), payload);

      QJsonObject report;
      report.insert(QStringLiteral("type"), QStringLiteral("status_report"));
      report.insert(QStringLiteral("boardId"), boardId_);
      report.insert(QStringLiteral("ok"), ok);
      report.insert(QStringLiteral("exitCode"), ok ? 0 : 1);
      report.insert(QStringLiteral("stdout"), QStringLiteral("periodic backend status through active proxy\n"));
      report.insert(QStringLiteral("stderr"), QString());
      report.insert(QStringLiteral("detail"), detail);
      report.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
      sendJson(report);
      if (ok) {
        sendDeviceStatusReportFromStatusDetail(detail);
        const QJsonObject result = payload.value(QStringLiteral("result")).toObject();
        const QJsonArray sensors = result.value(QStringLiteral("devices")).toObject()
          .value(QStringLiteral("sensors")).toArray();
        for (const QJsonValue& value : sensors) {
          if (!value.isObject()) continue;
          QJsonObject data = value.toObject();
          if (!data.contains(QStringLiteral("time")) && data.contains(QStringLiteral("status_time"))) {
            data.insert(QStringLiteral("time"), data.value(QStringLiteral("status_time")));
          }
          QJsonObject statusEvent;
          statusEvent.insert(QStringLiteral("kind"), QStringLiteral("event"));
          statusEvent.insert(QStringLiteral("event"), QStringLiteral("sensor_runtime_status"));
          statusEvent.insert(QStringLiteral("data"), data);
          sendSensorStatusMirror(statusEvent);
        }
      }
      return;
    }
  }
  const bool forwardedUwbRange = forwardUwbResultAsRange(payload);
  if (kind == QStringLiteral("event") &&
      payload.value(QStringLiteral("event")).toString() == QStringLiteral("sensor_dat_frame")) {
    forwardSensorDataToCloudStorage(payload);
    return;
  }
  auto sendLocalRangeFallback = [&]() {
    if (kind == QStringLiteral("range") || kind == QStringLiteral("range_batch")) {
      QJsonObject rangePayload = payload;
      if (!rangePayload.contains(QStringLiteral("srcClient"))) {
        rangePayload.insert(QStringLiteral("srcClient"), kUwbHostClientId);
      }
      QSet<QString> targets;
      targets.insert(kUwbCloudClientId);
      targets.insert(kUwbHostClientId);
      for (const QString& clientId : backendProxyClientIds_) {
        if (!clientId.trimmed().isEmpty()) targets.insert(clientId.trimmed());
      }
      const QString id = rangePayload.value(QStringLiteral("id")).toString();
      for (const QString& target : targets) {
        sendBackendMessageToClient(target, rangePayload, id);
      }
    }
  };

  if (kind == QStringLiteral("event")) {
    sendDeviceStatusReportFromBackendEvent(payload);
    for (const QString& clientId : backendProxyClientIds_) {
      sendToClient(clientId);
    }
    if (!forwardedUwbRange) sendLocalRangeFallback();
    return;
  }

  QString clientId;
  if (kind == QStringLiteral("response")) {
    const QString id = payload.value(QStringLiteral("id")).toString();
    clientId = backendRequestClientById_.take(id);
  }
  if (clientId.isEmpty() && backendProxyClientIds_.size() == 1) {
    clientId = *backendProxyClientIds_.constBegin();
  }

  if (!clientId.isEmpty()) {
    sendToClient(clientId);
  }
  sendLocalRangeFallback();
}

void CloudAgentController::forwardSensorDataToCloudStorage(const QJsonObject& payload) {
  if (!socket_ || socket_->state() != QAbstractSocket::ConnectedState) return;
  const QJsonObject data = payload.value(QStringLiteral("data")).toObject();
  if (data.isEmpty()) return;

  QJsonObject message;
  message.insert(QStringLiteral("type"), QStringLiteral("sensor_data"));
  message.insert(QStringLiteral("boardId"), boardId_);
  message.insert(QStringLiteral("payload"), data);
  message.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(message);
}

void CloudAgentController::sendBackendProxyError(const QString& cloudRequestId,
                                                 const QString& clientId,
                                                 const QString& messageText) {
  QJsonObject backendError;
  backendError.insert(QStringLiteral("kind"), QStringLiteral("response"));
  backendError.insert(QStringLiteral("id"), cloudRequestId);
  backendError.insert(QStringLiteral("status"), QStringLiteral("error"));
  backendError.insert(QStringLiteral("error"), QJsonObject{
    {QStringLiteral("code"), QStringLiteral("cloud_backend_proxy_error")},
    {QStringLiteral("message"), messageText}
  });

  QJsonObject message;
  message.insert(QStringLiteral("type"), QStringLiteral("backend_message"));
  message.insert(QStringLiteral("boardId"), boardId_);
  message.insert(QStringLiteral("clientId"), clientId);
  message.insert(QStringLiteral("payload"), backendError);
  message.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
  sendJson(message);
}

void CloudAgentController::handleJsonMessage(const QJsonObject& message) {
  const QString type = message.value(QStringLiteral("type")).toString();
  if (type == QStringLiteral("client_disconnected")) {
    const QString clientId = message.value(QStringLiteral("clientId")).toString().trimmed();
    if (!clientId.isEmpty()) {
      backendProxyClientIds_.remove(clientId);
      for (auto it = backendRequestClientById_.begin(); it != backendRequestClientById_.end();) {
        if (it.value() == clientId) it = backendRequestClientById_.erase(it);
        else ++it;
      }
    }
    if (backendProxyClientIds_.isEmpty()) restoreBackendArchiveStream();
    return;
  }
  if (type == QStringLiteral("command")) {
    handleCommandMessage(message);
    return;
  }
  if (type == QStringLiteral("service_action")) {
    handleServiceActionMessage(message);
    return;
  }
  if (type == QStringLiteral("backend_request")) {
    handleBackendRequestMessage(message);
    return;
  }
  if (type == QStringLiteral("register_ack")) {
    const bool ok = message.value(QStringLiteral("ok")).toBool(false);
    if (ok) {
      std::cout << "cloud TCP agent registration accepted." << std::endl;
      QString errorMessage;
      if (!ensureBackendProxyConnected(&errorMessage)) {
        std::cerr << "backend archive subscription unavailable: "
                  << errorMessage.toStdString() << std::endl;
      }
    } else {
      const QString reason = message.value(QStringLiteral("message")).toString(
        message.value(QStringLiteral("stderr")).toString(QStringLiteral("registration rejected")));
      std::cerr << "cloud TCP agent registration rejected: " << reason.trimmed().toStdString() << std::endl;
    }
    return;
  }
  if (type == QStringLiteral("delivery_ack")) {
    const QString deliveryId = message.value(QStringLiteral("deliveryId")).toString();
    const QString hop = message.value(QStringLiteral("hop")).toString();
    std::cout << "delivery ACK received from gateway: hop=" << hop.toStdString()
              << " delivery_id=" << deliveryId.toStdString() << " status=OK" << std::endl;
    return;
  }
  if (type == QStringLiteral("ping")) {
    QJsonObject pong;
    pong.insert(QStringLiteral("type"), QStringLiteral("pong"));
    pong.insert(QStringLiteral("boardId"), boardId_);
    pong.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));
    sendJson(pong);
    return;
  }
  if (type == QStringLiteral("request_status")) {
    sendStatusSnapshot();
  }
}

void CloudAgentController::handleServiceActionMessage(const QJsonObject& message) {
  const QString id = message.value(QStringLiteral("id")).toString(QStringLiteral("service-action-without-id"));
  const QString target = message.value(QStringLiteral("target")).toString().trimmed().toLower();
  const QString action = message.value(QStringLiteral("action")).toString().trimmed().toLower();
  const QString service = serviceNameForTarget(target);

  QJsonObject out;
  out.insert(QStringLiteral("type"), QStringLiteral("service_action_result"));
  out.insert(QStringLiteral("id"), id);
  out.insert(QStringLiteral("boardId"), boardId_);
  out.insert(QStringLiteral("target"), target);
  out.insert(QStringLiteral("action"), action);
  out.insert(QStringLiteral("service"), service);
  out.insert(QStringLiteral("timestampMs"), static_cast<qint64>(QDateTime::currentMSecsSinceEpoch()));

  if (service.isEmpty() || !serviceActionAllowed(action)) {
    out.insert(QStringLiteral("ok"), false);
    out.insert(QStringLiteral("message"), QStringLiteral("unsupported service action"));
    out.insert(QStringLiteral("stderr"), QStringLiteral("unsupported service action\n"));
    sendJson(out);
    return;
  }

#ifdef Q_OS_LINUX
  if (target == QStringLiteral("headless") && (action == QStringLiteral("stop") || action == QStringLiteral("restart"))) {
    out.insert(QStringLiteral("ok"), true);
    out.insert(QStringLiteral("message"), QStringLiteral("accepted"));
    out.insert(QStringLiteral("stdout"), QStringLiteral("accepted; headless connection will close while service %1 runs\n").arg(action));
    sendJson(out);
    QTimer::singleShot(300, this, [service, action]() {
      QProcess::startDetached(QStringLiteral("systemctl"), {action, service});
    });
    return;
  }

  QProcess process;
  QStringList args;
  if (action == QStringLiteral("status")) {
    args << QStringLiteral("status") << service << QStringLiteral("--no-pager") << QStringLiteral("-l");
  } else {
    args << action << service;
  }
  process.start(QStringLiteral("systemctl"), args);
  const bool started = process.waitForStarted(3000);
  if (started) process.waitForFinished(action == QStringLiteral("status") ? 5000 : 10000);
  const QString stdoutText = QString::fromLocal8Bit(process.readAllStandardOutput());
  const QString stderrText = QString::fromLocal8Bit(process.readAllStandardError());
  const int exitCode = started ? process.exitCode() : 127;
  out.insert(QStringLiteral("ok"), started && exitCode == 0);
  out.insert(QStringLiteral("exitCode"), exitCode);
  out.insert(QStringLiteral("stdout"), stdoutText);
  out.insert(QStringLiteral("stderr"), started ? stderrText : QStringLiteral("failed to start systemctl: %1\n").arg(process.errorString()));
  out.insert(QStringLiteral("message"), (started && exitCode == 0) ? QStringLiteral("done") : QStringLiteral("failed"));
  sendJson(out);
#else
  out.insert(QStringLiteral("ok"), false);
  out.insert(QStringLiteral("message"), QStringLiteral("service control is only supported on Linux/systemd"));
  out.insert(QStringLiteral("stderr"), QStringLiteral("service control is only supported on Linux/systemd\n"));
  sendJson(out);
#endif
}

void CloudAgentController::handleCommandMessage(const QJsonObject& message) {
  const QString commandId = message.value(QStringLiteral("id")).toString(QStringLiteral("command-without-id"));
  QString rawLine = message.value(QStringLiteral("line")).toString().trimmed();
  if (rawLine.isEmpty()) {
    const QJsonArray rawArgs = message.value(QStringLiteral("args")).toArray();
    QStringList rawTokens;
    for (const QJsonValue& value : rawArgs) rawTokens.append(value.toString().trimmed());
    rawLine = rawTokens.join(QStringLiteral(" "));
  }
  const QString normalizedLine = rawLine.trimmed().toLower();
  if (pendingRemoteOtaFlashSlot_ > 0
      && (normalizedLine == QStringLiteral("yes") || normalizedLine == QStringLiteral("y"))) {
    const bool allowStartBackend = manager_.shouldAutoStartBackend();
    releaseBackendProxyForLocalCommand();
    if (!manager_.ensureBackendAvailable(allowStartBackend)) {
      resumeBackendProxyAfterLocalCommand();
      pendingRemoteOtaFlashSlot_ = 0;
      sendCommandResult(commandId, {QStringLiteral("yes")}, 1, QString(), QStringLiteral("backend control channel is unavailable\n"));
      return;
    }
    const QStringList flashArgs{
      QStringLiteral("ota"),
      QStringLiteral("flash"),
      QString::number(pendingRemoteOtaFlashSlot_)
    };
    const CommandExecutor::CommandRunResult flashResult = manager_.executeCommand(flashArgs);
    manager_.releaseBackendControlConnection();
    resumeBackendProxyAfterLocalCommand();
    pendingRemoteOtaFlashSlot_ = 0;
    sendCommandResult(commandId, flashArgs, flashResult.exitCode, flashResult.stdoutText, flashResult.stderrText, flashResult.detail);
    return;
  }
  if (pendingRemoteOtaFlashSlot_ > 0
      && (normalizedLine == QStringLiteral("no") || normalizedLine == QStringLiteral("n"))) {
    pendingRemoteOtaFlashSlot_ = 0;
    sendCommandResult(commandId, {QStringLiteral("no")}, 0, QStringLiteral("OTA flash skipped.\n"), QString());
    return;
  }
  if (pendingRemoteOtaFlashSlot_ > 0) {
    pendingRemoteOtaFlashSlot_ = 0;
  }

  QString localOutput;
  bool shouldExit = false;
  bool ok = false;
  const QStringList args = resolveCommandArgs(message, &localOutput, &shouldExit, &ok);
  if (!ok) {
    sendCommandResult(commandId, args, 2, localOutput, QStringLiteral("missing command args or line\n"));
    return;
  }
  if (shouldExit) {
    sendCommandResult(commandId, args, 0, localOutput.isEmpty() ? QStringLiteral("exit ignored in cloud-agent mode\n") : localOutput + QStringLiteral("\n"), QString());
    return;
  }
  if (args.isEmpty()) {
    sendCommandResult(commandId, args, 0, localOutput.endsWith(QLatin1Char('\n')) ? localOutput : localOutput + QStringLiteral("\n"), QString());
    return;
  }

  const bool allowStartBackend = manager_.shouldAutoStartBackend();
  releaseBackendProxyForLocalCommand();
  if (!manager_.ensureBackendAvailable(allowStartBackend)) {
    resumeBackendProxyAfterLocalCommand();
    sendCommandResult(commandId, args, 1, localOutput, QStringLiteral("backend control channel is unavailable\n"));
    return;
  }

  const CommandExecutor::CommandRunResult result = manager_.executeCommand(args);
  manager_.releaseBackendControlConnection();
  resumeBackendProxyAfterLocalCommand();
  if (result.detail.value(QStringLiteral("otaFlashPrompt")).toBool(false)) {
    pendingRemoteOtaFlashSlot_ = result.detail.value(QStringLiteral("otaFlashSlot")).toInt();
  }
  sendCommandResult(commandId, args, result.exitCode, localOutput + result.stdoutText, result.stderrText, result.detail);
}

QStringList CloudAgentController::resolveCommandArgs(const QJsonObject& message,
                                                     QString* localOutput,
                                                     bool* shouldExit,
                                                     bool* ok) {
  if (ok) *ok = false;
  if (localOutput) localOutput->clear();
  if (shouldExit) *shouldExit = false;

  const QJsonArray argsArray = message.value(QStringLiteral("args")).toArray();
  if (!argsArray.isEmpty()) {
    QStringList args;
    for (const QJsonValue& value : argsArray) {
      const QString token = value.toString().trimmed();
      if (!token.isEmpty()) args.append(token);
    }
    if (ok) *ok = !args.isEmpty();
    return args;
  }

  const QString line = message.value(QStringLiteral("line")).toString().trimmed();
  if (line.isEmpty()) return {};

  ShellCommand::Mode mode = shellMode_;
  const ShellCommandResolution resolution = ShellCommand::resolve(line, &mode);
  shellMode_ = mode;
  if (localOutput) *localOutput = resolution.localOutput.isEmpty() ? QString() : resolution.localOutput + QStringLiteral("\n");
  if (shouldExit) *shouldExit = resolution.shouldExit;
  if (ok) *ok = resolution.handled || !resolution.args.isEmpty() || !resolution.localOutput.isEmpty() || resolution.shouldExit;
  return resolution.args;
}
