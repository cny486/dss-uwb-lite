#pragma once

#include <QObject>
#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QTimer>

#include "ShellCommand.h"

class ApplicationManager;
class QSerialPort;

class SerialCliController : public QObject {
  Q_OBJECT
public:
  explicit SerialCliController(ApplicationManager& manager, QObject* parent = nullptr);

  bool start(const QString& device, int baudRate, QString* errorMessage = nullptr);
  void stop();
  bool isRunning() const;

private slots:
  void handleReadyRead();
  void reopenSerial();

private:
  void writeText(const QString& text);
  void writePrompt();
  void writeHome();
  void processLine(const QString& rawLine);
  bool commandNeedsBackend(const QStringList& args) const;
  bool isDangerousServiceCommand(const QStringList& args) const;
  QString normalizeLineEnding(QString text) const;
  QString serialPortErrorText() const;

  ApplicationManager& manager_;
  QSerialPort* serial_ = nullptr;
  QTimer reconnectTimer_;
  QByteArray rxBuffer_;
  ShellCommand::Mode mode_ = ShellCommand::Mode::Normal;
  QString device_;
  int baudRate_ = 115200;
  QStringList pendingConfirmationArgs_;
  bool openedOnce_ = false;
};
