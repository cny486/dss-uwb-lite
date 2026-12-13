#include "ApplicationManager.h"

#include "CommandExecutor.h"
#include "ShellCommand.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QProcess>
#include <QProcessEnvironment>
#include <QThread>

#include <cstdio>
#include <iostream>

Q_LOGGING_CATEGORY(headlessAppLog, "split.headless")

namespace {

}

ApplicationManager::ApplicationManager(QObject* parent)
  : QObject(parent) {}

ApplicationManager::~ApplicationManager() {
  stopManagedBackend();
}

bool ApplicationManager::start() {
  QString errorMessage;
  const QString configPath = resolveConfigPath();
  if (!RuntimeConfig::loadFromFile(configPath, &runtimeConfig_, &errorMessage)) {
    qCCritical(headlessAppLog) << "failed to load runtime config:" << configPath << errorMessage;
    return false;
  }

  if (!runtimeConfig_.logDir.isEmpty() && !QDir().mkpath(runtimeConfig_.logDir)) {
    qCCritical(headlessAppLog) << "failed to create log directory:" << runtimeConfig_.logDir;
    return false;
  }

  controlClient_.setEndpoint(runtimeConfig_.controlEndpoint.host,
                             static_cast<quint16>(runtimeConfig_.controlEndpoint.port));
  commandExecutor_ = std::make_unique<CommandExecutor>(runtimeConfig_, controlClient_);

  qCInfo(headlessAppLog).noquote()
    << QStringLiteral("headless runtime initialized with %1").arg(runtimeConfig_.summary());
  return true;
}

bool ApplicationManager::hasCliCommand() const {
  return !positionalArguments().isEmpty();
}

bool ApplicationManager::wantsInteractiveShell() const {
  const QStringList args = rawArguments();
  if (args.contains(QStringLiteral("--shell"))) return true;
  if (args.contains(QStringLiteral("--serial-cli"))) return false;
  if (wantsCloudAgent()) return false;
  return positionalArguments().isEmpty();
}

bool ApplicationManager::wantsCloudAgent() const {
  const QStringList args = rawArguments();
  if (args.contains(QStringLiteral("--cloud-agent"))) return true;
  return runtimeConfig_.cloudAutoConnect && positionalArguments().isEmpty();
}

int ApplicationManager::runCliCommand() {
  const QStringList args = positionalArguments();
  if (args.isEmpty()) return 0;

  ShellCommand::Mode mode = ShellCommand::Mode::Normal;
  const ShellCommandResolution resolution = ShellCommand::resolve(args.join(' '), &mode);
  if (!resolution.localOutput.isEmpty()) {
    std::cout << resolution.localOutput.toStdString() << std::endl;
  }
  if (resolution.shouldExit) {
    return 0;
  }
  if (resolution.handled && resolution.args.isEmpty()) {
    return 0;
  }
  if (!resolution.args.isEmpty()) {
    return runCommand(resolution.args);
  }
  return runCommand(args);
}

bool ApplicationManager::shouldAutoStartBackend() const {
  const QStringList args = rawArguments();
  if (args.contains(QStringLiteral("--no-backend"))) return false;
  if (args.contains(QStringLiteral("--with-backend"))) return true;
  return true;
}

int ApplicationManager::runCommand(const QStringList& args) {
  return commandExecutor_ ? commandExecutor_->runCommand(args) : 2;
}

CommandExecutor::CommandRunResult ApplicationManager::executeCommand(const QStringList& args) {
  if (commandExecutor_) return commandExecutor_->executeCommand(args);
  CommandExecutor::CommandRunResult result;
  result.exitCode = 2;
  result.stderrText = QStringLiteral("command executor is not initialized\n");
  return result;
}

const RuntimeConfig& ApplicationManager::runtimeConfig() const {
  return runtimeConfig_;
}

QStringList ApplicationManager::rawArguments() const {
  return QCoreApplication::arguments().mid(1);
}

QStringList ApplicationManager::positionalArguments() const {
  const QStringList rawArgs = QCoreApplication::arguments();
  QStringList positional;
  for (int i = 1; i < rawArgs.size(); ++i) {
    const QString arg = rawArgs.at(i);
    if (arg == QStringLiteral("--config")) {
      ++i;
      continue;
    }
    if (arg == QStringLiteral("--cloud-host")
        || arg == QStringLiteral("--cloud-port")
        || arg == QStringLiteral("--board-id")
        || arg == QStringLiteral("--board-token")
        || arg == QStringLiteral("--serial-device")
        || arg == QStringLiteral("--serial-baud")) {
      ++i;
      continue;
    }
    if (arg == QStringLiteral("--shell")
        || arg == QStringLiteral("--with-backend")
        || arg == QStringLiteral("--no-backend")
        || arg == QStringLiteral("--cloud-agent")
        || arg == QStringLiteral("--serial-cli")
        || arg == QStringLiteral("--no-serial-cli")) {
      continue;
    }
    if (arg == QStringLiteral("shell") && positional.isEmpty()) {
      continue;
    }
    positional.push_back(arg);
  }
  return positional;
}

