#include "CommandExecutor.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QThread>
#include <QByteArray>
#include <QProcess>
#include <QTimer>

#include <algorithm>
#include <cstdio>

namespace {

struct HeadlessAtCliCommand {
  QString command;
  QString templateName;
  QString paramValue;
  bool valid = false;
};

struct HeadlessUuidSeed {
  bool valid = false;
  bool legacyMode = false;
  QString prefix;
  quint32 startValue = 0;
};

constexpr int kSlpcBackendTimeoutMs = 22000;

QString fallbackCliErrorMessage(const QString& code) {
  const QString normalized = code.trimmed();
  if (normalized == QStringLiteral("invalid_target")) return QStringLiteral("missing target: no device IP or UUID was provided");
  if (normalized == QStringLiteral("target_not_found")) return QStringLiteral("no matching device was found");
  if (normalized == QStringLiteral("target_offline")) return QStringLiteral("device matched, but it is currently offline");
  if (normalized == QStringLiteral("target_ambiguous")) return QStringLiteral("target matched multiple devices; use a more specific identifier");
  if (normalized == QStringLiteral("send_failed")) return QStringLiteral("device is online, but the command send failed");
  if (normalized == QStringLiteral("invalid_uuid_value")) return QStringLiteral("invalid UUID value");
  return normalized;
}

QString summarizeTargetLabel(const QJsonObject& item) {
  const QString requested = item.value(QStringLiteral("requested")).toString().trimmed();
  const QString requestedTarget = item.value(QStringLiteral("requested_target")).toString().trimmed();
  const QString target = item.value(QStringLiteral("target")).toString().trimmed();
  const QString ip = item.value(QStringLiteral("ip")).toString().trimmed();
  const QString uuid6 = item.value(QStringLiteral("uuid6")).toString().trimmed();
  const QString uuidSuffix = item.value(QStringLiteral("uuid_suffix")).toString().trimmed();
  const QString uuidDisplay = item.value(QStringLiteral("uuid_display")).toString().trimmed();

  QString label = requested;
  if (label.isEmpty()) label = requestedTarget;
  if (label.isEmpty()) label = uuidDisplay;
  if (label.isEmpty()) label = uuid6;
  if (label.isEmpty()) label = uuidSuffix;
  if (label.isEmpty()) label = target;
  if (label.isEmpty()) label = ip;
  if (label.isEmpty()) label = QStringLiteral("unknown target");
  return label;
}

QString summarizeFailureItem(const QJsonObject& item) {
  const QString label = summarizeTargetLabel(item);
  QString detail = item.value(QStringLiteral("error_message")).toString().trimmed();
  if (detail.isEmpty()) detail = fallbackCliErrorMessage(item.value(QStringLiteral("error_code")).toString());
  if (detail.isEmpty()) detail = fallbackCliErrorMessage(item.value(QStringLiteral("error")).toString());
  if (detail.isEmpty()) detail = QStringLiteral("command failed");
  return QStringLiteral("%1: %2").arg(label, detail);
}

QString summarizeRequestedResults(const QJsonArray& requestedResults, int maxItems = 3) {
  QStringList parts;
  int emitted = 0;
  for (const QJsonValue& value : requestedResults) {
    const QJsonObject item = value.toObject();
    if (item.value(QStringLiteral("success")).toBool(false)) continue;
    parts.append(summarizeFailureItem(item));
    ++emitted;
    if (emitted >= maxItems) break;
  }
  const int failedTotal = std::count_if(requestedResults.begin(), requestedResults.end(), [](const QJsonValue& value) {
    return !value.toObject().value(QStringLiteral("success")).toBool(false);
  });
  if (failedTotal > emitted) parts.append(QStringLiteral("%1 more failures not shown").arg(failedTotal - emitted));
  return parts.join(QStringLiteral("; "));
}

QString formatBatteryMv(double batteryMv) {
  if (batteryMv < 0.0) return QStringLiteral("unknown");
  return QStringLiteral("%1 mV").arg(static_cast<qint64>(batteryMv));
}

QString summarizeBatteryStatus(const QJsonObject& statusResponse,
                              const QJsonArray& requestedTargets,
                              bool applyToAll) {
  const QJsonArray devices = statusResponse.value(QStringLiteral("result")).toObject().value(QStringLiteral("devices")).toArray();
  QStringList lines;
  for (const QJsonValue& deviceValue : devices) {
    const QJsonObject device = deviceValue.toObject();
    const QString ip = device.value(QStringLiteral("ip")).toString().trimmed();
    const QString uuid6 = device.value(QStringLiteral("uuid6")).toString().trimmed();
    const double batteryMv = device.value(QStringLiteral("batteryMv")).toDouble(-1.0);

    if (!applyToAll && !requestedTargets.isEmpty()) {
      bool matched = false;
      for (const QJsonValue& targetValue : requestedTargets) {
        const QString target = targetValue.toString().trimmed();
        if (!target.isEmpty() && (target.compare(ip, Qt::CaseInsensitive) == 0 || target.compare(uuid6, Qt::CaseInsensitive) == 0)) {
          matched = true;
          break;
        }
      }
      if (!matched) continue;
    }

    lines.append(QStringLiteral("%1 (uuid=%2): %3")
                   .arg(ip.isEmpty() ? QStringLiteral("unknown-ip") : ip,
                        uuid6.isEmpty() ? QStringLiteral("-") : uuid6,
                        formatBatteryMv(batteryMv)));
  }

  if (lines.isEmpty()) return QStringLiteral("devices battery ok: battery value not available yet");
  return QStringLiteral("devices battery result\n  - %1").arg(lines.join(QStringLiteral("\n  - ")));
}

QString resolveBackendLogDir(const RuntimeConfig& runtimeConfig) {
  const QFileInfo configInfo(runtimeConfig.configPath);
  const QString baseDir = configInfo.exists() ? configInfo.dir().absolutePath() : QDir::currentPath();
  QString configuredLogDir;

  QString envFilePath = runtimeConfig.backendEnvFile.trimmed();
  if (!envFilePath.isEmpty()) {
    QFileInfo envInfo(envFilePath);
    if (envInfo.isRelative()) envInfo = QFileInfo(QDir(baseDir), envFilePath);
    QFile envFile(envInfo.absoluteFilePath());
    if (envFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
      while (!envFile.atEnd()) {
        const QString line = QString::fromUtf8(envFile.readLine()).trimmed();
        if (!line.startsWith(QStringLiteral("BACKEND_LOG_DIR="))) continue;
        QString configured = line.mid(QStringLiteral("BACKEND_LOG_DIR=").size()).trimmed();
        if (configured.size() >= 2 && ((configured.startsWith('"') && configured.endsWith('"')) || (configured.startsWith('\'') && configured.endsWith('\'')))) {
          configured = configured.mid(1, configured.size() - 2);
        }
        configuredLogDir = configured;
        break;
      }
    }
  }

  QStringList candidates;
  if (!configuredLogDir.isEmpty()) {
    QFileInfo configuredInfo(configuredLogDir);
    if (configuredInfo.isAbsolute()) {
      candidates << configuredInfo.absoluteFilePath();
    } else {
      candidates << QFileInfo(QDir(baseDir), configuredLogDir).absoluteFilePath();
      candidates << QFileInfo(QDir(QDir(baseDir).absoluteFilePath(QStringLiteral(".."))), configuredLogDir).absoluteFilePath();
      candidates << QFileInfo(QDir(QCoreApplication::applicationDirPath()), configuredLogDir).absoluteFilePath();
      candidates << QFileInfo(QDir::current(), configuredLogDir).absoluteFilePath();
    }
  }

  candidates << QDir(baseDir).filePath(QStringLiteral("logs/backend"));
  candidates << QDir(baseDir).filePath(QStringLiteral("../logs/backend"));
  candidates << QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("logs/backend"));
  candidates << QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../../logs/backend"));
  candidates << QDir::current().filePath(QStringLiteral("logs/backend"));

  for (const QString& candidate : candidates) {
    const QString cleaned = QDir::cleanPath(candidate);
    if (QDir(cleaned).exists()) return cleaned;
  }

  return QDir::cleanPath(candidates.isEmpty() ? QDir(baseDir).filePath(QStringLiteral("logs/backend")) : candidates.first());
}

QString readBackendLogTail(const QString& logDirPath, int lineCount, QString* errorMessage) {
  QDir logDir(logDirPath);
  if (!logDir.exists()) {
    if (errorMessage) *errorMessage = QStringLiteral("backend log directory does not exist: %1").arg(logDirPath);
    return QString();
  }

  const QFileInfoList files = logDir.entryInfoList(QStringList{QStringLiteral("app-*.log")}, QDir::Files, QDir::Time);
  if (files.isEmpty()) {
    if (errorMessage) *errorMessage = QStringLiteral("no backend log files were found in: %1").arg(logDirPath);
    return QString();
  }

  QFile file(files.first().absoluteFilePath());
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
    if (errorMessage) *errorMessage = QStringLiteral("failed to open backend log file: %1").arg(files.first().absoluteFilePath());
    return QString();
  }

  const QString text = QString::fromUtf8(file.readAll());
  const QStringList lines = text.split(QRegularExpression(QStringLiteral("\r?\n")), Qt::SkipEmptyParts);
  if (lines.isEmpty()) {
    if (errorMessage) *errorMessage = QStringLiteral("backend log file is empty: %1").arg(files.first().absoluteFilePath());
    return QString();
  }

  const int takeCount = qMax(1, lineCount);
  const int startIndex = qMax(0, lines.size() - takeCount);
  QStringList tail;
  for (int index = startIndex; index < lines.size(); ++index) tail.append(lines.at(index));
  return QStringLiteral("backend logs tail (%1)\n  file: %2\n  - %3")
    .arg(tail.size())
    .arg(files.first().absoluteFilePath())
    .arg(tail.join(QStringLiteral("\n  - ")));
}

