#include "ShellController.h"

#include <iostream>

#include "ApplicationManager.h"
#include "ShellCommand.h"

#include <QJsonArray>
#include <QJsonValue>

namespace {

void printShellHomePage() {
  std::cout
    << "\n"
    << "   ███████   ███████   ███████\n"
    << "   ██   ██   ██        ██\n"
    << "   ██   ██   ███████   ███████\n"
    << "   ██   ██        ██        ██\n"
    << "   ███████   ███████   ███████\n"
    << "\n"
    << "Distributed Vibration Sensor Management System\n"
    << "\n"
    << "System state\n"
    << "  - Backend runs in service mode and does not read stdin.\n"
    << "  - Headless owns terminal control for all manual operations.\n"
    << "  - Commands are sent to backend through the control channel.\n"
    << "\n"
    << "Quick start\n"
    << "  - Type help to show the command catalog.\n"
    << "  - Type help at to open the AT command submenu.\n"
    << "  - Type test to enter the fast test menu.\n"
    << "  - Type ping or status for a quick backend check.\n"
    << "  - Type quit to leave the shell.\n"
    << "\n"
    << "Examples\n"
    << "  - ping\n"
    << "  - status\n"
    << "  - list\n"
    << "  - led all\n"
    << std::endl;
}

void printCommandResult(const CommandExecutor::CommandRunResult& result) {
  if (!result.stdoutText.isEmpty()) std::cout << result.stdoutText.toStdString();
  if (!result.stderrText.isEmpty()) std::cerr << result.stderrText.toStdString();
}

}

ShellController::ShellController(ApplicationManager& manager)
  : manager_(manager) {}

int ShellController::run() {
  const bool allowStartBackend = manager_.shouldAutoStartBackend();
  if (!manager_.ensureBackendAvailable(allowStartBackend)) {
    return 1;
  }

  printShellHomePage();
  ShellCommand::Mode mode = ShellCommand::Mode::Normal;
  int pendingOtaFlashSlot = 0;
  QStringList pendingOtaFirmwareCandidates;
  QStringList pendingOtaFirmwareArgs;

  std::string rawLine;
  while (true) {
    std::cout << ShellCommand::shellPrompt(mode).toStdString();
    std::cout.flush();
    if (!std::getline(std::cin, rawLine)) break;

    const QString rawQtLine = QString::fromStdString(rawLine).trimmed();
    const QString normalizedAnswer = rawQtLine.toLower();
    if (!pendingOtaFirmwareCandidates.isEmpty()) {
      bool indexOk = false;
      const int selectedIndex = rawQtLine.toInt(&indexOk);
      if (indexOk && selectedIndex >= 1 && selectedIndex <= pendingOtaFirmwareCandidates.size()) {
        QStringList rerunArgs{QStringLiteral("ota"), QStringLiteral("send")};
        QStringList selectedArgs = pendingOtaFirmwareArgs;
        if (!selectedArgs.isEmpty()) selectedArgs[0] = pendingOtaFirmwareCandidates.at(selectedIndex - 1);
        rerunArgs << selectedArgs;
        pendingOtaFirmwareCandidates.clear();
        pendingOtaFirmwareArgs.clear();
        if (!manager_.ensureBackendAvailable(allowStartBackend)) continue;
        const CommandExecutor::CommandRunResult selectedResult = manager_.executeCommand(rerunArgs);
        printCommandResult(selectedResult);
        if (selectedResult.detail.value(QStringLiteral("otaFlashPrompt")).toBool(false)) {
          pendingOtaFlashSlot = selectedResult.detail.value(QStringLiteral("otaFlashSlot")).toInt();
        }
        continue;
      }
      std::cout << "Firmware selection canceled." << std::endl;
      pendingOtaFirmwareCandidates.clear();
      pendingOtaFirmwareArgs.clear();
    }

    if (pendingOtaFlashSlot > 0
        && (normalizedAnswer == QStringLiteral("yes") || normalizedAnswer == QStringLiteral("y"))) {
      if (!manager_.ensureBackendAvailable(allowStartBackend)) {
        pendingOtaFlashSlot = 0;
        continue;
      }
      const CommandExecutor::CommandRunResult flashResult = manager_.executeCommand({
        QStringLiteral("ota"),
        QStringLiteral("flash"),
        QString::number(pendingOtaFlashSlot)
      });
      printCommandResult(flashResult);
      pendingOtaFlashSlot = 0;
      continue;
    }
    if (pendingOtaFlashSlot > 0
        && (normalizedAnswer == QStringLiteral("no") || normalizedAnswer == QStringLiteral("n"))) {
      std::cout << "OTA flash skipped." << std::endl;
      pendingOtaFlashSlot = 0;
      continue;
    }
    if (pendingOtaFlashSlot > 0) {
      pendingOtaFlashSlot = 0;
    }

    const ShellCommandResolution resolution = ShellCommand::resolve(QString::fromStdString(rawLine), &mode);
    if (!resolution.localOutput.isEmpty()) {
      std::cout << resolution.localOutput.toStdString() << std::endl;
    }
    if (resolution.shouldExit) break;
    if (!resolution.handled || resolution.args.isEmpty()) continue;

    if (!manager_.ensureBackendAvailable(allowStartBackend)) {
      continue;
    }

    const CommandExecutor::CommandRunResult result = manager_.executeCommand(resolution.args);
    printCommandResult(result);
    if (result.detail.value(QStringLiteral("otaFirmwareSelectionRequired")).toBool(false)) {
      pendingOtaFirmwareCandidates.clear();
      const QJsonArray candidates = result.detail.value(QStringLiteral("otaFirmwareCandidates")).toArray();
      for (const QJsonValue& value : candidates) pendingOtaFirmwareCandidates << value.toString();
      pendingOtaFirmwareArgs.clear();
      const QJsonArray originalArgs = result.detail.value(QStringLiteral("otaOriginalArgs")).toArray();
      for (const QJsonValue& value : originalArgs) pendingOtaFirmwareArgs << value.toString();
    }
    if (result.detail.value(QStringLiteral("otaFlashPrompt")).toBool(false)) {
      pendingOtaFlashSlot = result.detail.value(QStringLiteral("otaFlashSlot")).toInt();
    }
  }

  return 0;
}
