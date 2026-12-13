#pragma once

#include <QObject>
#include <QJsonObject>
#include <QJsonArray>
#include <QByteArray>

class QTcpSocket;

class BackendControlClient : public QObject {
  Q_OBJECT
public:
  struct SensorAtCommandRequest {
    QString command;
    QString templateName;
    QString paramValue;
    QJsonArray targets;
    bool applyToAll = false;
    int delayMs = 5;
    int timeoutMs = 3000;
  };

  struct RequestResult {
    bool ok = false;
    QJsonObject response;
    QString errorMessage;
  };

  explicit BackendControlClient(QObject* parent = nullptr);

  void setEndpoint(const QString& host, quint16 port);
  QString host() const;
  quint16 port() const;

  bool ensureConnected(int timeoutMs, QString* errorMessage);
  void disconnectFromServer();

  RequestResult sendRequest(const QString& action,
                            const QJsonObject& params = QJsonObject(),
                            const QString& requestId = QString(),
                            int timeoutMs = 3000);
  RequestResult ping(int timeoutMs = 3000);
  RequestResult listDevices(int timeoutMs = 3000);
  RequestResult statusSnapshot(bool refreshFirst = false, int timeoutMs = 3000);
  RequestResult getSensorCollectionStatus(bool refreshFirst = false, int timeoutMs = 3000);
  RequestResult saveData(int timeoutMs = 3000);
  RequestResult udpBroadcast(int timeoutMs = 3000);
  RequestResult setOptions(const QJsonObject& options, int timeoutMs = 3000);
  RequestResult sendRaw(const QString& channel,
                        const QString& target,
                        const QString& payloadBase64,
                        int timeoutMs = 3000);
  RequestResult broadcastRaw(const QString& channel,
                             const QString& payloadBase64,
                             int delayMs = 5,
                             int retryAttempts = 2,
                             int retryDelayMs = 10,
                             int timeoutMs = 3000);
  RequestResult finishSdUploadAll(int timeoutMs = 3000);
  RequestResult startOtaBroadcast(const QString& firmwareBase64,
                                  int packetSize,
                                  int slot,
                                  int retryAttempts = 2,
                                  int retryDelayMs = 15,
                                  int timeoutMs = 30000);
  RequestResult flashOtaBroadcast(int slot,
                                  int retryAttempts = 2,
                                  int retryDelayMs = 15,
                                  int timeoutMs = 10000);
  RequestResult waitForOtaUploadComplete(const QJsonObject& startResponse,
                                         int timeoutMs = 600000);
  RequestResult controlSensorCollection(const QString& action,
                                        const QJsonArray& targets = QJsonArray(),
                                        bool applyToAll = false,
                                        int timeoutMs = 3000);
  RequestResult querySensorBattery(const QJsonArray& targets = QJsonArray(),
                                   bool applyToAll = false,
                                   int timeoutMs = 3000);
  RequestResult setSensorTriggerMode(const QString& mode,
                                     quint32 value,
                                     const QJsonArray& targets = QJsonArray(),
                                     bool applyToAll = false,
                                     int delayMs = 5,
                                     int timeoutMs = 3000);
  RequestResult setSensorUuid(const QString& uuidValue,
                              const QJsonArray& targets = QJsonArray(),
                              bool applyToAll = false,
                              int delayMs = 5,
                              int timeoutMs = 3000);
  RequestResult setSensorUuidBatch(const QJsonArray& assignments,
                                   int delayMs = 5,
                                   int timeoutMs = 3000);
  RequestResult sendSensorAtCommand(const SensorAtCommandRequest& request);
  RequestResult sendSensorAtCommand(const QString& command,
                                    const QJsonArray& targets = QJsonArray(),
                                    bool applyToAll = false,
                                    int delayMs = 5,
                                    int timeoutMs = 3000);
  RequestResult sendSensorAtCommand(const QString& templateName,
                                    const QString& paramValue,
                                    const QJsonArray& targets = QJsonArray(),
                                    bool applyToAll = false,
                                    int delayMs = 5,
                                    int timeoutMs = 3000);

private:
  static QByteArray packFrame(const QJsonObject& obj);
  bool waitForNextObject(QJsonObject* outObject, int timeoutMs, QString* errorMessage);
  bool tryTakeObject(QJsonObject* outObject, QString* errorMessage);
  QString nextRequestId();

  QTcpSocket* socket_ = nullptr;
  QByteArray rxBuffer_;
  QString host_;
  quint16 port_ = 0;
  quint64 requestSerial_ = 0;
};