QString summarizeControlResult(const QString& commandName, const QJsonObject& responseObject) {
  const QJsonObject result = responseObject.value(QStringLiteral("result")).toObject();
  const QJsonArray requestedResults = result.value(QStringLiteral("requestedResults")).toArray();
  const int requestedCount = result.value(QStringLiteral("requestedCount")).toInt(requestedResults.size());
  const int successCount = result.value(QStringLiteral("successCount")).toInt();
  const int failedCount = result.value(QStringLiteral("failedCount")).toInt();

  if (!requestedResults.isEmpty()) {
    if (failedCount > 0) {
      const QString details = summarizeRequestedResults(requestedResults);
      return QStringLiteral("%1 failed: success %2 / %3, failed %4. %5").arg(commandName).arg(successCount).arg(requestedCount).arg(failedCount).arg(details);
    }
    return QStringLiteral("%1 ok: success %2 / %3").arg(commandName).arg(successCount).arg(requestedCount);
  }

  const QString backendSummary = result.value(QStringLiteral("summary")).toString().trimmed();
  if (!backendSummary.isEmpty()) return QStringLiteral("%1: %2").arg(commandName, backendSummary);
  if (commandName == QStringLiteral("devices list")) {
    QString summary = QStringLiteral("devices list: online %1, sensors %2, UWB %3")
      .arg(result.value(QStringLiteral("total_count")).toInt())
      .arg(result.value(QStringLiteral("sensor_count")).toInt())
      .arg(result.value(QStringLiteral("uwb_count")).toInt());
    const QJsonArray devices = result.value(QStringLiteral("devices")).toArray();
    if (!devices.isEmpty()) {
      QStringList lines;
      for (const QJsonValue& value : devices) {
        const QJsonObject device = value.toObject();
        const QString kind = device.value(QStringLiteral("kind")).toString(QStringLiteral("device"));
        const QString ip = device.value(QStringLiteral("ip")).toString(QStringLiteral("unknown-ip"));
        QString uuid6 = device.value(QStringLiteral("uuid6")).toString().trimmed();
        if (uuid6.isEmpty()) uuid6 = device.value(QStringLiteral("uuid_suffix")).toString().trimmed();
        if (uuid6.isEmpty()) {
          const QString uuidDisplay = device.value(QStringLiteral("uuid_display")).toString().trimmed();
          if (!uuidDisplay.isEmpty()) uuid6 = uuidDisplay.right(6);
        }
        if (uuid6.isEmpty()) uuid6 = QStringLiteral("-");
        lines.append(QStringLiteral("  - %1 %2 uuid6=%3").arg(kind, ip, uuid6));
      }
      summary += QStringLiteral("\n") + lines.join(QStringLiteral("\n"));
    }
    return summary;
  }
  if (commandName == QStringLiteral("devices status")) return QStringLiteral("devices status: devices %1, known status %2, sampling %3, uploading %4").arg(result.value(QStringLiteral("count")).toInt()).arg(result.value(QStringLiteral("knownStatusCount")).toInt()).arg(result.value(QStringLiteral("samplingCount")).toInt()).arg(result.value(QStringLiteral("uploadingCount")).toInt());
  if (commandName == QStringLiteral("backend ping")) return QStringLiteral("backend ping ok");
  if (commandName == QStringLiteral("backend udp")) return QStringLiteral("backend udp: sent %1 UDP broadcast packets").arg(result.value(QStringLiteral("sent")).toInt());
  if (commandName == QStringLiteral("backend options")) return QStringLiteral("backend options: updated runtime options");
  if (commandName == QStringLiteral("backend finish-sd")) return QStringLiteral("backend finish-sd: finalized active SD upload sessions");
  if (commandName == QStringLiteral("devices raw send")) return QStringLiteral("devices raw send: sent to %1").arg(result.value(QStringLiteral("ip")).toString(QStringLiteral("target")));
  if (commandName == QStringLiteral("devices raw broadcast")) return QStringLiteral("devices raw broadcast: success %1 / %2, failed %3")
    .arg(result.value(QStringLiteral("count_success")).toInt())
    .arg(result.value(QStringLiteral("count_total")).toInt())
    .arg(result.value(QStringLiteral("count_failed")).toInt());
  if (commandName == QStringLiteral("ota flash")) return QStringLiteral("ota flash broadcast: success %1 / %2, failed %3")
    .arg(result.value(QStringLiteral("count_success")).toInt())
    .arg(result.value(QStringLiteral("count_total")).toInt())
    .arg(result.value(QStringLiteral("count_failed")).toInt());
  if (commandName == QStringLiteral("backend status")) {
    const QJsonObject devices = result.value(QStringLiteral("devices")).toObject();
    return QStringLiteral("backend status: sensors %1, UWB %2, uptime %3 sec").arg(devices.value(QStringLiteral("sensor_count")).toInt()).arg(devices.value(QStringLiteral("uwb_count")).toInt()).arg(result.value(QStringLiteral("uptime_sec")).toInt());
  }
  if (commandName == QStringLiteral("backend save-data")) return QStringLiteral("backend save-data: save request sent");
  return QStringLiteral("%1: completed").arg(commandName);
}

QString summarizeCliOutputObject(const QJsonObject& output) {
  const QString commandName = output.value(QStringLiteral("command")).toString().trimmed();
  const bool ok = output.value(QStringLiteral("ok")).toBool(false);
  if (output.contains(QStringLiteral("response"))) {
    const QJsonObject responseObject = output.value(QStringLiteral("response")).toObject();
    if (!ok) {
      QString errorText = output.value(QStringLiteral("error")).toString().trimmed();
      if (errorText.isEmpty()) {
        const QJsonObject errorObject = responseObject.value(QStringLiteral("error")).toObject();
        errorText = errorObject.value(QStringLiteral("message")).toString().trimmed();
        if (errorText.isEmpty()) errorText = fallbackCliErrorMessage(errorObject.value(QStringLiteral("code")).toString());
      }
      if (errorText.isEmpty()) errorText = QStringLiteral("command failed");
      return QStringLiteral("%1 failed: %2").arg(commandName, errorText);
    }
    return summarizeControlResult(commandName, responseObject);
  }
  if (output.contains(QStringLiteral("controlResponse"))) {
    const QJsonObject controlResponse = output.value(QStringLiteral("controlResponse")).toObject();
    QString summary = summarizeControlResult(commandName, controlResponse);
    if (output.value(QStringLiteral("requestedVerification")).toBool(false)) {
      const QJsonObject verification = output.value(QStringLiteral("verification")).toObject();
      if (verification.value(QStringLiteral("skipped")).toBool(false)) summary += QStringLiteral("; state verification skipped");
      else {
        const int passCount = verification.value(QStringLiteral("passCount")).toInt();
        const int targetCount = verification.value(QStringLiteral("targetCount")).toInt();
        summary += output.value(QStringLiteral("ok")).toBool(false) ? QStringLiteral("; state verification passed %1 / %2").arg(passCount).arg(targetCount) : QStringLiteral("; state verification failed %1 / %2").arg(passCount).arg(targetCount);
      }
    }
    return summary;
  }
  if (!ok) {
    const QString errorText = output.value(QStringLiteral("error")).toString().trimmed();
    return QStringLiteral("%1 failed: %2").arg(commandName, errorText.isEmpty() ? QStringLiteral("command failed") : errorText);
  }
  return commandName.isEmpty() ? QStringLiteral("completed") : QStringLiteral("%1: completed").arg(commandName);
}

QString normalizeHeadlessAtTemplate(QString templateName) {
  templateName = templateName.trimmed().toUpper();
  if (templateName.isEmpty()) return QString();
  if (!templateName.startsWith(QStringLiteral("AT+"))) templateName.prepend(QStringLiteral("AT+"));
  return templateName;
}

HeadlessAtCliCommand parseHeadlessAtCommand(const QStringList& args, int commandIndex) {
  HeadlessAtCliCommand parsed;
  if (commandIndex < 0 || commandIndex >= args.size()) return parsed;
  const QString firstToken = args.at(commandIndex).trimmed();
  if (firstToken.isEmpty()) return parsed;
  const int paramIndex = args.indexOf(QStringLiteral("--param"), commandIndex + 1);
  if (paramIndex > commandIndex && paramIndex + 1 < args.size()) {
    parsed.templateName = normalizeHeadlessAtTemplate(firstToken);
    parsed.paramValue = args.at(paramIndex + 1).trimmed();
    parsed.valid = !parsed.templateName.isEmpty();
    return parsed;
  }
  parsed.command = firstToken;
  parsed.valid = true;
  return parsed;
}

QJsonArray parseHeadlessTargets(const QStringList& args, int startIndex, const QStringList& optionsWithValue = {}) {
  QSet<QString> optionsWithPayload;
  for (const QString& option : optionsWithValue) optionsWithPayload.insert(option);
  QJsonArray targets;
  for (int index = startIndex; index < args.size(); ++index) {
    const QString token = args.at(index).trimmed();
    if (token.isEmpty()) continue;
    if (token == QStringLiteral("--all") || token == QStringLiteral("--no-verify") || token == QStringLiteral("--verify") || token == QStringLiteral("--refresh") || optionsWithPayload.contains(token)) {
      if (optionsWithPayload.contains(token)) ++index;
      continue;
    }
    targets.append(token);
  }
  return targets;
}

