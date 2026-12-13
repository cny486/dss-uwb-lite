#pragma once

#include <QString>
#include <QStringList>

#include "BackendControlClient.h"
#include "RuntimeConfig.h"

class QJsonObject;
class QJsonArray;

class CommandExecutor {
public:
  struct CommandRunResult {
    int exitCode = 0;
    QString stdoutText;
    QString stderrText;
    QJsonObject detail;
  };

  CommandExecutor(const RuntimeConfig& runtimeConfig, BackendControlClient& controlClient);

  int runCommand(const QStringList& args);
  CommandRunResult executeCommand(const QStringList& args);

private:
  CommandRunResult runDevicesBatteryCommand(const QStringList& args);
  CommandRunResult runBackendLogsCommand(const QStringList& args) const;
  QJsonArray parseTargetArgs(const QStringList& args, int startIndex) const;
  int parseIntOption(const QStringList& args,
                     const QString& optionName,
                     int defaultValue,
                     int minValue,
                     int maxValue) const;
  CommandRunResult runSensorCollectionCommand(const QString& action,
                                              const QString& mappedAction,
                                              const QStringList& args);
  CommandRunResult runOtaCommand(const QStringList& args);
  CommandRunResult runOtaSendCommand(const QStringList& args);
  CommandRunResult runOtaFlashCommand(const QStringList& args);
  CommandRunResult runUwbBroadcastTimeCommand(const QStringList& args,
                                              int commandIndex,
                                              const QString& templateName,
                                              const QString& paramValue);
  bool verifySensorCollectionState(const QString& action,
                                   const QJsonObject& controlResponse,
                                   int settleMs,
                                   int statusWaitMs,
                                   QJsonObject* verificationOutput);
  CommandRunResult runServiceCommand(const QString& target, const QStringList& args);
  CommandRunResult runServiceRootCommand(const QStringList& args);
  CommandRunResult runBackendCommand(const QStringList& args);
  CommandRunResult runDevicesCommand(const QStringList& args);
  CommandRunResult formatJsonObject(const QJsonObject& output, bool ok) const;
  CommandRunResult formatJsonResult(const QString& commandName,
                                    const BackendControlClient::RequestResult& result) const;

  const RuntimeConfig& runtimeConfig_;
  BackendControlClient& controlClient_;
};
