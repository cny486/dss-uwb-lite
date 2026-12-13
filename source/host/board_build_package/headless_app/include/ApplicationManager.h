#pragma once

#include <QObject>

#include <memory>

class QProcess;
class CommandExecutor;

#include "BackendControlClient.h"
#include "CommandExecutor.h"
#include "RuntimeConfig.h"

class ApplicationManager : public QObject {
  Q_OBJECT
public:
  explicit ApplicationManager(QObject* parent = nullptr);
  ~ApplicationManager() override;

  bool start();
  bool hasCliCommand() const;
  bool wantsInteractiveShell() const;
  bool wantsCloudAgent() const;
  int runCliCommand();
  bool shouldAutoStartBackend() const;
  bool ensureBackendAvailable(bool allowStart);
  void releaseBackendControlConnection();
  int runCommand(const QStringList& args);
  CommandExecutor::CommandRunResult executeCommand(const QStringList& args);
  const RuntimeConfig& runtimeConfig() const;

private:
  QStringList rawArguments() const;
  QStringList positionalArguments() const;
  bool startBackendSibling(QString* errorMessage);
  QString backendExecutablePath() const;
  void stopManagedBackend();
  QString resolveConfigPath() const;

  RuntimeConfig runtimeConfig_;
  BackendControlClient controlClient_;
  std::unique_ptr<CommandExecutor> commandExecutor_;
  QProcess* backendProcess_ = nullptr;
  bool backendManagedByShell_ = false;
};