HeadlessUuidSeed parseHeadlessUuidSeed(const QString& token) {
  HeadlessUuidSeed seed;
  const QString trimmed = token.trimmed();
  const QRegularExpression legacyRe(QStringLiteral("^[0-9A-Fa-f]{6}$"));
  const QRegularExpression modernRe(QStringLiteral("^(dss-\\d{4,6}-[A-Za-z0-9_-]{1,16}-[pPeEbB]-)(\\d{6})$"));
  if (legacyRe.match(trimmed).hasMatch()) {
    bool ok = false;
    const quint32 value = trimmed.toUInt(&ok, 16);
    if (!ok || value > 0xFFFFFFu) return seed;
    seed.valid = true;
    seed.legacyMode = true;
    seed.startValue = value;
    return seed;
  }
  const QRegularExpressionMatch match = modernRe.match(trimmed);
  if (!match.hasMatch()) return seed;
  bool ok = false;
  const quint32 value = match.captured(2).toUInt(&ok, 10);
  if (!ok || value > 999999u) return seed;
  seed.valid = true;
  QString prefix = match.captured(1);
  const int modelSep = prefix.lastIndexOf(QLatin1Char('-'), prefix.size() - 2);
  if (modelSep >= 0 && modelSep + 1 < prefix.size()) {
    prefix[modelSep + 1] = prefix[modelSep + 1].toLower();
  }
  seed.prefix = prefix;
  seed.startValue = value;
  return seed;
}

QString normalizeHeadlessTriggerMode(QString mode) {
  mode = mode.trimmed().toLower();
  if (mode == QStringLiteral("digital") || mode == QStringLiteral("digit") || mode == QStringLiteral("0")) return QStringLiteral("digital");
  if (mode == QStringLiteral("analog") || mode == QStringLiteral("analogue") || mode == QStringLiteral("1")) return QStringLiteral("analog");
  if (mode == QStringLiteral("off") || mode == QStringLiteral("none") || mode == QStringLiteral("disable") || mode == QStringLiteral("disabled")) return QStringLiteral("off");
  return QString();
}

bool serviceActionAllowed(const QString& value) {
  return value == QStringLiteral("start")
      || value == QStringLiteral("stop")
      || value == QStringLiteral("restart")
      || value == QStringLiteral("status");
}

QString serviceNameForTarget(const QString& target) {
  if (target == QStringLiteral("backend")) return QStringLiteral("split-backend.service");
  if (target == QStringLiteral("headless")) return QStringLiteral("split-headless.service");
  return QString();
}

QString normalizeUuid6Text(QString value) {
  value = value.trimmed();
  if (value.isEmpty()) return QString();
  value.remove(QRegularExpression(QStringLiteral("[^0-9A-Fa-f]")));
  if (value.size() < 6) return QString();
  return value.right(6).toUpper();
}

QString deviceUuid6FromObject(const QJsonObject& device) {
  QString uuid6 = device.value(QStringLiteral("uuid6")).toString().trimmed();
  if (uuid6.isEmpty()) uuid6 = device.value(QStringLiteral("uuid_suffix")).toString().trimmed();
  if (uuid6.isEmpty()) uuid6 = normalizeUuid6Text(device.value(QStringLiteral("uuid_display")).toString());
  return uuid6.toUpper();
}

QString deviceLabelFromObject(const QJsonObject& device) {
  const QString ip = device.value(QStringLiteral("ip")).toString().trimmed();
  const QString uuid6 = deviceUuid6FromObject(device);
  if (!uuid6.isEmpty() && !ip.isEmpty()) return QStringLiteral("%1 (%2)").arg(uuid6, ip);
  if (!uuid6.isEmpty()) return uuid6;
  if (!ip.isEmpty()) return ip;
  return QStringLiteral("unknown");
}

QJsonArray sensorDevicesFromListResponse(const QJsonObject& response) {
  QJsonArray out;
  const QJsonArray devices = response.value(QStringLiteral("result")).toObject().value(QStringLiteral("devices")).toArray();
  for (const QJsonValue& value : devices) {
    const QJsonObject device = value.toObject();
    if (device.value(QStringLiteral("kind")).toString() == QStringLiteral("uwb")) continue;
    if (!device.value(QStringLiteral("connected")).toBool(true)) continue;
    out.append(device);
  }
  return out;
}

QJsonObject findDeviceByTarget(const QJsonArray& devices, const QString& target) {
  const QString normalized = target.trimmed();
  const QString normalizedUuid6 = normalizeUuid6Text(normalized);
  for (const QJsonValue& value : devices) {
    const QJsonObject device = value.toObject();
    const QString ip = device.value(QStringLiteral("ip")).toString().trimmed();
    const QString uuid6 = deviceUuid6FromObject(device);
    const QString uuidDisplay = device.value(QStringLiteral("uuid_display")).toString().trimmed();
    if (!ip.isEmpty() && ip.compare(normalized, Qt::CaseInsensitive) == 0) return device;
    if (!uuid6.isEmpty() && uuid6.compare(normalized, Qt::CaseInsensitive) == 0) return device;
    if (!normalizedUuid6.isEmpty() && !uuid6.isEmpty() && uuid6.compare(normalizedUuid6, Qt::CaseInsensitive) == 0) return device;
    if (!uuidDisplay.isEmpty() && uuidDisplay.compare(normalized, Qt::CaseInsensitive) == 0) return device;
  }
  return QJsonObject();
}

QString onlineDevicesHint(const QJsonArray& devices) {
  QStringList lines;
  for (const QJsonValue& value : devices) {
    lines.append(QStringLiteral("  - %1").arg(deviceLabelFromObject(value.toObject())));
  }
  if (lines.isEmpty()) return QStringLiteral("Online devices:\n  - none");
  return QStringLiteral("Online devices:\n%1").arg(lines.join(QStringLiteral("\n")));
}

QString buildUwbControlPayloadBase64(quint16 commandCode, quint32 channelValue = 0) {
  const quint8 channel = static_cast<quint8>(channelValue & 0xFFu);
  const quint64 para = (static_cast<quint64>(commandCode) << 16)
                     | (static_cast<quint64>(channel) << 32);
  QByteArray bytes(19, '\0');
  bytes[0] = 'A'; bytes[1] = 'T'; bytes[2] = '+'; bytes[3] = '\0';
  bytes[4] = 'U'; bytes[5] = 'W'; bytes[6] = 'B'; bytes[7] = '\0';
  for (int index = 0; index < 8; ++index) {
    bytes[8 + index] = static_cast<char>((para >> (8 * index)) & 0xFFu);
  }
  bytes[16] = 'E'; bytes[17] = 'A'; bytes[18] = 'T';
  return QString::fromLatin1(bytes.toBase64());
}

QString incrementHeadlessUuid(const HeadlessUuidSeed& seed, int offset, bool* okOut = nullptr) {
  if (okOut) *okOut = false;
  if (!seed.valid || offset < 0) return QString();
  if (seed.legacyMode) {
    const quint32 value = seed.startValue + static_cast<quint32>(offset);
    if (value > 0xFFFFFFu) return QString();
    if (okOut) *okOut = true;
    return QStringLiteral("%1").arg(value, 6, 16, QLatin1Char('0')).toUpper();
  }
  const quint32 value = seed.startValue + static_cast<quint32>(offset);
  if (value > 999999u) return QString();
  if (okOut) *okOut = true;
  return seed.prefix + QStringLiteral("%1").arg(value, 6, 10, QLatin1Char('0'));
}

QString optionValue(const QStringList& args, const QString& optionName, const QString& defaultValue = QString()) {
  const int index = args.indexOf(optionName);
  if (index < 0 || index + 1 >= args.size()) return defaultValue;
  return args.at(index + 1).trimmed();
}

bool optionEnabledValue(const QString& value, bool* ok = nullptr) {
  const QString normalized = value.trimmed().toLower();
  if (ok) *ok = true;
  if (normalized == QStringLiteral("1") || normalized == QStringLiteral("true") || normalized == QStringLiteral("on") || normalized == QStringLiteral("yes")) return true;
  if (normalized == QStringLiteral("0") || normalized == QStringLiteral("false") || normalized == QStringLiteral("off") || normalized == QStringLiteral("no")) return false;
  if (ok) *ok = false;
  return false;
}

QString normalizeRawPayloadBase64(const QStringList& args, int startIndex, bool* okOut, QString* errorOut) {
  if (okOut) *okOut = false;
  if (errorOut) errorOut->clear();
  const QString hexValue = optionValue(args, QStringLiteral("--hex"));
  if (!hexValue.isEmpty()) {
    QString cleaned = hexValue;
    cleaned.remove(QRegularExpression(QStringLiteral("\\s+")));
    if (cleaned.size() % 2 != 0) {
      if (errorOut) *errorOut = QStringLiteral("hex payload must contain an even number of digits");
      return QString();
    }
    const QByteArray bytes = QByteArray::fromHex(cleaned.toLatin1());
    if (bytes.isEmpty() && !cleaned.isEmpty()) {
      if (errorOut) *errorOut = QStringLiteral("invalid hex payload");
      return QString();
    }
    if (okOut) *okOut = true;
    return QString::fromLatin1(bytes.toBase64());
  }
  const QString base64Value = optionValue(args, QStringLiteral("--base64"));
  if (!base64Value.isEmpty()) {
    if (okOut) *okOut = true;
    return base64Value;
  }
  if (startIndex >= 0 && startIndex < args.size()) {
    if (okOut) *okOut = true;
    return args.at(startIndex).trimmed();
  }
  if (errorOut) *errorOut = QStringLiteral("missing raw payload; use --hex HEX or --base64 BASE64");
  return QString();
}

QStringList firmwareSearchRoots(const RuntimeConfig& runtimeConfig) {
  QStringList roots;
  const QFileInfo configInfo(runtimeConfig.configPath);
  if (configInfo.exists()) {
    roots << configInfo.dir().absolutePath();
    roots << QDir(configInfo.dir()).filePath(QStringLiteral("firmware"));
    roots << QDir(configInfo.dir()).filePath(QStringLiteral("ota"));
    roots << QDir(configInfo.dir()).filePath(QStringLiteral(".."));
  }
  roots << QDir::currentPath();
  roots << QDir::current().filePath(QStringLiteral("firmware"));
  roots << QDir::current().filePath(QStringLiteral("ota"));
  roots << QCoreApplication::applicationDirPath();
  roots << QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("firmware"));
  roots.removeDuplicates();
  return roots;
}

