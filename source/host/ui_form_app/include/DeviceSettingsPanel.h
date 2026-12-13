#pragma once

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QTimer>
#include <QWidget>

class QLabel;
class QPushButton;
class QTableWidget;

// A status snapshot is separate from connection/traffic statistics. Missing
// groups in a new snapshot must never silently inherit an older group's value.
class DeviceSettingsPanel : public QWidget {
  Q_OBJECT
public:
  explicit DeviceSettingsPanel(QWidget* parent = nullptr);
  void handleMessage(const QJsonObject& message);
  void setBackendConnected(bool connected);
  void reset();

signals:
  void requestReady(const QJsonObject& request);

private:
  struct Device {
    QString ip;
    QString uuid;
    QString display;
    bool online = false;
    QJsonObject snapshot;
    QDateTime receivedAt;
    qint64 batteryMv = -1;
    double runtimeHours = -1.0;
    double sampleRateHz = 0.0;
  };
  enum class Result { Sending, Waiting, Received, Partial, Failed, Timeout, Canceled };
  struct Target {
    Result result = Result::Sending;
    qint64 deadline = 0;
  };
  Device& upsert(const QJsonObject& data);
  void syncDevices(const QJsonArray& devices);
  void receiveStatus(const QJsonObject& data);
  void receiveDispatch(const QJsonObject& message);
  void beginRefresh();
  static bool isBroadcastDevice(const Device& device);
  enum class DeviceAction { Flash, DeleteSd, StartTcp, BroadcastOn, BroadcastOff };
  void sendDeviceAction(DeviceAction action, const QString& deviceKey = QString());
  void receiveActionResult(const QJsonObject& message);
  void tick();
  void finishIfReady();
  void scheduleRender();
  void render();
  QString resultText(const Device& device) const;

  QHash<QString, Device> devices_;
  QHash<QString, QString> keyByIp_;
  QHash<QString, Target> targets_;
  QSet<quint32> issuedIds_;
  quint32 nextRequestId_ = 0;
  quint32 requestId_ = 0;
  QString dispatchId_;
  bool connected_ = false;
  bool refreshing_ = false;
  bool dispatchPending_ = false;
  QDateTime lastQuery_;
  QElapsedTimer clock_;
  qint64 dispatchDeadline_ = 0;
  QString notice_;
  quint64 nextActionId_ = 0;
  QString actionRequestId_;
  QString actionName_;
  QString actionTarget_;
  QString actionNotice_;
  bool actionBroadcast_ = false;
  bool actionRefreshStatus_ = false;
  QTimer actionTimer_;
  QTimer refreshTimer_;
  QTimer renderTimer_;
  QList<QByteArray> renderedRows_;
  bool layoutDirty_ = true;
  QLabel* onlineValue_ = nullptr;
  QLabel* knownValue_ = nullptr;
  QLabel* updatedValue_ = nullptr;
  QLabel* queryValue_ = nullptr;
  QLabel* connectionLabel_ = nullptr;
  QLabel* summary_ = nullptr;
  QLabel* empty_ = nullptr;
  QPushButton* refreshButton_ = nullptr;
  QPushButton* deleteAllButton_ = nullptr;
  QPushButton* startAllTcpButton_ = nullptr;
  QTableWidget* table_ = nullptr;
};
