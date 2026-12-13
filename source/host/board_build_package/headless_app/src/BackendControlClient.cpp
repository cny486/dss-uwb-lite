#include "BackendControlClient.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QNetworkProxy>
#include <QTcpSocket>

namespace {

constexpr quint32 kMaxControlFrameBytes = 16u * 1024u * 1024u;

QString normalizeClientHost(QString host) {
  host = host.trimmed();
  if (host.isEmpty() || host == QStringLiteral("0.0.0.0") || host == QStringLiteral("::") || host == QStringLiteral("[::]")) {
    return QStringLiteral("127.0.0.1");
  }
  return host;
}

}

BackendControlClient::BackendControlClient(QObject* parent)
  : QObject(parent),
    socket_(new QTcpSocket(this)) {
  socket_->setProxy(QNetworkProxy::NoProxy);
}

void BackendControlClient::setEndpoint(const QString& host, quint16 port) {
  host_ = host.trimmed();
  port_ = port;
}

QString BackendControlClient::host() const {
  return host_;
}

quint16 BackendControlClient::port() const {
  return port_;
}

bool BackendControlClient::ensureConnected(int timeoutMs, QString* errorMessage) {
  if (host_.isEmpty() || port_ == 0) {
    if (errorMessage) *errorMessage = QStringLiteral("backend control endpoint is not configured");
    return false;
  }

  const QString effectiveHost = normalizeClientHost(host_);

  if (socket_->state() == QAbstractSocket::ConnectedState) {
    return true;
  }

  rxBuffer_.clear();
  socket_->abort();
  socket_->connectToHost(effectiveHost, port_);
  if (!socket_->waitForConnected(timeoutMs)) {
    if (errorMessage) *errorMessage = socket_->errorString();
    return false;
  }
  return true;
}

void BackendControlClient::disconnectFromServer() {
  rxBuffer_.clear();
  socket_->abort();
}

BackendControlClient::RequestResult BackendControlClient::sendRequest(const QString& action,
                                                                     const QJsonObject& params,
                                                                     const QString& requestId,
                                                                     int timeoutMs) {
  RequestResult result;
  QString errorMessage;
  if (!ensureConnected(timeoutMs, &errorMessage)) {
    result.errorMessage = QStringLiteral("failed to connect to backend: %1").arg(errorMessage);
    return result;
  }

  const QString effectiveRequestId = requestId.trimmed().isEmpty() ? nextRequestId() : requestId.trimmed();
  QJsonObject request;
  request.insert(QStringLiteral("kind"), QStringLiteral("request"));
  request.insert(QStringLiteral("id"), effectiveRequestId);
  request.insert(QStringLiteral("action"), action);
  if (!params.isEmpty()) {
    request.insert(QStringLiteral("params"), params);
  }

  if (socket_->write(packFrame(request)) < 0) {
    result.errorMessage = QStringLiteral("request send failed: %1").arg(socket_->errorString());
    return result;
  }
  if (!socket_->waitForBytesWritten(timeoutMs)) {
    result.errorMessage = QStringLiteral("write to backend timed out: %1").arg(socket_->errorString());
    return result;
  }

  QElapsedTimer timer;
  timer.start();
  while (timer.elapsed() < timeoutMs) {
    QJsonObject responseObject;
    const int remainingMs = qMax(1, timeoutMs - static_cast<int>(timer.elapsed()));
    if (!waitForNextObject(&responseObject, remainingMs, &errorMessage)) {
      result.errorMessage = errorMessage;
      return result;
    }

    if (responseObject.value(QStringLiteral("kind")).toString() != QStringLiteral("response")) {
      continue;
    }
    if (responseObject.value(QStringLiteral("id")).toString() != effectiveRequestId) {
      continue;
    }

    result.response = responseObject;
    result.ok = (responseObject.value(QStringLiteral("status")).toString() == QStringLiteral("ok"));
    if (!result.ok) {
      const QJsonObject errorObject = responseObject.value(QStringLiteral("error")).toObject();
      result.errorMessage = errorObject.value(QStringLiteral("message")).toString().trimmed();
      if (result.errorMessage.isEmpty()) {
        result.errorMessage = errorObject.value(QStringLiteral("code")).toString().trimmed();
      }
      if (result.errorMessage.isEmpty()) {
        result.errorMessage = QStringLiteral("backend returned a failure status");
      }
    }
    return result;
  }

  result.errorMessage = QStringLiteral("timed out waiting for backend response");
  return result;
}