QString resolveFirmwareFilePath(const QString& fileName, const RuntimeConfig& runtimeConfig, QString* errorOut, QStringList* matchesOut = nullptr) {
  const QString trimmed = fileName.trimmed();
  if (trimmed.isEmpty()) {
    if (errorOut) *errorOut = QStringLiteral("missing firmware file name; usage: otasend <firmware.bin> <slot 1-5>");
    return QString();
  }

  const QFileInfo directInfo(trimmed);
  if (directInfo.exists() && directInfo.isFile()) return directInfo.absoluteFilePath();
  if (directInfo.isAbsolute()) {
    if (errorOut) *errorOut = QStringLiteral("firmware file was not found: %1").arg(trimmed);
    return QString();
  }

  QStringList matches;
  for (const QString& root : firmwareSearchRoots(runtimeConfig)) {
    QDir rootDir(root);
    if (!rootDir.exists()) continue;
    const QFileInfo candidate(rootDir, trimmed);
    if (candidate.exists() && candidate.isFile()) {
      matches << candidate.absoluteFilePath();
      continue;
    }
    QDirIterator it(rootDir.absolutePath(), QStringList{trimmed}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
      matches << QFileInfo(it.next()).absoluteFilePath();
      if (matches.size() > 8) break;
    }
    if (!matches.isEmpty()) break;
  }
  matches.removeDuplicates();
  if (matchesOut) *matchesOut = matches;
  if (matches.size() == 1) return matches.first();
  if (matches.size() > 1) {
    QStringList lines;
    for (int index = 0; index < matches.size(); ++index) {
      lines << QStringLiteral("  %1. %2").arg(index + 1).arg(matches.at(index));
    }
    if (errorOut) *errorOut = QStringLiteral("multiple firmware files matched %1:\n%2\nSelect firmware number:").arg(trimmed, lines.join(QStringLiteral("\n")));
    return QString();
  }

  if (errorOut) *errorOut = QStringLiteral("firmware file was not found: %1\nSearch roots:\n  - %2").arg(trimmed, firmwareSearchRoots(runtimeConfig).join(QStringLiteral("\n  - ")));
  return QString();
}

int parseOtaSlotToken(const QString& token, bool* okOut) {
  bool ok = false;
  const int slot = token.trimmed().toInt(&ok);
  if (!ok || slot < 1 || slot > 5) {
    if (okOut) *okOut = false;
    return 1;
  }
  if (okOut) *okOut = true;
  return slot;
}

CommandExecutor::CommandRunResult makeStdoutResult(const QString& text, int exitCode = 0) {
  CommandExecutor::CommandRunResult result;
  result.exitCode = exitCode;
  result.stdoutText = text.endsWith(QLatin1Char('\n')) ? text : text + QStringLiteral("\n");
  return result;
}

CommandExecutor::CommandRunResult makeStderrResult(const QString& text, int exitCode = 2) {
  CommandExecutor::CommandRunResult result;
  result.exitCode = exitCode;
  result.stderrText = text.endsWith(QLatin1Char('\n')) ? text : text + QStringLiteral("\n");
  return result;
}

}

CommandExecutor::CommandExecutor(const RuntimeConfig& runtimeConfig, BackendControlClient& controlClient)
  : runtimeConfig_(runtimeConfig), controlClient_(controlClient) {}

int CommandExecutor::runCommand(const QStringList& args) {
  const CommandRunResult result = executeCommand(args);
  if (!result.stdoutText.isEmpty()) {
    const QByteArray text = result.stdoutText.toLocal8Bit();
    std::fwrite(text.constData(), 1, static_cast<size_t>(text.size()), stdout);
    std::fflush(stdout);
  }
  if (!result.stderrText.isEmpty()) {
    const QByteArray text = result.stderrText.toLocal8Bit();
    std::fwrite(text.constData(), 1, static_cast<size_t>(text.size()), stderr);
    std::fflush(stderr);
  }
  return result.exitCode;
}

CommandExecutor::CommandRunResult CommandExecutor::executeCommand(const QStringList& args) {
  if (args.isEmpty()) return CommandRunResult{};
  const QString root = args.first();
  if (root == QStringLiteral("service")) return runServiceRootCommand(args.mid(1));
  if (root == QStringLiteral("headless")) return runServiceCommand(QStringLiteral("headless"), args.mid(1));
  if (root == QStringLiteral("backend")) return runBackendCommand(args.mid(1));
  if (root == QStringLiteral("devices")) return runDevicesCommand(args.mid(1));
  if (root == QStringLiteral("ota")) return runOtaCommand(args.mid(1));
  return makeStderrResult(QStringLiteral("unknown command: %1").arg(args.join(' ')));
}

QJsonArray CommandExecutor::parseTargetArgs(const QStringList& args, int startIndex) const {
  return parseHeadlessTargets(args, startIndex, {QStringLiteral("--settle-ms"), QStringLiteral("--status-wait-ms")});
}

int CommandExecutor::parseIntOption(const QStringList& args, const QString& optionName, int defaultValue, int minValue, int maxValue) const {
  const int optionIndex = args.indexOf(optionName);
  if (optionIndex < 0 || optionIndex + 1 >= args.size()) return defaultValue;
  bool ok = false;
  const int parsed = args.at(optionIndex + 1).trimmed().toInt(&ok);
  if (!ok) return defaultValue;
  return qBound(minValue, parsed, maxValue);
}

CommandExecutor::CommandRunResult CommandExecutor::runSensorCollectionCommand(const QString& action, const QString& mappedAction, const QStringList& args) {
  const bool applyToAll = args.contains(QStringLiteral("--all"));
  const bool verify = !args.contains(QStringLiteral("--no-verify"));
  const int settleMs = parseIntOption(args, QStringLiteral("--settle-ms"), action.contains(QStringLiteral("upload")) ? 1500 : 1200, 200, 10000);
  const int statusWaitMs = parseIntOption(args, QStringLiteral("--status-wait-ms"), 900, 200, 10000);
  const QJsonArray targets = parseTargetArgs(args, 2);
  const BackendControlClient::RequestResult controlResult = controlClient_.controlSensorCollection(mappedAction, targets, applyToAll);
  if (!verify || action == QStringLiteral("request-status") || !controlResult.ok) return formatJsonResult(QStringLiteral("devices collect %1").arg(action), controlResult);

  QJsonObject output;
  output.insert(QStringLiteral("command"), QStringLiteral("devices collect %1").arg(action));
  output.insert(QStringLiteral("endpoint"), QJsonObject{{QStringLiteral("host"), runtimeConfig_.controlEndpoint.host}, {QStringLiteral("port"), runtimeConfig_.controlEndpoint.port}});
  output.insert(QStringLiteral("controlResponse"), controlResult.response);
  output.insert(QStringLiteral("requestedVerification"), true);
  output.insert(QStringLiteral("settleMs"), settleMs);
  output.insert(QStringLiteral("statusWaitMs"), statusWaitMs);
  QJsonObject verification;
  const bool verifiedOk = verifySensorCollectionState(action, controlResult.response, settleMs, statusWaitMs, &verification);
  output.insert(QStringLiteral("verification"), verification);
  output.insert(QStringLiteral("ok"), verifiedOk);
  return formatJsonObject(output, verifiedOk);
}

CommandExecutor::CommandRunResult CommandExecutor::runServiceRootCommand(const QStringList& args) {
  if (args.size() < 2) {
    return makeStderrResult(QStringLiteral("usage: service <backend|headless> <start|stop|restart|status>"));
  }
  return runServiceCommand(args.at(0).trimmed().toLower(), args.mid(1));
}

CommandExecutor::CommandRunResult CommandExecutor::runServiceCommand(const QString& target, const QStringList& args) {
  if (args.isEmpty()) {
    return makeStderrResult(QStringLiteral("usage: %1 <start|stop|restart|status>").arg(target));
  }

  const QString action = args.first().trimmed().toLower();
  const QString service = serviceNameForTarget(target.trimmed().toLower());
  if (service.isEmpty() || !serviceActionAllowed(action)) {
    return makeStderrResult(QStringLiteral("unsupported service command. usage: service <backend|headless> <start|stop|restart|status>"));
  }

#ifdef Q_OS_LINUX
  if (target == QStringLiteral("headless") && (action == QStringLiteral("stop") || action == QStringLiteral("restart"))) {
    const bool started = QProcess::startDetached(QStringLiteral("systemctl"), {action, service});
    return started
      ? makeStdoutResult(QStringLiteral("accepted: headless service %1 started; this control connection may close").arg(action))
      : makeStderrResult(QStringLiteral("failed to start detached systemctl %1 %2").arg(action, service), 1);
  }

  QStringList processArgs;
  if (action == QStringLiteral("status")) {
    processArgs << QStringLiteral("status") << service << QStringLiteral("--no-pager") << QStringLiteral("-l");
  } else {
    processArgs << action << service;
  }

  QProcess process;
  process.start(QStringLiteral("systemctl"), processArgs);
  const bool started = process.waitForStarted(3000);
  if (started) process.waitForFinished(action == QStringLiteral("status") ? 5000 : 10000);
  const QString stdoutText = QString::fromLocal8Bit(process.readAllStandardOutput());
  const QString stderrText = QString::fromLocal8Bit(process.readAllStandardError());
  const int exitCode = started ? process.exitCode() : 127;

  CommandRunResult result;
  result.exitCode = started ? exitCode : 127;
  result.stdoutText = stdoutText.isEmpty()
    ? QStringLiteral("%1 %2 %3: exit=%4\n").arg(target, action, service).arg(result.exitCode)
    : stdoutText;
  result.stderrText = started ? stderrText : QStringLiteral("failed to start systemctl: %1\n").arg(process.errorString());
  return result;
#else
  Q_UNUSED(service);
  return makeStderrResult(QStringLiteral("service control is only supported on Linux/systemd"), 1);
#endif
}

