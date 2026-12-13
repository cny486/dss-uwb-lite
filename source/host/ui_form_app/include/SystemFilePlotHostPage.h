#pragma once

#include <QByteArray>
#include <QMap>
#include <QPointF>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QWidget>
#include <QtGlobal>

class QLabel;
class QLocalServer;
class QLocalSocket;
class QPushButton;
class QResizeEvent;
class QShowEvent;
class QStackedLayout;
class QTimer;
class QJsonObject;
class QVBoxLayout;
class QWindow;

// Main-UI side of the standalone system-file plotting process.
// The child window is hosted in surface_ on Windows and is controlled through
// a small newline-delimited JSON protocol over QLocalSocket.
class SystemFilePlotHostPage final : public QWidget {
  Q_OBJECT

public:
  explicit SystemFilePlotHostPage(QWidget* parent = nullptr);
  ~SystemFilePlotHostPage() override;

public slots:
  void restart();
  void shutdown();
  void openFiles(const QStringList& files);
  void setCoordinates(const QMap<QString, QPointF>& coordinates);

protected:
  void showEvent(QShowEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;

private slots:
  void onNewConnection();
  void onSocketReadyRead();
  void onSocketDisconnected();
  void onProcessStarted();
  void onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);
  void onProcessError(QProcess::ProcessError error);

private:
  void startProcess();
  void stopProcess(bool waitForExit);
  QString nextRequestId(const QString& operation);
  void sendJson(const QJsonObject& object);
  void handleJsonMessage(const QJsonObject& object);
  void setStatus(const QString& text);
  void embedChildWindow(quintptr hwndValue);
  void clearEmbeddedWindow();
  void resizeEmbeddedWindow();

  QLocalServer* server_ = nullptr;
  QLocalSocket* socket_ = nullptr;
  QProcess* process_ = nullptr;
  QStackedLayout* stack_ = nullptr;
  QWidget* statusPage_ = nullptr;
  QWidget* surface_ = nullptr;
  QVBoxLayout* surfaceLayout_ = nullptr;
  QWidget* windowContainer_ = nullptr;
  QWindow* foreignWindow_ = nullptr;
  QLabel* statusLabel_ = nullptr;
  QPushButton* restartButton_ = nullptr;
  QTimer* pingTimer_ = nullptr;
  QByteArray rx_;
  QString ipcServerName_;
  QString ipcToken_;
  QString executablePath_;
  QStringList pendingOpenFiles_;
  QMap<QString, QPointF> pendingCoordinates_;
  quintptr childHwnd_ = 0;
  quint64 requestSequence_ = 0;
  bool hasStarted_ = false;
  bool closing_ = false;
};
