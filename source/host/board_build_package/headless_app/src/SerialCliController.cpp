#include "SerialCliController.h"

#include "ApplicationManager.h"
#include "CommandExecutor.h"

#include <QDateTime>
#include <QRegularExpression>

#if HAS_QT_SERIALPORT
#include <QSerialPort>
#endif

#if !HAS_QT_SERIALPORT

SerialCliController::SerialCliController(ApplicationManager& manager, QObject* parent)
  : QObject(parent), manager_(manager) {}

bool SerialCliController::start(const QString& device, int baudRate, QString* errorMessage) {
  Q_UNUSED(device);
  Q_UNUSED(baudRate);
  if (errorMessage) *errorMessage = QStringLiteral("this build was compiled without Qt SerialPort support");
  return false;
}

void SerialCliController::stop() {}

bool SerialCliController::isRunning() const {
  return false;
}

void SerialCliController::handleReadyRead() {}

void SerialCliController::reopenSerial() {}

void SerialCliController::writeText(const QString& text) { Q_UNUSED(text); }
void SerialCliController::writePrompt() {}
void SerialCliController::writeHome() {}
void SerialCliController::processLine(const QString& rawLine) { Q_UNUSED(rawLine); }
bool SerialCliController::commandNeedsBackend(const QStringList& args) const { Q_UNUSED(args); return false; }
bool SerialCliController::isDangerousServiceCommand(const QStringList& args) const { Q_UNUSED(args); return false; }
QString SerialCliController::normalizeLineEnding(QString text) const { return text; }
QString SerialCliController::serialPortErrorText() const { return QStringLiteral("Qt SerialPort support is unavailable"); }

#else

SerialCliController::SerialCliController(ApplicationManager& manager, QObject* parent)
  : QObject(parent), manager_(manager), serial_(new QSerialPort(this)) {
  reconnectTimer_.setSingleShot(true);
  reconnectTimer_.setInterval(3000);
  connect(&reconnectTimer_, &QTimer::timeout, this, &SerialCliController::reopenSerial);
  connect(serial_, &QSerialPort::readyRead, this, &SerialCliController::handleReadyRead);
  connect(serial_, &QSerialPort::errorOccurred, this, [this](QSerialPort::SerialPortError error) {
    if (error == QSerialPort::NoError || device_.isEmpty()) return;
    if (serial_->isOpen()) serial_->close();
    if (!reconnectTimer_.isActive()) reconnectTimer_.start();
  });
}

bool SerialCliController::start(const QString& device, int baudRate, QString* errorMessage) {
  device_ = device.trimmed();
  baudRate_ = baudRate > 0 ? baudRate : 115200;
  if (device_.isEmpty()) {
    if (errorMessage) *errorMessage = QStringLiteral("serial device is empty");
    return false;
  }
  return [&]() {
    if (serial_->isOpen()) serial_->close();
    serial_->setPortName(device_);
    serial_->setBaudRate(baudRate_);
    serial_->setDataBits(QSerialPort::Data8);
    serial_->setParity(QSerialPort::NoParity);
    serial_->setStopBits(QSerialPort::OneStop);
    serial_->setFlowControl(QSerialPort::NoFlowControl);
    if (!serial_->open(QIODevice::ReadWrite)) {
      if (errorMessage) *errorMessage = serialPortErrorText();
      if (!reconnectTimer_.isActive()) reconnectTimer_.start();
      return false;
    }
    openedOnce_ = true;
    writeHome();
    writePrompt();
    if (errorMessage) errorMessage->clear();
    return true;
  }();
}

void SerialCliController::stop() {
  reconnectTimer_.stop();
  if (serial_->isOpen()) serial_->close();
}

bool SerialCliController::isRunning() const {
  return serial_->isOpen();
}

void SerialCliController::reopenSerial() {
  if (device_.isEmpty() || serial_->isOpen()) return;
  QString errorMessage;
  start(device_, baudRate_, &errorMessage);
}

void SerialCliController::handleReadyRead() {
  rxBuffer_ += serial_->readAll();
  while (true) {
    int lineEnd = rxBuffer_.indexOf('\n');
    const int crEnd = rxBuffer_.indexOf('\r');
    if (lineEnd < 0 || (crEnd >= 0 && crEnd < lineEnd)) lineEnd = crEnd;
    if (lineEnd < 0) break;

    const QByteArray raw = rxBuffer_.left(lineEnd);
    int removeCount = lineEnd + 1;
    while (removeCount < rxBuffer_.size() && (rxBuffer_.at(removeCount) == '\n' || rxBuffer_.at(removeCount) == '\r')) {
      ++removeCount;
    }
    rxBuffer_.remove(0, removeCount);
    processLine(QString::fromUtf8(raw).trimmed());
  }
}