bool CommandExecutor::verifySensorCollectionState(const QString& action, const QJsonObject& controlResponse, int settleMs, int statusWaitMs, QJsonObject* verificationOutput) {
  QJsonObject verification;
  const QJsonObject controlResult = controlResponse.value(QStringLiteral("result")).toObject();
  const QJsonArray controlTargets = controlResult.value(QStringLiteral("targets")).toArray();
  if (controlTargets.isEmpty()) {
    verification.insert(QStringLiteral("skipped"), true);
    verification.insert(QStringLiteral("reason"), QStringLiteral("no-targets"));
    if (verificationOutput) *verificationOutput = verification;
    return true;
  }

  const bool expectSamplingField = (action == QStringLiteral("start-sampling") || action == QStringLiteral("stop-sampling"));
  const bool expectedState = (action == QStringLiteral("start-sampling") || action == QStringLiteral("start-upload"));
  const QString knownField = expectSamplingField ? QStringLiteral("samplingKnown") : QStringLiteral("uploadingKnown");
  const QString stateField = expectSamplingField ? QStringLiteral("isSampling") : QStringLiteral("isUploading");
  QThread::msleep(static_cast<unsigned long>(settleMs));

  QJsonArray statusTargets;
  for (const QJsonValue& targetValue : controlTargets) {
    const QString ip = targetValue.toObject().value(QStringLiteral("ip")).toString().trimmed();
    if (!ip.isEmpty()) statusTargets.append(ip);
  }

  const BackendControlClient::RequestResult requestStatusResult = controlClient_.controlSensorCollection(QStringLiteral("request_status"), statusTargets, false);
  verification.insert(QStringLiteral("requestStatusResponse"), requestStatusResult.response);
  if (!requestStatusResult.ok) {
    verification.insert(QStringLiteral("error"), requestStatusResult.errorMessage);
    if (verificationOutput) *verificationOutput = verification;
    return false;
  }

  QThread::msleep(static_cast<unsigned long>(statusWaitMs));
  const BackendControlClient::RequestResult statusResult = controlClient_.getSensorCollectionStatus(false);
  verification.insert(QStringLiteral("statusResponse"), statusResult.response);
  if (!statusResult.ok) {
    verification.insert(QStringLiteral("error"), statusResult.errorMessage);
    if (verificationOutput) *verificationOutput = verification;
    return false;
  }

  const QJsonArray devices = statusResult.response.value(QStringLiteral("result")).toObject().value(QStringLiteral("devices")).toArray();
  QJsonArray checks;
  int matchedCount = 0;
  int passCount = 0;
  for (const QJsonValue& targetValue : controlTargets) {
    const QJsonObject targetObject = targetValue.toObject();
    const QString targetIp = targetObject.value(QStringLiteral("ip")).toString().trimmed();
    const QString targetUuid6 = targetObject.value(QStringLiteral("uuid6")).toString().trimmed();
    QJsonObject matchedDevice;
    for (const QJsonValue& deviceValue : devices) {
      const QJsonObject deviceObject = deviceValue.toObject();
      const QString deviceIp = deviceObject.value(QStringLiteral("ip")).toString().trimmed();
      const QString deviceUuid6 = deviceObject.value(QStringLiteral("uuid6")).toString().trimmed();
      if ((!targetIp.isEmpty() && targetIp == deviceIp) || (!targetUuid6.isEmpty() && targetUuid6 == deviceUuid6)) {
        matchedDevice = deviceObject;
        break;
      }
    }

    QJsonObject check;
    check.insert(QStringLiteral("ip"), targetIp);
    check.insert(QStringLiteral("uuid6"), targetUuid6);
    const bool matched = !matchedDevice.isEmpty();
    check.insert(QStringLiteral("matched"), matched);
    if (matched) ++matchedCount;
    if (matched) {
      const bool known = matchedDevice.value(knownField).toBool(false);
      const bool actualState = matchedDevice.value(stateField).toBool(false);
      const bool pass = known && actualState == expectedState;
      check.insert(QStringLiteral("known"), known);
      check.insert(QStringLiteral("actualState"), actualState);
      check.insert(QStringLiteral("expectedState"), expectedState);
      check.insert(QStringLiteral("pass"), pass);
      if (pass) ++passCount;
    } else {
      check.insert(QStringLiteral("pass"), false);
    }
    checks.append(check);
  }

  verification.insert(QStringLiteral("checks"), checks);
  verification.insert(QStringLiteral("matchedCount"), matchedCount);
  verification.insert(QStringLiteral("passCount"), passCount);
  verification.insert(QStringLiteral("targetCount"), controlTargets.size());
  const bool ok = (matchedCount == controlTargets.size()) && (passCount == controlTargets.size());
  if (verificationOutput) *verificationOutput = verification;
  return ok;
}

CommandExecutor::CommandRunResult CommandExecutor::runUwbBroadcastTimeCommand(const QStringList& args,
                                                                              int commandIndex,
                                                                              const QString& templateName,
                                                                              const QString& paramValue) {
  const QString normalizedTemplate = normalizeHeadlessAtTemplate(templateName);
  if (normalizedTemplate != QStringLiteral("AT+BROD") || paramValue.trimmed() != QStringLiteral("1")) {
    return CommandRunResult{};
  }

  const QJsonArray targets = parseHeadlessTargets(args, commandIndex + 1, {QStringLiteral("--delay-ms"), QStringLiteral("--param")});
  const BackendControlClient::RequestResult listResult = controlClient_.listDevices();
  if (!listResult.ok) {
    if (targets.isEmpty()) {
      QString hint = QStringLiteral("Online devices:\n  - unavailable");
      if (!listResult.errorMessage.isEmpty()) hint += QStringLiteral(" (%1)").arg(listResult.errorMessage);
      return makeStderrResult(QStringLiteral("Please choose a time-sync master.\nStandard format: AT+BROD 1 <master-ip-or-uuid6> [slave-ip-or-uuid6 ...]\n%1").arg(hint));
    }
    return formatJsonResult(QStringLiteral("uwb broadcast list"), listResult);
  }
  const QJsonArray onlineDevices = sensorDevicesFromListResponse(listResult.response);

  if (targets.isEmpty()) {
    return makeStderrResult(QStringLiteral("Please choose a time-sync master.\nStandard format: AT+BROD 1 <master-ip-or-uuid6> [slave-ip-or-uuid6 ...]\n%1")
      .arg(onlineDevicesHint(onlineDevices)));
  }

  if (onlineDevices.size() < 2) {
    return makeStderrResult(QStringLiteral("UWB broadcast requires at least 2 online devices: 1 master and 1 slave.\n%1")
      .arg(onlineDevicesHint(onlineDevices)));
  }

  const QString masterToken = targets.at(0).toString().trimmed();
  const QJsonObject masterDevice = findDeviceByTarget(onlineDevices, masterToken);
  if (masterDevice.isEmpty()) {
    return makeStderrResult(QStringLiteral("Time-sync master was not found: %1\nStandard format: AT+BROD 1 <master-ip-or-uuid6> [slave-ip-or-uuid6 ...]\n%2")
      .arg(masterToken, onlineDevicesHint(onlineDevices)));
  }

  const QString masterIp = masterDevice.value(QStringLiteral("ip")).toString().trimmed();
  const QString masterUuid6 = deviceUuid6FromObject(masterDevice);
  const QString masterDisplay = deviceLabelFromObject(masterDevice);
  if (masterIp.isEmpty()) {
    return makeStderrResult(QStringLiteral("Time-sync master has no usable IP: %1").arg(masterToken));
  }

  QJsonArray slaveDevices;
  if (targets.size() > 1) {
    for (int index = 1; index < targets.size(); ++index) {
      const QString slaveToken = targets.at(index).toString().trimmed();
      if (slaveToken.isEmpty()) continue;
      const QJsonObject slaveDevice = findDeviceByTarget(onlineDevices, slaveToken);
      if (slaveDevice.isEmpty()) {
        return makeStderrResult(QStringLiteral("Slave device was not found: %1\n%2").arg(slaveToken, onlineDevicesHint(onlineDevices)));
      }
      const QString slaveIp = slaveDevice.value(QStringLiteral("ip")).toString().trimmed();
      if (slaveIp == masterIp) continue;
      slaveDevices.append(slaveDevice);
    }
  } else {
    for (const QJsonValue& value : onlineDevices) {
      const QJsonObject device = value.toObject();
      if (device.value(QStringLiteral("ip")).toString().trimmed() == masterIp) continue;
      slaveDevices.append(device);
    }
  }

  if (slaveDevices.isEmpty()) {
    return makeStderrResult(QStringLiteral("No slave devices were selected. Use: AT+BROD 1 <master-ip-or-uuid6> [slave-ip-or-uuid6 ...]\n%1")
      .arg(onlineDevicesHint(onlineDevices)));
  }

  QJsonObject detail;
  detail.insert(QStringLiteral("command"), QStringLiteral("uwb broadcast time"));
  detail.insert(QStringLiteral("masterIp"), masterIp);
  if (!masterUuid6.isEmpty()) detail.insert(QStringLiteral("masterUuid6"), masterUuid6);
  QJsonArray slaveRows;

  QStringList summaryLines;
  summaryLines.append(QStringLiteral("uwb broadcast: master %1").arg(masterDisplay));

  BackendControlClient::RequestResult stopResult = controlClient_.sendSensorAtCommand(QStringLiteral("AT+DATA"), QStringLiteral("0"), QJsonArray(), true, 5);
  detail.insert(QStringLiteral("stopSampling"), stopResult.response);
  if (!stopResult.ok) return formatJsonResult(QStringLiteral("uwb broadcast stop-sampling"), stopResult);
  summaryLines.append(QStringLiteral("  - broadcast AT+DATA 0 stop sampling ok"));
  QThread::msleep(300);

  BackendControlClient::RequestResult masterModeResult = controlClient_.sendRaw(QStringLiteral("sensors"), masterIp, buildUwbControlPayloadBase64(2, 0));
  detail.insert(QStringLiteral("masterMode"), masterModeResult.response);
  if (!masterModeResult.ok) return formatJsonResult(QStringLiteral("uwb broadcast master"), masterModeResult);
  summaryLines.append(QStringLiteral("  - sent UWB command 2 time-sync master to %1").arg(masterDisplay));
  QThread::msleep(1000);

  int slaveSuccess = 0;
  for (const QJsonValue& slaveValue : slaveDevices) {
    const QJsonObject slaveDevice = slaveValue.toObject();
    const QString slaveIp = slaveDevice.value(QStringLiteral("ip")).toString().trimmed();
    const QString slaveDisplay = deviceLabelFromObject(slaveDevice);
    BackendControlClient::RequestResult slaveResult = controlClient_.sendRaw(QStringLiteral("sensors"), slaveIp, buildUwbControlPayloadBase64(3, 0));
    QJsonObject row;
    row.insert(QStringLiteral("ip"), slaveIp);
    row.insert(QStringLiteral("label"), slaveDisplay);
    row.insert(QStringLiteral("ok"), slaveResult.ok);
    row.insert(QStringLiteral("response"), slaveResult.response);
    if (!slaveResult.errorMessage.isEmpty()) row.insert(QStringLiteral("error"), slaveResult.errorMessage);
    slaveRows.append(row);
    if (slaveResult.ok) ++slaveSuccess;
    summaryLines.append(QStringLiteral("  - slave %1: %2").arg(slaveDisplay, slaveResult.ok ? QStringLiteral("ok") : QStringLiteral("failed")));
  }
  detail.insert(QStringLiteral("slaves"), slaveRows);
  QThread::msleep(500);

  QJsonArray masterTargets;
  masterTargets.append(masterIp);
  BackendControlClient::RequestResult firstTimeResult = controlClient_.sendSensorAtCommand(QStringLiteral("AT+BROD"), QStringLiteral("1"), masterTargets, false, 5);
  detail.insert(QStringLiteral("firstBroadcastTime"), firstTimeResult.response);
  summaryLines.append(QStringLiteral("  - first AT+BROD 1 to master: %1").arg(firstTimeResult.ok ? QStringLiteral("ok") : QStringLiteral("failed")));
  QThread::msleep(1000);

  BackendControlClient::RequestResult fallbackTimeResult = controlClient_.sendSensorAtCommand(QStringLiteral("AT+BROD"), QStringLiteral("1"), masterTargets, false, 5);
  detail.insert(QStringLiteral("fallbackBroadcastTime"), fallbackTimeResult.response);
  summaryLines.append(QStringLiteral("  - fallback AT+BROD 1 to master: %1").arg(fallbackTimeResult.ok ? QStringLiteral("ok") : QStringLiteral("failed")));

  detail.insert(QStringLiteral("ok"), firstTimeResult.ok || fallbackTimeResult.ok);
  detail.insert(QStringLiteral("slaveSuccess"), slaveSuccess);
  detail.insert(QStringLiteral("slaveCount"), slaveDevices.size());

  CommandRunResult result;
  result.exitCode = (slaveSuccess > 0 && (firstTimeResult.ok || fallbackTimeResult.ok)) ? 0 : 1;
  result.stdoutText = summaryLines.join(QStringLiteral("\n")) + QStringLiteral("\n");
  result.detail = detail;
  return result;
}