BackendControlClient::RequestResult BackendControlClient::ping(int timeoutMs) {
  return sendRequest(QStringLiteral("hello"), QJsonObject(), QStringLiteral("cli-hello"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::listDevices(int timeoutMs) {
  return sendRequest(QStringLiteral("list_devices"), QJsonObject(), QStringLiteral("cli-list-devices"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::statusSnapshot(bool refreshFirst, int timeoutMs) {
  QJsonObject params;
  if (refreshFirst) params.insert(QStringLiteral("refreshFirst"), true);
  return sendRequest(QStringLiteral("status_snapshot"), params, QStringLiteral("cli-status-snapshot"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::getSensorCollectionStatus(bool refreshFirst, int timeoutMs) {
  QJsonObject params;
  if (refreshFirst) params.insert(QStringLiteral("refreshFirst"), true);
  return sendRequest(QStringLiteral("get_sensor_collection_status"), params, QStringLiteral("cli-sensor-collection-status"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::saveData(int timeoutMs) {
  return sendRequest(QStringLiteral("save_data"), QJsonObject(), QStringLiteral("cli-save-data"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::udpBroadcast(int timeoutMs) {
  return sendRequest(QStringLiteral("udp_brod"), QJsonObject(), QStringLiteral("cli-udp-brod"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::setOptions(const QJsonObject& options, int timeoutMs) {
  return sendRequest(QStringLiteral("set_options"), options, QStringLiteral("cli-set-options"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::sendRaw(const QString& channel,
                                                                  const QString& target,
                                                                  const QString& payloadBase64,
                                                                  int timeoutMs) {
  QJsonObject params;
  params.insert(QStringLiteral("channel"), channel.trimmed().isEmpty() ? QStringLiteral("sensors") : channel.trimmed());
  params.insert(QStringLiteral("ip"), target.trimmed());
  params.insert(QStringLiteral("payload"), payloadBase64.trimmed());
  return sendRequest(QStringLiteral("send_raw"), params, QStringLiteral("cli-send-raw"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::broadcastRaw(const QString& channel,
                                                                       const QString& payloadBase64,
                                                                       int delayMs,
                                                                       int retryAttempts,
                                                                       int retryDelayMs,
                                                                       int timeoutMs) {
  QJsonObject params;
  params.insert(QStringLiteral("channel"), channel.trimmed().isEmpty() ? QStringLiteral("sensors") : channel.trimmed());
  params.insert(QStringLiteral("payload"), payloadBase64.trimmed());
  params.insert(QStringLiteral("delay_ms"), QString::number(qMax(0, delayMs)));
  params.insert(QStringLiteral("retry_attempts"), QString::number(qMax(0, retryAttempts)));
  params.insert(QStringLiteral("retry_delay_ms"), QString::number(qMax(0, retryDelayMs)));
  return sendRequest(QStringLiteral("broadcast_raw"), params, QStringLiteral("cli-broadcast-raw"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::finishSdUploadAll(int timeoutMs) {
  return sendRequest(QStringLiteral("finish_sd_upload_all"), QJsonObject(), QStringLiteral("cli-finish-sd-upload-all"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::startOtaBroadcast(const QString& firmwareBase64,
                                                                            int packetSize,
                                                                            int slot,
                                                                            int retryAttempts,
                                                                            int retryDelayMs,
                                                                            int timeoutMs) {
  QJsonObject params;
  params.insert(QStringLiteral("firmware_b64"), firmwareBase64.trimmed());
  params.insert(QStringLiteral("packet_size"), QString::number(qMax(256, packetSize)));
  params.insert(QStringLiteral("slot"), QString::number(qBound(1, slot, 5)));
  params.insert(QStringLiteral("retry_attempts"), QString::number(qMax(0, retryAttempts)));
  params.insert(QStringLiteral("retry_delay_ms"), QString::number(qMax(0, retryDelayMs)));
  return sendRequest(QStringLiteral("ota_start_broadcast"), params, QStringLiteral("cli-ota-start-broadcast"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::flashOtaBroadcast(int slot,
                                                                            int retryAttempts,
                                                                            int retryDelayMs,
                                                                            int timeoutMs) {
  QJsonObject params;
  params.insert(QStringLiteral("slot"), QString::number(qBound(1, slot, 5)));
  params.insert(QStringLiteral("retry_attempts"), QString::number(qMax(0, retryAttempts)));
  params.insert(QStringLiteral("retry_delay_ms"), QString::number(qMax(0, retryDelayMs)));
  return sendRequest(QStringLiteral("ota_sd_flash_broadcast"), params, QStringLiteral("cli-ota-sd-flash-broadcast"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::waitForOtaUploadComplete(const QJsonObject& startResponse,
                                                                                   int timeoutMs) {
  RequestResult result;
  const QJsonArray startRows = startResponse.value(QStringLiteral("result")).toObject().value(QStringLiteral("results")).toArray();
  QHash<QString, int> expectedPackets;
  QHash<QString, int> progressPackets;
  for (const QJsonValue& value : startRows) {
    const QJsonObject row = value.toObject();
    if (!row.value(QStringLiteral("success")).toBool(false)) continue;
    const QString ip = row.value(QStringLiteral("ip")).toString().trimmed();
    const int packets = row.value(QStringLiteral("packets")).toInt();
    if (!ip.isEmpty() && packets > 0) {
      expectedPackets.insert(ip, packets);
      progressPackets.insert(ip, 0);
    }
  }

  if (expectedPackets.isEmpty()) {
    result.ok = true;
    result.response = QJsonObject{
      {QStringLiteral("kind"), QStringLiteral("response")},
      {QStringLiteral("id"), QStringLiteral("cli-ota-wait-complete")},
      {QStringLiteral("status"), QStringLiteral("ok")},
      {QStringLiteral("result"), QJsonObject{{QStringLiteral("count_total"), 0}, {QStringLiteral("count_complete"), 0}}}
    };
    return result;
  }

  QElapsedTimer timer;
  timer.start();
  QString errorMessage;
  while (timer.elapsed() < timeoutMs) {
    bool complete = true;
    for (auto it = expectedPackets.constBegin(); it != expectedPackets.constEnd(); ++it) {
      if (progressPackets.value(it.key(), 0) < it.value()) {
        complete = false;
        break;
      }
    }
    if (complete) {
      QJsonArray rows;
      for (auto it = expectedPackets.constBegin(); it != expectedPackets.constEnd(); ++it) {
        rows.append(QJsonObject{
          {QStringLiteral("ip"), it.key()},
          {QStringLiteral("packet_index"), progressPackets.value(it.key(), 0)},
          {QStringLiteral("total_packets"), it.value()},
          {QStringLiteral("complete"), true}
        });
      }
      result.ok = true;
      result.response = QJsonObject{
        {QStringLiteral("kind"), QStringLiteral("response")},
        {QStringLiteral("id"), QStringLiteral("cli-ota-wait-complete")},
        {QStringLiteral("status"), QStringLiteral("ok")},
        {QStringLiteral("result"), QJsonObject{{QStringLiteral("count_total"), expectedPackets.size()}, {QStringLiteral("count_complete"), expectedPackets.size()}, {QStringLiteral("progress"), rows}}}
      };
      return result;
    }

    QJsonObject message;
    const int remainingMs = qMax(1, timeoutMs - static_cast<int>(timer.elapsed()));
    if (!waitForNextObject(&message, qMin(1000, remainingMs), &errorMessage)) {
      if (socket_->state() != QAbstractSocket::ConnectedState) break;
      continue;
    }

    if (message.value(QStringLiteral("kind")).toString() != QStringLiteral("event")
        || message.value(QStringLiteral("event")).toString() != QStringLiteral("ota_progress")) {
      continue;
    }
    const QJsonObject data = message.value(QStringLiteral("data")).toObject();
    const QString ip = data.value(QStringLiteral("ip")).toString().trimmed();
    if (!expectedPackets.contains(ip)) continue;
    const int packetIndex = data.value(QStringLiteral("packet_index")).toInt();
    const int totalPackets = data.value(QStringLiteral("total_packets")).toInt(expectedPackets.value(ip));
    expectedPackets[ip] = qMax(expectedPackets.value(ip), totalPackets);
    progressPackets[ip] = qMax(progressPackets.value(ip, 0), packetIndex);
  }

  QJsonArray rows;
  int completeCount = 0;
  for (auto it = expectedPackets.constBegin(); it != expectedPackets.constEnd(); ++it) {
    const int progress = progressPackets.value(it.key(), 0);
    const bool complete = progress >= it.value();
    if (complete) ++completeCount;
    rows.append(QJsonObject{
      {QStringLiteral("ip"), it.key()},
      {QStringLiteral("packet_index"), progress},
      {QStringLiteral("total_packets"), it.value()},
      {QStringLiteral("complete"), complete}
    });
  }

  result.ok = false;
  result.errorMessage = QStringLiteral("timed out waiting for OTA upload progress");
  result.response = QJsonObject{
    {QStringLiteral("kind"), QStringLiteral("response")},
    {QStringLiteral("id"), QStringLiteral("cli-ota-wait-complete")},
    {QStringLiteral("status"), QStringLiteral("error")},
    {QStringLiteral("result"), QJsonObject{{QStringLiteral("count_total"), expectedPackets.size()}, {QStringLiteral("count_complete"), completeCount}, {QStringLiteral("progress"), rows}}},
    {QStringLiteral("error"), QJsonObject{{QStringLiteral("message"), result.errorMessage}}}
  };
  return result;
}

BackendControlClient::RequestResult BackendControlClient::controlSensorCollection(const QString& action,
                                                                                  const QJsonArray& targets,
                                                                                  bool applyToAll,
                                                                                  int timeoutMs) {
  QJsonObject params;
  params.insert(QStringLiteral("action"), action.trimmed());
  if (!targets.isEmpty()) params.insert(QStringLiteral("targets"), targets);
  if (applyToAll) params.insert(QStringLiteral("applyToAll"), true);
  return sendRequest(QStringLiteral("control_sensor_collection"), params, QStringLiteral("cli-control-sensor-collection"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::querySensorBattery(const QJsonArray& targets,
                                                                             bool applyToAll,
                                                                             int timeoutMs) {
  QJsonObject params;
  if (!targets.isEmpty()) params.insert(QStringLiteral("targets"), targets);
  if (applyToAll) params.insert(QStringLiteral("applyToAll"), true);
  return sendRequest(QStringLiteral("query_sensor_battery"), params, QStringLiteral("cli-query-sensor-battery"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::setSensorTriggerMode(const QString& mode,
                                                                               quint32 value,
                                                                               const QJsonArray& targets,
                                                                               bool applyToAll,
                                                                               int delayMs,
                                                                               int timeoutMs) {
  QJsonObject params;
  params.insert(QStringLiteral("mode"), mode.trimmed());
  params.insert(QStringLiteral("value"), static_cast<qint64>(value));
  if (!targets.isEmpty()) params.insert(QStringLiteral("targets"), targets);
  if (applyToAll) params.insert(QStringLiteral("applyToAll"), true);
  if (delayMs >= 0) params.insert(QStringLiteral("delay_ms"), delayMs);
  return sendRequest(QStringLiteral("set_sensor_trigger_mode"), params, QStringLiteral("cli-set-sensor-trigger-mode"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::setSensorUuid(const QString& uuidValue,
                                                                        const QJsonArray& targets,
                                                                        bool applyToAll,
                                                                        int delayMs,
                                                                        int timeoutMs) {
  QJsonObject params;
  params.insert(QStringLiteral("uuid"), uuidValue.trimmed());
  if (!targets.isEmpty()) params.insert(QStringLiteral("targets"), targets);
  if (applyToAll) params.insert(QStringLiteral("applyToAll"), true);
  if (delayMs >= 0) params.insert(QStringLiteral("delay_ms"), delayMs);
  return sendRequest(QStringLiteral("set_sensor_uuid"), params, QStringLiteral("cli-set-sensor-uuid"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::setSensorUuidBatch(const QJsonArray& assignments,
                                                                             int delayMs,
                                                                             int timeoutMs) {
  QJsonObject params;
  params.insert(QStringLiteral("assignments"), assignments);
  if (delayMs >= 0) params.insert(QStringLiteral("delay_ms"), delayMs);
  return sendRequest(QStringLiteral("set_sensor_uuid"), params, QStringLiteral("cli-set-sensor-uuid-batch"), timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::sendSensorAtCommand(const SensorAtCommandRequest& request) {
  QJsonObject params;
  if (!request.command.trimmed().isEmpty()) {
    params.insert(QStringLiteral("command"), request.command.trimmed());
  }
  if (!request.templateName.trimmed().isEmpty()) {
    params.insert(QStringLiteral("templateName"), request.templateName.trimmed());
  }
  if (!request.paramValue.trimmed().isEmpty()) {
    params.insert(QStringLiteral("paramValue"), request.paramValue.trimmed());
  }
  if (!request.targets.isEmpty()) params.insert(QStringLiteral("targets"), request.targets);
  if (request.applyToAll) params.insert(QStringLiteral("applyToAll"), true);
  if (request.delayMs >= 0) params.insert(QStringLiteral("delay_ms"), request.delayMs);
  return sendRequest(QStringLiteral("send_sensor_at_command"), params, QStringLiteral("cli-send-sensor-at-command"), request.timeoutMs);
}

BackendControlClient::RequestResult BackendControlClient::sendSensorAtCommand(const QString& command,
                                                                              const QJsonArray& targets,
                                                                              bool applyToAll,
                                                                              int delayMs,
                                                                              int timeoutMs) {
  SensorAtCommandRequest request;
  request.command = command;
  request.targets = targets;
  request.applyToAll = applyToAll;
  request.delayMs = delayMs;
  request.timeoutMs = timeoutMs;
  return sendSensorAtCommand(request);
}

BackendControlClient::RequestResult BackendControlClient::sendSensorAtCommand(const QString& templateName,
                                                                              const QString& paramValue,
                                                                              const QJsonArray& targets,
                                                                              bool applyToAll,
                                                                              int delayMs,
                                                                              int timeoutMs) {
  SensorAtCommandRequest request;
  request.templateName = templateName;
  request.paramValue = paramValue;
  request.targets = targets;
  request.applyToAll = applyToAll;
  request.delayMs = delayMs;
  request.timeoutMs = timeoutMs;
  return sendSensorAtCommand(request);
}

QByteArray BackendControlClient::packFrame(const QJsonObject& obj) {
  QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact);
  quint32 size = static_cast<quint32>(payload.size());
  QByteArray out;
  out.resize(4);
  out[0] = static_cast<char>((size >> 24) & 0xFF);
  out[1] = static_cast<char>((size >> 16) & 0xFF);
  out[2] = static_cast<char>((size >> 8) & 0xFF);
  out[3] = static_cast<char>(size & 0xFF);
  out += payload;
  return out;
}

bool BackendControlClient::waitForNextObject(QJsonObject* outObject, int timeoutMs, QString* errorMessage) {
  QElapsedTimer timer;
  timer.start();
  while (timer.elapsed() < timeoutMs) {
    if (tryTakeObject(outObject, errorMessage)) {
      return true;
    }

    const int remainingMs = qMax(1, timeoutMs - static_cast<int>(timer.elapsed()));
    if (!socket_->waitForReadyRead(remainingMs)) {
      if (errorMessage) {
        *errorMessage = socket_->state() == QAbstractSocket::ConnectedState
          ? QStringLiteral("timed out while reading backend response")
          : socket_->errorString();
      }
      return false;
    }

    rxBuffer_ += socket_->readAll();
  }

  if (errorMessage) *errorMessage = QStringLiteral("timed out while reading backend response");
  return false;
}

bool BackendControlClient::tryTakeObject(QJsonObject* outObject, QString* errorMessage) {
  while (rxBuffer_.size() >= 4) {
    quint32 size = static_cast<quint8>(rxBuffer_[0]);
    size = (size << 8) | static_cast<quint8>(rxBuffer_[1]);
    size = (size << 8) | static_cast<quint8>(rxBuffer_[2]);
    size = (size << 8) | static_cast<quint8>(rxBuffer_[3]);

    if (size == 0 || size > kMaxControlFrameBytes) {
      rxBuffer_.clear();
      if (errorMessage) *errorMessage = QStringLiteral("backend returned an invalid control frame length");
      return false;
    }
    if (rxBuffer_.size() < 4 + static_cast<int>(size)) {
      return false;
    }

    const QByteArray payload = rxBuffer_.mid(4, static_cast<int>(size));
    rxBuffer_.remove(0, 4 + static_cast<int>(size));

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
      if (errorMessage) {
        *errorMessage = parseError.error == QJsonParseError::NoError
          ? QStringLiteral("backend returned a non-object JSON payload")
          : QStringLiteral("backend JSON parse failed: %1").arg(parseError.errorString());
      }
      return false;
    }

    if (outObject) *outObject = document.object();
    return true;
  }

  return false;
}

QString BackendControlClient::nextRequestId() {
  ++requestSerial_;
  return QStringLiteral("cli-%1-%2")
    .arg(QDateTime::currentMSecsSinceEpoch())
    .arg(requestSerial_);
}