void SerialCliController::processLine(const QString& rawLine) {
  const QString line = rawLine.trimmed();
  if (line.isEmpty()) {
    writePrompt();
    return;
  }

  const QString lowered = line.toLower();
  if (!pendingConfirmationArgs_.isEmpty()) {
    if (lowered == QStringLiteral("yes") || lowered == QStringLiteral("y")) {
      const QStringList args = pendingConfirmationArgs_;
      pendingConfirmationArgs_.clear();
      const CommandExecutor::CommandRunResult result = manager_.executeCommand(args);
      writeText(result.stdoutText);
      writeText(result.stderrText);
      writePrompt();
      return;
    }
    writeText(QStringLiteral("Canceled.\n"));
    pendingConfirmationArgs_.clear();
    writePrompt();
    return;
  }

  if (lowered == QStringLiteral("home")) {
    writeHome();
    writePrompt();
    return;
  }

  ShellCommandResolution resolution = ShellCommand::resolve(line, &mode_);
  if (!resolution.localOutput.isEmpty()) writeText(resolution.localOutput + QStringLiteral("\n"));
  if (resolution.shouldExit) {
    writeText(QStringLiteral("Serial CLI remains attached. Use system commands to stop services.\n"));
    writePrompt();
    return;
  }
  if (!resolution.handled && resolution.args.isEmpty()) {
    writeText(QStringLiteral("Unknown command. Type help.\n"));
    writePrompt();
    return;
  }
  const QStringList args = resolution.args.isEmpty() ? line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts) : resolution.args;
  if (args.isEmpty()) {
    writePrompt();
    return;
  }

  if (isDangerousServiceCommand(args)) {
    pendingConfirmationArgs_ = args;
    writeText(QStringLiteral("This command may disconnect the serial/headless control path. Type YES to confirm, anything else to cancel.\n"));
    writeText(QStringLiteral("pending> "));
    return;
  }

  if (commandNeedsBackend(args) && !manager_.ensureBackendAvailable(manager_.shouldAutoStartBackend())) {
    writeText(QStringLiteral("backend control channel is unavailable\n"));
    writePrompt();
    return;
  }

  const CommandExecutor::CommandRunResult result = manager_.executeCommand(args);
  writeText(result.stdoutText);
  writeText(result.stderrText);
  writePrompt();
}

bool SerialCliController::commandNeedsBackend(const QStringList& args) const {
  if (args.isEmpty()) return false;
  const QString root = args.first().trimmed().toLower();
  if (root == QStringLiteral("devices") || root == QStringLiteral("ota")) return true;
  if (root != QStringLiteral("backend")) return false;
  if (args.size() >= 2) {
    const QString action = args.at(1).trimmed().toLower();
    if (action == QStringLiteral("start") || action == QStringLiteral("stop") || action == QStringLiteral("restart")) return false;
    if (action == QStringLiteral("service")) return false;
  }
  return true;
}

bool SerialCliController::isDangerousServiceCommand(const QStringList& args) const {
  if (args.isEmpty()) return false;
  QString target;
  QString action;
  const QString root = args.first().trimmed().toLower();
  if (root == QStringLiteral("headless")) {
    target = root;
    action = args.size() >= 2 ? args.at(1).trimmed().toLower() : QString();
  } else if (root == QStringLiteral("backend")) {
    target = root;
    action = args.size() >= 2 ? args.at(1).trimmed().toLower() : QString();
  } else if (root == QStringLiteral("service") && args.size() >= 3) {
    target = args.at(1).trimmed().toLower();
    action = args.at(2).trimmed().toLower();
  }
  Q_UNUSED(target);
  return action == QStringLiteral("stop") || action == QStringLiteral("restart");
}

QString SerialCliController::normalizeLineEnding(QString text) const {
  text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
  text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
  text.replace(QLatin1Char('\n'), QStringLiteral("\r\n"));
  return text;
}

void SerialCliController::writeText(const QString& text) {
  if (!serial_->isOpen() || text.isEmpty()) return;
  const QByteArray bytes = normalizeLineEnding(text).toUtf8();
  serial_->write(bytes);
  serial_->flush();
}

void SerialCliController::writePrompt() {
  writeText(ShellCommand::shellPrompt(mode_));
}

void SerialCliController::writeHome() {
  writeText(QStringLiteral(
    "\nSplit headless serial CLI\n"
    "Time: %1\n"
    "Commands:\n"
    "  help / home\n"
    "  ping, status, list, logs\n"
    "  devices at LED 0 --all | LED 0 | DATA 1\n"
    "  backend start|stop|restart | backend service status\n"
    "  headless status|restart|stop|start\n"
    "  service backend status | service headless restart\n"
    "Dangerous stop/restart commands require YES confirmation.\n\n")
    .arg(QDateTime::currentDateTime().toString(Qt::ISODate)));
}

QString SerialCliController::serialPortErrorText() const {
  return QStringLiteral("%1 (%2)").arg(serial_->errorString(), device_);
}

#endif