CommandExecutor::CommandRunResult CommandExecutor::runOtaCommand(const QStringList& args) {
  if (args.isEmpty()) {
    return makeStderrResult(QStringLiteral("usage: otasend <firmware.bin> <slot 1-5> [--flash] | ota flash <slot 1-5>"));
  }
  const QString action = args.first().trimmed().toLower();
  if (action == QStringLiteral("send") || action == QStringLiteral("start")) return runOtaSendCommand(args.mid(1));
  if (action == QStringLiteral("flash") || action == QStringLiteral("burn")) return runOtaFlashCommand(args.mid(1));
  return makeStderrResult(QStringLiteral("unsupported ota command; usage: otasend <firmware.bin> <slot 1-5> [--flash] | ota flash <slot 1-5>"));
}

CommandExecutor::CommandRunResult CommandExecutor::runOtaSendCommand(const QStringList& args) {
  if (args.size() < 2) {
    return makeStderrResult(QStringLiteral("usage: otasend <firmware.bin> <slot 1-5> [--flash] [--packet-size N] [--wait-ms N]"));
  }

  QString error;
  QStringList firmwareMatches;
  const QString firmwarePath = resolveFirmwareFilePath(args.at(0), runtimeConfig_, &error, &firmwareMatches);
  if (firmwarePath.isEmpty()) {
    CommandRunResult result = makeStderrResult(error);
    if (firmwareMatches.size() > 1) {
      QJsonArray candidates;
      for (const QString& match : firmwareMatches) candidates.append(match);
      QJsonArray originalArgs;
      for (const QString& arg : args) originalArgs.append(arg);
      result.detail.insert(QStringLiteral("otaFirmwareSelectionRequired"), true);
      result.detail.insert(QStringLiteral("otaFirmwareCandidates"), candidates);
      result.detail.insert(QStringLiteral("otaOriginalArgs"), originalArgs);
    }
    return result;
  }

  bool slotOk = false;
  const int slot = parseOtaSlotToken(args.at(1), &slotOk);
  if (!slotOk) return makeStderrResult(QStringLiteral("invalid OTA slot: %1; expected 1-5").arg(args.at(1)));

  QFile firmwareFile(firmwarePath);
  if (!firmwareFile.open(QIODevice::ReadOnly)) {
    return makeStderrResult(QStringLiteral("failed to open firmware file: %1").arg(firmwarePath), 1);
  }
  const QByteArray firmwareBytes = firmwareFile.readAll();
  if (firmwareBytes.isEmpty()) {
    return makeStderrResult(QStringLiteral("firmware file is empty: %1").arg(firmwarePath), 1);
  }

  const int packetSize = parseIntOption(args, QStringLiteral("--packet-size"), 5 * 1024, 256, 64 * 1024);
  const int waitMs = parseIntOption(args, QStringLiteral("--wait-ms"), 10 * 60 * 1000, 1000, 60 * 60 * 1000);
  const bool autoFlash = args.contains(QStringLiteral("--flash")) || args.contains(QStringLiteral("--yes")) || args.contains(QStringLiteral("-y"));
  const QString firmwareBase64 = QString::fromLatin1(firmwareBytes.toBase64());

  BackendControlClient::RequestResult startResult = controlClient_.startOtaBroadcast(firmwareBase64, packetSize, slot, 2, 15, 30000);
  if (!startResult.ok) return formatJsonResult(QStringLiteral("ota send"), startResult);

  BackendControlClient::RequestResult waitResult = controlClient_.waitForOtaUploadComplete(startResult.response, waitMs);

  QJsonObject detail;
  detail.insert(QStringLiteral("command"), QStringLiteral("ota send"));
  detail.insert(QStringLiteral("firmware"), firmwarePath);
  detail.insert(QStringLiteral("firmwareBytes"), static_cast<qint64>(firmwareBytes.size()));
  detail.insert(QStringLiteral("packetSize"), packetSize);
  detail.insert(QStringLiteral("slot"), slot);
  detail.insert(QStringLiteral("startResponse"), startResult.response);
  detail.insert(QStringLiteral("waitResponse"), waitResult.response);
  detail.insert(QStringLiteral("otaFlashPrompt"), waitResult.ok && !autoFlash);
  detail.insert(QStringLiteral("otaFlashSlot"), slot);
  detail.insert(QStringLiteral("ok"), waitResult.ok);

  QStringList lines;
  const QJsonObject startSummary = startResult.response.value(QStringLiteral("result")).toObject();
  lines.append(QStringLiteral("ota send started: %1 bytes from %2").arg(firmwareBytes.size()).arg(firmwarePath));
  lines.append(QStringLiteral("  - slot: %1").arg(slot));
  lines.append(QStringLiteral("  - packet size: %1").arg(packetSize));
  lines.append(QStringLiteral("  - targets: success %1 / %2, failed %3")
                 .arg(startSummary.value(QStringLiteral("count_success")).toInt())
                 .arg(startSummary.value(QStringLiteral("count_total")).toInt())
                 .arg(startSummary.value(QStringLiteral("count_failed")).toInt()));

  if (waitResult.ok) {
    const QJsonObject waitSummary = waitResult.response.value(QStringLiteral("result")).toObject();
    lines.append(QStringLiteral("ota upload complete: %1 / %2")
                   .arg(waitSummary.value(QStringLiteral("count_complete")).toInt())
                   .arg(waitSummary.value(QStringLiteral("count_total")).toInt()));
  } else {
    const QJsonObject waitSummary = waitResult.response.value(QStringLiteral("result")).toObject();
    lines.append(QStringLiteral("ota upload wait failed: %1 / %2 complete")
                   .arg(waitSummary.value(QStringLiteral("count_complete")).toInt())
                   .arg(waitSummary.value(QStringLiteral("count_total")).toInt()));
  }

  if (waitResult.ok && autoFlash) {
    BackendControlClient::RequestResult flashResult = controlClient_.flashOtaBroadcast(slot, 2, 15, 10000);
    detail.insert(QStringLiteral("flashResponse"), flashResult.response);
    detail.insert(QStringLiteral("ok"), flashResult.ok);
    const QJsonObject flashSummary = flashResult.response.value(QStringLiteral("result")).toObject();
    lines.append(QStringLiteral("ota flash broadcast: success %1 / %2, failed %3")
                   .arg(flashSummary.value(QStringLiteral("count_success")).toInt())
                   .arg(flashSummary.value(QStringLiteral("count_total")).toInt())
                   .arg(flashSummary.value(QStringLiteral("count_failed")).toInt()));
    CommandRunResult result;
    result.exitCode = flashResult.ok ? 0 : 1;
    result.stdoutText = lines.join(QStringLiteral("\n")) + QStringLiteral("\n");
    result.stderrText = flashResult.ok ? QString() : flashResult.errorMessage + QStringLiteral("\n");
    result.detail = detail;
    return result;
  }

  if (waitResult.ok) {
    lines.append(QStringLiteral("Flash firmware now? Type yes to run: ota flash %1").arg(slot));
  }

  CommandRunResult result;
  result.exitCode = waitResult.ok ? 0 : 1;
  result.stdoutText = lines.join(QStringLiteral("\n")) + QStringLiteral("\n");
  if (!waitResult.ok) result.stderrText = waitResult.errorMessage + QStringLiteral("\n");
  result.detail = detail;
  return result;
}