bool ApplicationManager::ensureBackendAvailable(bool allowStart) {
  QString errorMessage;
  if (controlClient_.ensureConnected(600, &errorMessage)) {
    std::cout << "backend control channel ready." << std::endl;
    return true;
  }

  if (!allowStart) {
    std::cerr << QStringLiteral("backend not connected: %1").arg(errorMessage).toStdString() << std::endl;
    std::cerr << "use --with-backend to let headless auto-start the sibling backend." << std::endl;
    return false;
  }

  if (!startBackendSibling(&errorMessage)) {
    std::cerr << errorMessage.toStdString() << std::endl;
    return false;
  }

  std::cout << QStringLiteral("waiting for backend control channel at %1:%2 ...")
                  .arg(controlClient_.host())
                  .arg(controlClient_.port())
                  .toStdString()
            << std::endl;

  for (int retry = 0; retry < 10; ++retry) {
    if (controlClient_.ensureConnected(600, &errorMessage)) {
      std::cout << "backend control channel ready." << std::endl;
      return true;
    }
    QThread::msleep(200);
  }

  std::cerr << QStringLiteral("backend started but control connection is still unavailable: %1").arg(errorMessage).toStdString() << std::endl;
  return false;
}

void ApplicationManager::releaseBackendControlConnection() {
  controlClient_.disconnectFromServer();
}

bool ApplicationManager::startBackendSibling(QString* errorMessage) {
  if (backendProcess_ && backendProcess_->state() != QProcess::NotRunning) {
    return true;
  }

  const QString backendPath = backendExecutablePath();
  if (backendPath.isEmpty()) {
    if (errorMessage) *errorMessage = QStringLiteral("sibling backend executable was not found");
    return false;
  }

  if (!backendProcess_) {
    backendProcess_ = new QProcess(this);
    backendProcess_->setInputChannelMode(QProcess::ManagedInputChannel);
    backendProcess_->setProcessChannelMode(QProcess::ForwardedChannels);
  }

  QStringList backendArgs{QStringLiteral("--service"), QStringLiteral("--no-console")};
  const QFileInfo configInfo(runtimeConfig_.configPath);
  QString backendEnvFile = runtimeConfig_.backendEnvFile.trimmed();
  if (!backendEnvFile.isEmpty()) {
    QFileInfo envInfo(backendEnvFile);
    if (envInfo.isRelative() && configInfo.exists()) {
      envInfo = QFileInfo(configInfo.dir(), backendEnvFile);
    }
    if (envInfo.exists() && envInfo.isFile()) {
      backendArgs << QStringLiteral("--env-file") << envInfo.absoluteFilePath();
    }
  }

  std::cout << "backend not connected; starting backend in service mode ..." << std::endl;
  backendProcess_->setWorkingDirectory(QFileInfo(backendPath).absolutePath());
  backendProcess_->start(backendPath, backendArgs);
  if (!backendProcess_->waitForStarted(3000)) {
    if (errorMessage) *errorMessage = QStringLiteral("failed to start backend: %1").arg(backendProcess_->errorString());
    return false;
  }

  backendManagedByShell_ = true;
  std::cout << QStringLiteral("backend started in service mode; headless owns terminal control: %1")
                  .arg(backendPath)
                  .toStdString()
            << std::endl;
  return true;
}

QString ApplicationManager::backendExecutablePath() const {
  const QString appDir = QCoreApplication::applicationDirPath();
  const QStringList candidates = {
    QDir(appDir).filePath(QStringLiteral("backend")),
#ifdef Q_OS_WIN
    QDir(appDir).filePath(QStringLiteral("backend.exe")),
#endif
    QDir(appDir).filePath(QStringLiteral("../backend"))
  };
  for (const QString& candidate : candidates) {
    const QFileInfo info(candidate);
    if (info.exists() && info.isFile() && info.isExecutable()) {
      return info.absoluteFilePath();
    }
  }
  return QString();
}

void ApplicationManager::stopManagedBackend() {
  if (!backendManagedByShell_ || !backendProcess_) return;
  if (backendProcess_->state() == QProcess::NotRunning) return;
  std::cout << "stopping managed backend ..." << std::endl;
  backendProcess_->terminate();
  if (!backendProcess_->waitForFinished(2000)) {
    backendProcess_->kill();
    backendProcess_->waitForFinished(1000);
  }
}

QString ApplicationManager::resolveConfigPath() const {
  const QStringList arguments = QCoreApplication::arguments();
  const int configIndex = arguments.indexOf(QStringLiteral("--config"));
  if (configIndex >= 0 && configIndex + 1 < arguments.size()) {
    return QFileInfo(arguments.at(configIndex + 1)).absoluteFilePath();
  }

  const QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  const QString envPath = env.value(QStringLiteral("SPLIT_HEADLESS_CONFIG")).trimmed();
  if (!envPath.isEmpty()) {
    return QFileInfo(envPath).absoluteFilePath();
  }

  const QString appDir = QCoreApplication::applicationDirPath();
  const QStringList candidatePaths = {
    QDir(appDir).filePath(QStringLiteral("split-headless.ini")),
    QDir(appDir).filePath(QStringLiteral("../linux/split-headless.ini")),
    QDir(appDir).filePath(QStringLiteral("../../linux/split-headless.ini"))
  };
  for (const QString& candidate : candidatePaths) {
    if (QFileInfo::exists(candidate)) {
      return QFileInfo(candidate).absoluteFilePath();
    }
  }

  return QFileInfo(candidatePaths.constLast()).absoluteFilePath();
}

