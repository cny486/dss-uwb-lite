#include <QCoreApplication>
#include <QDebug>
#include <QTimer>

#include "ApplicationManager.h"
#include "CloudAgentController.h"
#include "SerialCliController.h"
#include "ShellCommand.h"
#include "ShellController.h"

#include <csignal>
#include <iostream>
#include <memory>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {

volatile std::sig_atomic_t g_shutdownRequested = 0;

QString optionValue(const QStringList& args, const QString& name, const QString& fallback = QString()) {
  const int index = args.indexOf(name);
  if (index < 0 || index + 1 >= args.size()) return fallback;
  return args.at(index + 1).trimmed();
}

bool hasFlag(const QStringList& args, const QString& name) {
  return args.contains(name);
}

bool serialCliEnabled(const QStringList& args, const RuntimeConfig& config) {
  if (hasFlag(args, QStringLiteral("--no-serial-cli"))) return false;
  if (hasFlag(args, QStringLiteral("--serial-cli"))) return true;
  return config.serialCliEnabled;
}

int optionIntValue(const QStringList& args, const QString& name, int fallback) {
  bool ok = false;
  const int value = optionValue(args, name).toInt(&ok);
  return ok ? value : fallback;
}

std::unique_ptr<SerialCliController> maybeStartSerialCli(ApplicationManager& manager, const QStringList& args) {
  RuntimeConfig config = manager.runtimeConfig();
  if (!serialCliEnabled(args, config)) return nullptr;

  const QString device = optionValue(args, QStringLiteral("--serial-device"), config.serialDevice);
  const int baudRate = optionIntValue(args, QStringLiteral("--serial-baud"), config.serialBaudRate);
  auto controller = std::make_unique<SerialCliController>(manager);
  QString errorMessage;
  if (!controller->start(device, baudRate, &errorMessage)) {
    qWarning() << "serial CLI open failed; headless will keep running:" << errorMessage;
  } else {
    qInfo() << "serial CLI ready on" << device << "baud" << baudRate;
  }
  return controller;
}

#ifdef Q_OS_WIN
BOOL WINAPI consoleCtrlHandler(DWORD ctrlType) {
  if (ctrlType == CTRL_C_EVENT ||
      ctrlType == CTRL_BREAK_EVENT ||
      ctrlType == CTRL_CLOSE_EVENT ||
      ctrlType == CTRL_LOGOFF_EVENT ||
      ctrlType == CTRL_SHUTDOWN_EVENT) {
    g_shutdownRequested = 1;
    return TRUE;
  }
  return FALSE;
}
#else
void signalHandler(int) {
  g_shutdownRequested = 1;
}
#endif

void installShutdownHandlers() {
  auto* shutdownTimer = new QTimer(QCoreApplication::instance());
  QObject::connect(shutdownTimer, &QTimer::timeout, []() {
    if (g_shutdownRequested) QCoreApplication::quit();
  });
  shutdownTimer->start(100);

#ifdef Q_OS_WIN
  SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);
#else
  struct sigaction action {};
  action.sa_handler = signalHandler;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);
#endif
}

}

int main(int argc, char* argv[]) {
  QCoreApplication app(argc, argv);
  app.setApplicationName(QStringLiteral("split_headless_app"));
  app.setOrganizationName(QStringLiteral("dss"));
  installShutdownHandlers();

  if (QCoreApplication::arguments().contains(QStringLiteral("--self-test-shell"))) {
    return ShellCommand::runSelfTest();
  }

  ApplicationManager manager;
  if (!manager.start()) {
    qCritical() << "failed to start ApplicationManager";
    return 1;
  }

  if (QCoreApplication::arguments().contains(QStringLiteral("--check-config"))) {
    std::cout << manager.runtimeConfig().summary().toStdString() << std::endl;
    return 0;
  }

  if (manager.wantsCloudAgent()) {
    const QStringList args = QCoreApplication::arguments().mid(1);
    auto serialCli = maybeStartSerialCli(manager, args);
    Q_UNUSED(serialCli);
    RuntimeConfig config = manager.runtimeConfig();
    const QString cloudHost = optionValue(args, QStringLiteral("--cloud-host"), config.cloudEndpoint.host);
    bool portOk = false;
    const int cloudPortValue = optionValue(args, QStringLiteral("--cloud-port")).toInt(&portOk);
    const int effectiveCloudPort = portOk ? cloudPortValue : config.cloudEndpoint.port;
    if (effectiveCloudPort <= 0 || effectiveCloudPort > 65535) {
      qCritical() << "invalid cloud port:" << effectiveCloudPort;
      return 2;
    }
    const quint16 cloudPort = static_cast<quint16>(effectiveCloudPort);
    const QString boardId = optionValue(args, QStringLiteral("--board-id"), config.cloudBoardId);
    const QString boardToken = optionValue(args, QStringLiteral("--board-token"), config.cloudBoardToken);
    CloudAgentController cloudAgent(manager, cloudHost, cloudPort, boardId, boardToken);
    return cloudAgent.run();
  }

  if (manager.wantsInteractiveShell()) {
    ShellController shell(manager);
    return shell.run();
  }

  if (manager.hasCliCommand()) {
    return manager.runCliCommand();
  }

  const QStringList args = QCoreApplication::arguments().mid(1);
  auto serialCli = maybeStartSerialCli(manager, args);
  Q_UNUSED(serialCli);
  return app.exec();
}