CommandExecutor::CommandRunResult CommandExecutor::runOtaFlashCommand(const QStringList& args) {
  if (args.isEmpty()) {
    return makeStderrResult(QStringLiteral("usage: ota flash <slot 1-5>"));
  }
  bool slotOk = false;
  const int slot = parseOtaSlotToken(args.first(), &slotOk);
  if (!slotOk) return makeStderrResult(QStringLiteral("invalid OTA slot: %1; expected 1-5").arg(args.first()));

  BackendControlClient::RequestResult flashResult = controlClient_.flashOtaBroadcast(slot, 2, 15, 10000);
  CommandRunResult result = formatJsonResult(QStringLiteral("ota flash"), flashResult);
  QJsonObject detail = result.detail;
  detail.insert(QStringLiteral("otaFlashSlot"), slot);
  result.detail = detail;
  return result;
}

CommandExecutor::CommandRunResult CommandExecutor::runBackendCommand(const QStringList& args) {
  if (args.size() == 1
      && (args.first() == QStringLiteral("start")
          || args.first() == QStringLiteral("stop")
          || args.first() == QStringLiteral("restart"))) {
    return runServiceCommand(QStringLiteral("backend"), args);
  }
  if (args.size() >= 2 && args.first() == QStringLiteral("service")) {
    return runServiceCommand(QStringLiteral("backend"), args.mid(1));
  }
  if (args.size() == 1 && args.first() == QStringLiteral("ping")) return formatJsonResult(QStringLiteral("backend ping"), controlClient_.ping());
  if (args.size() == 1 && args.first() == QStringLiteral("status")) return formatJsonResult(QStringLiteral("backend status"), controlClient_.statusSnapshot(true));
  if (args.size() == 1 && args.first() == QStringLiteral("save-data")) return formatJsonResult(QStringLiteral("backend save-data"), controlClient_.saveData());
  if (args.size() == 1 && args.first() == QStringLiteral("udp")) return formatJsonResult(QStringLiteral("backend udp"), controlClient_.udpBroadcast());
  if (args.size() == 1 && args.first() == QStringLiteral("finish-sd")) return formatJsonResult(QStringLiteral("backend finish-sd"), controlClient_.finishSdUploadAll());
  if (!args.isEmpty() && args.first() == QStringLiteral("options")) {
    QJsonObject options;
    const QStringList boolOptions{
      QStringLiteral("auto_ntp"),
      QStringLiteral("auto_sta_status_poll")
    };
    const QStringList intOptions{
      QStringLiteral("ntp_delay_ms"),
      QStringLiteral("ka_idle"),
      QStringLiteral("ka_interval"),
      QStringLiteral("ka_probes"),
      QStringLiteral("rcv_timeout_ms"),
      QStringLiteral("aggr_drop_ms")
    };

    for (int index = 1; index < args.size(); ++index) {
      QString key = args.at(index).trimmed();
      if (key.startsWith(QStringLiteral("--"))) key = key.mid(2);
      if (key.isEmpty()) continue;
      if (index + 1 >= args.size()) return makeStderrResult(QStringLiteral("missing value for backend option: %1").arg(key));
      const QString value = args.at(++index).trimmed();
      if (boolOptions.contains(key)) {
        bool ok = false;
        const bool enabled = optionEnabledValue(value, &ok);
        if (!ok) return makeStderrResult(QStringLiteral("invalid boolean value for %1").arg(key));
        options.insert(key, enabled ? QStringLiteral("true") : QStringLiteral("false"));
      } else if (intOptions.contains(key)) {
        bool ok = false;
        const int parsed = value.toInt(&ok);
        if (!ok) return makeStderrResult(QStringLiteral("invalid integer value for %1").arg(key));
        options.insert(key, QString::number(parsed));
      } else {
        return makeStderrResult(QStringLiteral("unsupported backend option: %1").arg(key));
      }
    }
    if (options.isEmpty()) {
      return makeStderrResult(QStringLiteral("missing backend options; example: backend options auto_ntp true ntp_delay_ms 300"));
    }
    return formatJsonResult(QStringLiteral("backend options"), controlClient_.setOptions(options));
  }
  if (!args.isEmpty() && args.first() == QStringLiteral("logs")) return runBackendLogsCommand(args.mid(1));
  if (args.size() >= 2 && args.first() == QStringLiteral("uuid")) {
    const bool applyToAll = args.contains(QStringLiteral("--all"));
    const QJsonArray targets = parseHeadlessTargets(args, 1);
    return formatJsonResult(QStringLiteral("backend uuid"), controlClient_.sendSensorAtCommand(QStringLiteral("AT+UUID"), QStringLiteral("0"), targets, applyToAll, 5));
  }
  if (args.size() >= 2 && args.first() == QStringLiteral("at")) {
    const HeadlessAtCliCommand command = parseHeadlessAtCommand(args, 1);
    const bool applyToAll = args.contains(QStringLiteral("--all"));
    const int delayMs = parseIntOption(args, QStringLiteral("--delay-ms"), 5, 0, 10000);
    const QJsonArray targets = parseHeadlessTargets(args, 2, {QStringLiteral("--delay-ms"), QStringLiteral("--param")});
    if (!command.valid) {
      static const char kBackendAtCommandError[] = "missing AT command argument\n";
      return makeStderrResult(QString::fromLatin1(kBackendAtCommandError).trimmed());
    }
    if (!command.templateName.isEmpty()) {
      const QString normalizedTemplate = normalizeHeadlessAtTemplate(command.templateName);
      if (normalizedTemplate == QStringLiteral("AT+BAT") && command.paramValue.trimmed() == QStringLiteral("0")) {
        QStringList batteryArgs{QStringLiteral("battery")};
        if (applyToAll || targets.isEmpty()) batteryArgs << QStringLiteral("--all");
        for (const QJsonValue& target : targets) batteryArgs << target.toString();
        return runDevicesBatteryCommand(batteryArgs);
      }
      const int timeoutMs = normalizedTemplate == QStringLiteral("AT+SLPC") ? kSlpcBackendTimeoutMs : 3000;
      return formatJsonResult(QStringLiteral("backend at"), controlClient_.sendSensorAtCommand(command.templateName, command.paramValue, targets, applyToAll, delayMs, timeoutMs));
    }
    return formatJsonResult(QStringLiteral("backend at"), controlClient_.sendSensorAtCommand(command.command, targets, applyToAll, delayMs));
  }
  return makeStderrResult(QStringLiteral("unsupported backend subcommand"));
}

CommandExecutor::CommandRunResult CommandExecutor::runDevicesCommand(const QStringList& args) {
  if (args.size() == 1 && args.first() == QStringLiteral("list")) return formatJsonResult(QStringLiteral("devices list"), controlClient_.listDevices());
  if (!args.isEmpty() && args.first() == QStringLiteral("battery")) {
    return runDevicesBatteryCommand(args);
  }
  if (!args.isEmpty() && args.first() == QStringLiteral("status")) return formatJsonResult(QStringLiteral("devices status"), controlClient_.getSensorCollectionStatus(args.contains(QStringLiteral("--refresh"))));
  if (!args.isEmpty() && args.first() == QStringLiteral("raw")) {
    if (args.size() < 2) return makeStderrResult(QStringLiteral("usage: devices raw send <target> --hex HEX | devices raw broadcast --hex HEX"));
    const QString action = args.at(1).trimmed().toLower();
    const QString channel = optionValue(args, QStringLiteral("--channel"), QStringLiteral("sensors"));
    if (action == QStringLiteral("send")) {
      if (args.size() < 3) return makeStderrResult(QStringLiteral("usage: devices raw send <target> --hex HEX"));
      bool ok = false;
      QString error;
      const QString payload = normalizeRawPayloadBase64(args, 3, &ok, &error);
      if (!ok) return makeStderrResult(error);
      return formatJsonResult(QStringLiteral("devices raw send"), controlClient_.sendRaw(channel, args.at(2), payload));
    }
    if (action == QStringLiteral("broadcast")) {
      bool ok = false;
      QString error;
      const QString payload = normalizeRawPayloadBase64(args, 2, &ok, &error);
      if (!ok) return makeStderrResult(error);
      const int delayMs = parseIntOption(args, QStringLiteral("--delay-ms"), 5, 0, 10000);
      const int retryAttempts = parseIntOption(args, QStringLiteral("--retry-attempts"), 2, 0, 10);
      const int retryDelayMs = parseIntOption(args, QStringLiteral("--retry-delay-ms"), 10, 0, 10000);
      return formatJsonResult(QStringLiteral("devices raw broadcast"), controlClient_.broadcastRaw(channel, payload, delayMs, retryAttempts, retryDelayMs));
    }
    return makeStderrResult(QStringLiteral("unsupported devices raw action"));
  }
  if (args.size() >= 2 && args.first() == QStringLiteral("at")) {
    const HeadlessAtCliCommand command = parseHeadlessAtCommand(args, 1);
    const bool applyToAll = args.contains(QStringLiteral("--all"));
    const int delayMs = parseIntOption(args, QStringLiteral("--delay-ms"), 5, 0, 10000);
    const QJsonArray targets = parseHeadlessTargets(args, 2, {QStringLiteral("--delay-ms"), QStringLiteral("--param")});
    if (!command.valid) {
      static const char kDevicesAtCommandError[] = "missing AT command argument\n";
      return makeStderrResult(QString::fromLatin1(kDevicesAtCommandError).trimmed());
    }
    if (!command.templateName.isEmpty()) {
      const QString normalizedTemplate = normalizeHeadlessAtTemplate(command.templateName);
      if (normalizedTemplate == QStringLiteral("AT+BROD") && command.paramValue.trimmed() == QStringLiteral("1")) {
        return runUwbBroadcastTimeCommand(args, 1, command.templateName, command.paramValue);
      }
      if (normalizedTemplate == QStringLiteral("AT+BAT") && command.paramValue.trimmed() == QStringLiteral("0")) {
        QStringList batteryArgs{QStringLiteral("battery")};
        if (applyToAll || targets.isEmpty()) batteryArgs << QStringLiteral("--all");
        for (const QJsonValue& target : targets) batteryArgs << target.toString();
        return runDevicesBatteryCommand(batteryArgs);
      }
      const int timeoutMs = normalizedTemplate == QStringLiteral("AT+SLPC") ? kSlpcBackendTimeoutMs : 3000;
      return formatJsonResult(QStringLiteral("devices at"), controlClient_.sendSensorAtCommand(command.templateName, command.paramValue, targets, applyToAll, delayMs, timeoutMs));
    }
    return formatJsonResult(QStringLiteral("devices at"), controlClient_.sendSensorAtCommand(command.command, targets, applyToAll, delayMs));
  }
  if (args.size() >= 2 && args.first() == QStringLiteral("trigger")) {
    const QString normalizedMode = normalizeHeadlessTriggerMode(args.at(1));
    if (normalizedMode.isEmpty()) {
      static const char kDevicesTriggerModeError[] = "invalid trigger mode; expected digital / analog / off\n";
      return makeStderrResult(QString::fromLatin1(kDevicesTriggerModeError).trimmed());
    }
    quint32 triggerValue = 0;
    int targetStartIndex = 2;
    if (normalizedMode != QStringLiteral("off")) {
      if (args.size() < 3) {
        static const char kDevicesTriggerValueError[] = "missing trigger value; digital expects 0-1000, analog expects 0-255\n";
        return makeStderrResult(QString::fromLatin1(kDevicesTriggerValueError).trimmed());
      }
      bool ok = false;
      const uint parsedValue = args.at(2).trimmed().toUInt(&ok, 10);
      if (!ok) {
        static const char kDevicesTriggerValueError[] = "trigger value must be a decimal integer\n";
        return makeStderrResult(QString::fromLatin1(kDevicesTriggerValueError).trimmed());
      }
      triggerValue = static_cast<quint32>(parsedValue);
      targetStartIndex = 3;
    }
    const bool applyToAll = args.contains(QStringLiteral("--all"));
    const int delayMs = parseIntOption(args, QStringLiteral("--delay-ms"), 5, 0, 10000);
    return formatJsonResult(QStringLiteral("devices trigger"), controlClient_.setSensorTriggerMode(normalizedMode, triggerValue, parseHeadlessTargets(args, targetStartIndex, {QStringLiteral("--delay-ms")}), applyToAll, delayMs));
  }
  if (args.size() >= 2 && args.first() == QStringLiteral("uuid")) {
    const QString subcommand = args.at(1).trimmed().toLower();
    if (subcommand == QStringLiteral("request")) {
      const bool applyToAll = args.contains(QStringLiteral("--all"));
      return formatJsonResult(QStringLiteral("devices uuid request"), controlClient_.sendSensorAtCommand(QStringLiteral("AT+UUID"), QStringLiteral("0"), parseHeadlessTargets(args, 2), applyToAll, 5));
    }
    if (subcommand == QStringLiteral("set") && args.size() >= 3) {
      const QString uuidValue = args.at(2).trimmed();
      const bool applyToAll = args.contains(QStringLiteral("--all"));
      const int delayMs = parseIntOption(args, QStringLiteral("--delay-ms"), 5, 0, 10000);
      return formatJsonResult(QStringLiteral("devices uuid set"), controlClient_.setSensorUuid(uuidValue, parseHeadlessTargets(args, 3, {QStringLiteral("--delay-ms")}), applyToAll, delayMs));
    }
    if (subcommand == QStringLiteral("batch") && args.size() >= 3) {
      const HeadlessUuidSeed seed = parseHeadlessUuidSeed(args.at(2));
      if (!seed.valid) {
        static const char kDevicesUuidBatchSeedError[] = "invalid UUID seed; expected legacy 6-hex format or a value like dss-2606-1220-p-000001\n";
        return makeStderrResult(QString::fromLatin1(kDevicesUuidBatchSeedError).trimmed());
      }
      const int delayMs = parseIntOption(args, QStringLiteral("--delay-ms"), 5, 0, 10000);
      QJsonArray targets = parseHeadlessTargets(args, 3, {QStringLiteral("--delay-ms")});
      if (args.contains(QStringLiteral("--all")) && targets.isEmpty()) {
        const BackendControlClient::RequestResult listResult = controlClient_.listDevices();
        if (!listResult.ok) return formatJsonResult(QStringLiteral("devices uuid batch targets"), listResult);
        const QJsonArray devices = listResult.response.value(QStringLiteral("result")).toObject().value(QStringLiteral("devices")).toArray();
        for (const QJsonValue& deviceValue : devices) {
          const QJsonObject deviceObject = deviceValue.toObject();
          if (deviceObject.value(QStringLiteral("kind")).toString() != QStringLiteral("sensor")) continue;
          const QString ip = deviceObject.value(QStringLiteral("ip")).toString().trimmed();
          if (!ip.isEmpty()) targets.append(ip);
        }
      }
      if (targets.isEmpty()) {
        static const char kDevicesUuidBatchTargetError[] = "missing batch UUID targets; provide IP/UUID values or use --all\n";
        return makeStderrResult(QString::fromLatin1(kDevicesUuidBatchTargetError).trimmed());
      }
      QJsonArray assignments;
      for (int index = 0; index < targets.size(); ++index) {
        bool ok = false;
        const QString nextUuid = incrementHeadlessUuid(seed, index, &ok);
        if (!ok || nextUuid.isEmpty()) {
          static const char kDevicesUuidBatchRangeError[] = "batch UUID increment exceeded the allowed range\n";
          return makeStderrResult(QString::fromLatin1(kDevicesUuidBatchRangeError).trimmed());
        }
        QJsonObject item;
        item.insert(QStringLiteral("target"), targets.at(index).toString());
        item.insert(QStringLiteral("uuid"), nextUuid);
        assignments.append(item);
      }
      return formatJsonResult(QStringLiteral("devices uuid batch"), controlClient_.setSensorUuidBatch(assignments, delayMs));
    }
  }
  if (args.size() >= 2 && args.first() == QStringLiteral("collect")) {
    const QString action = args.at(1).trimmed();
    QString mappedAction;
    if (action == QStringLiteral("start-sampling")) mappedAction = QStringLiteral("start_sampling");
    else if (action == QStringLiteral("stop-sampling")) mappedAction = QStringLiteral("stop_sampling");
    else if (action == QStringLiteral("start-upload")) mappedAction = QStringLiteral("start_realtime_upload");
    else if (action == QStringLiteral("stop-upload")) mappedAction = QStringLiteral("stop_realtime_upload");
    else if (action == QStringLiteral("request-status")) mappedAction = QStringLiteral("request_status");
    if (!mappedAction.isEmpty()) return runSensorCollectionCommand(action, mappedAction, args);
  }
  return makeStderrResult(QStringLiteral("unsupported devices subcommand"));
}

CommandExecutor::CommandRunResult CommandExecutor::runDevicesBatteryCommand(const QStringList& args) {
  const bool applyToAll = args.contains(QStringLiteral("--all"));
  const QJsonArray targets = parseHeadlessTargets(args, 1);
  const BackendControlClient::RequestResult controlResult = controlClient_.querySensorBattery(targets, applyToAll);
  if (!controlResult.ok) return formatJsonResult(QStringLiteral("devices battery"), controlResult);

  QThread::msleep(700);
  const BackendControlClient::RequestResult statusResult = controlClient_.getSensorCollectionStatus(false);
  if (!statusResult.ok) return formatJsonResult(QStringLiteral("devices battery"), controlResult);

  const QString summary = summarizeBatteryStatus(statusResult.response, targets, applyToAll);
  return makeStdoutResult(summary);
}

CommandExecutor::CommandRunResult CommandExecutor::runBackendLogsCommand(const QStringList& args) const {
  int lineCount = 40;
  if (!args.isEmpty()) {
    bool ok = false;
    const int parsed = args.first().trimmed().toInt(&ok);
    if (ok) lineCount = qBound(1, parsed, 400);
  }

  QString errorMessage;
  const QString output = readBackendLogTail(resolveBackendLogDir(runtimeConfig_), lineCount, &errorMessage);
  if (output.isEmpty()) {
    return makeStderrResult(errorMessage.isEmpty() ? QStringLiteral("failed to read backend logs") : errorMessage, 1);
  }

  return makeStdoutResult(output);
}

CommandExecutor::CommandRunResult CommandExecutor::formatJsonObject(const QJsonObject& output, bool ok) const {
  CommandRunResult result;
  result.exitCode = ok ? 0 : 1;
  result.stdoutText = summarizeCliOutputObject(output) + QStringLiteral("\n");
  result.detail = output;
  return result;
}

CommandExecutor::CommandRunResult CommandExecutor::formatJsonResult(const QString& commandName, const BackendControlClient::RequestResult& result) const {
  QJsonObject output;
  output.insert(QStringLiteral("command"), commandName);
  output.insert(QStringLiteral("endpoint"), QJsonObject{{QStringLiteral("host"), runtimeConfig_.controlEndpoint.host}, {QStringLiteral("port"), runtimeConfig_.controlEndpoint.port}});
  output.insert(QStringLiteral("ok"), result.ok);
  if (!result.response.isEmpty()) output.insert(QStringLiteral("response"), result.response);
  if (!result.errorMessage.trimmed().isEmpty()) output.insert(QStringLiteral("error"), result.errorMessage.trimmed());
  return formatJsonObject(output, result.ok);
}
