#include "ShellCommand.h"

#include <QSet>
#include <QRegularExpression>

#include <cstdio>

namespace {

struct ShortcutSpec {
  QStringList aliases;
  QStringList expanded;
};

const ShortcutSpec kShortcutSpecs[] = {
  {{QStringLiteral("ping")}, {QStringLiteral("backend"), QStringLiteral("ping")}},
  {{QStringLiteral("status"), QStringLiteral("st")}, {QStringLiteral("backend"), QStringLiteral("status")}},
  {{QStringLiteral("save")}, {QStringLiteral("backend"), QStringLiteral("save-data")}},
  {{QStringLiteral("finishsd"), QStringLiteral("fsd")}, {QStringLiteral("backend"), QStringLiteral("finish-sd")}},
  {{QStringLiteral("udp")}, {QStringLiteral("backend"), QStringLiteral("udp")}},
  {{QStringLiteral("logs")}, {QStringLiteral("backend"), QStringLiteral("logs")}},
  {{QStringLiteral("list"), QStringLiteral("ls")}, {QStringLiteral("devices"), QStringLiteral("list")}},
  {{QStringLiteral("dev")}, {QStringLiteral("devices"), QStringLiteral("status")}},
  {{QStringLiteral("refresh")}, {QStringLiteral("devices"), QStringLiteral("collect"), QStringLiteral("request-status"), QStringLiteral("--all")}},
  {{QStringLiteral("start")}, {QStringLiteral("devices"), QStringLiteral("collect"), QStringLiteral("start-sampling"), QStringLiteral("--all")}},
  {{QStringLiteral("stop")}, {QStringLiteral("devices"), QStringLiteral("collect"), QStringLiteral("stop-sampling"), QStringLiteral("--all")}},
  {{QStringLiteral("up")}, {QStringLiteral("devices"), QStringLiteral("collect"), QStringLiteral("start-upload"), QStringLiteral("--all")}},
  {{QStringLiteral("down")}, {QStringLiteral("devices"), QStringLiteral("collect"), QStringLiteral("stop-upload"), QStringLiteral("--all")}},
};

const QSet<QString> kStructuredAtCommands = {
  QStringLiteral("avg"),
  QStringLiteral("brod"),
  QStringLiteral("wifi"),
  QStringLiteral("tcp"),
  QStringLiteral("data"),
  QStringLiteral("cfg"),
  QStringLiteral("file"),
  QStringLiteral("uuid"),
  QStringLiteral("gain"),
  QStringLiteral("slep"),
  QStringLiteral("sta"),
  QStringLiteral("rec"),
  QStringLiteral("rst"),
  QStringLiteral("bat"),
  QStringLiteral("ntp"),
  QStringLiteral("pps"),
  QStringLiteral("uwb"),
  QStringLiteral("led")
};

QStringList splitShellLine(const QString& line) {
  return line.trimmed().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
}

QString normalizeShellToken(QString token) {
  return token.trimmed().toLower();
}

QString upperAtCommand(const QString& name) {
  return QStringLiteral("AT+") + name.trimmed().toUpper();
}

bool hasAlias(const QStringList& aliases, const QString& token) {
  for (const QString& alias : aliases) {
    if (alias == token) return true;
  }
  return false;
}

QStringList expandAtShortcut(const QStringList& tokens) {
  const QStringList argsBase{QStringLiteral("devices"), QStringLiteral("at"), tokens.at(0).toUpper(), QStringLiteral("--param"), QStringLiteral("0")};
  QStringList args = argsBase;
  if (tokens.size() == 1 || normalizeShellToken(tokens.at(1)) == QStringLiteral("all")) {
    args << QStringLiteral("--all");
  } else {
    args << tokens.mid(1);
  }
  return args;
}

bool looksLikeAtParamToken(const QString& token) {
  static const QRegularExpression kDecimalRe(QStringLiteral("^[0-9]+$"));
  static const QRegularExpression kHexRe(QStringLiteral("^0x[0-9a-fA-F]+$"));
  const QString normalized = token.trimmed();
  return kDecimalRe.match(normalized).hasMatch() || kHexRe.match(normalized).hasMatch();
}

bool looksLikeAtTemplateToken(const QString& token) {
  static const QRegularExpression kAtTemplateRe(QStringLiteral("^AT\\+[A-Za-z]{1,4}$"), QRegularExpression::CaseInsensitiveOption);
  return kAtTemplateRe.match(token.trimmed()).hasMatch();
}

QStringList normalizeAtLikeTokens(const QStringList& tokens) {
  if (tokens.isEmpty()) return tokens;

  static const QRegularExpression kAtTemplateWithOptionalParamRe(QStringLiteral("^at\\+([a-z]{1,4}?)([0-9])?$"), QRegularExpression::CaseInsensitiveOption);
  static const QRegularExpression kNameWithSingleDigitParamRe(QStringLiteral("^([a-z]{1,4}?)([0-9])$"), QRegularExpression::CaseInsensitiveOption);
  static const QRegularExpression kPlusNameWithOptionalParamRe(QStringLiteral("^\\+([a-z]{1,4}?)([0-9])?$"), QRegularExpression::CaseInsensitiveOption);
  static const QRegularExpression kNameOnlyRe(QStringLiteral("^([a-z]{1,4})$"), QRegularExpression::CaseInsensitiveOption);

  auto appendNormalizedAt = [](const QString& name, const QString& param, const QStringList& rest) {
    QStringList normalized{upperAtCommand(name)};
    if (!param.isEmpty()) normalized << param;
    normalized << rest;
    return normalized;
  };

  const QString firstRaw = tokens.first().trimmed();
  const QString first = normalizeShellToken(firstRaw);

  QRegularExpressionMatch match = kAtTemplateWithOptionalParamRe.match(firstRaw);
  if (match.hasMatch()) {
    const QString name = match.captured(1).toLower();
    if (kStructuredAtCommands.contains(name)) {
      return appendNormalizedAt(name, match.captured(2), tokens.mid(1));
    }
  }

  match = kNameWithSingleDigitParamRe.match(firstRaw);
  if (match.hasMatch()) {
    const QString name = match.captured(1).toLower();
    if (kStructuredAtCommands.contains(name)) {
      return appendNormalizedAt(name, match.captured(2), tokens.mid(1));
    }
  }

  if (first == QStringLiteral("at+") && tokens.size() >= 2) {
    match = kNameWithSingleDigitParamRe.match(tokens.at(1).trimmed());
    if (match.hasMatch() && kStructuredAtCommands.contains(match.captured(1).toLower())) {
      return appendNormalizedAt(match.captured(1), match.captured(2), tokens.mid(2));
    }
    match = kNameOnlyRe.match(tokens.at(1).trimmed());
    if (match.hasMatch() && kStructuredAtCommands.contains(match.captured(1).toLower())) {
      return appendNormalizedAt(match.captured(1), QString(), tokens.mid(2));
    }
  }

  if (first == QStringLiteral("at") && tokens.size() >= 2) {
    if (tokens.at(1).trimmed() == QStringLiteral("+") && tokens.size() >= 3) {
      match = kNameWithSingleDigitParamRe.match(tokens.at(2).trimmed());
      if (match.hasMatch() && kStructuredAtCommands.contains(match.captured(1).toLower())) {
        return appendNormalizedAt(match.captured(1), match.captured(2), tokens.mid(3));
      }
      match = kNameOnlyRe.match(tokens.at(2).trimmed());
      if (match.hasMatch() && kStructuredAtCommands.contains(match.captured(1).toLower())) {
        return appendNormalizedAt(match.captured(1), QString(), tokens.mid(3));
      }
    }
    match = kPlusNameWithOptionalParamRe.match(tokens.at(1).trimmed());
    if (match.hasMatch() && kStructuredAtCommands.contains(match.captured(1).toLower())) {
      return appendNormalizedAt(match.captured(1), match.captured(2), tokens.mid(2));
    }
  }

  return tokens;
}

QStringList expandStructuredAtCommand(const QStringList& tokens) {
  const QString command = tokens.at(0).trimmed().toUpper().startsWith(QStringLiteral("AT+"))
    ? tokens.at(0).trimmed().toUpper()
    : QStringLiteral("AT+") + tokens.at(0).trimmed().toUpper();

  QString paramValue = QStringLiteral("0");
  int targetStartIndex = 1;
  if (tokens.size() >= 2) {
    const QString second = tokens.at(1).trimmed();
    const QString secondNormalized = normalizeShellToken(second);
    if (secondNormalized == QStringLiteral("all")) {
      targetStartIndex = 2;
    } else if (looksLikeAtParamToken(second)) {
      paramValue = second;
      targetStartIndex = 2;
    }
  }

  QStringList args{QStringLiteral("devices"), QStringLiteral("at"), command, QStringLiteral("--param"), paramValue};
  if (tokens.size() <= targetStartIndex) {
    args << QStringLiteral("--all");
    return args;
  }

  const QString nextNormalized = normalizeShellToken(tokens.at(targetStartIndex));
  if (tokens.size() == targetStartIndex + 1 && nextNormalized == QStringLiteral("all")) {
    args << QStringLiteral("--all");
    return args;
  }

  args << tokens.mid(targetStartIndex);
  return args;
}

ShellCommandResolution resolveNormalMode(const QStringList& tokens, ShellCommand::Mode* mode) {
  ShellCommandResolution result;
  const QString first = normalizeShellToken(tokens.first());

  if (first == QStringLiteral("quit") || first == QStringLiteral("exit")) {
    result.shouldExit = true;
    return result;
  }

  if (first == QStringLiteral("test")) {
    if (mode) *mode = ShellCommand::Mode::Test;
    result.localOutput = ShellCommand::testModeHelpText();
    return result;
  }

  if (first == QStringLiteral("help") || first == QStringLiteral("?")) {
    if (tokens.size() >= 2 && normalizeShellToken(tokens.at(1)) == QStringLiteral("at")) {
      result.localOutput = ShellCommand::atCommandHelpText();
    } else {
      result.localOutput = ShellCommand::shellHelpText();
    }
    return result;
  }

  if (first == QStringLiteral("backend") || first == QStringLiteral("devices") || first == QStringLiteral("headless") || first == QStringLiteral("service")) {
    result.args = tokens;
    return result;
  }

  if (first == QStringLiteral("otasend")) {
    result.args = QStringList{QStringLiteral("ota"), QStringLiteral("send")};
    result.args << tokens.mid(1);
    return result;
  }

  if (first == QStringLiteral("otaflash") || first == QStringLiteral("otaburn")) {
    result.args = QStringList{QStringLiteral("ota"), QStringLiteral("flash")};
    result.args << tokens.mid(1);
    return result;
  }

  if (first == QStringLiteral("ota")) {
    result.args = tokens;
    return result;
  }

  for (const ShortcutSpec& spec : kShortcutSpecs) {
    if (hasAlias(spec.aliases, first)) {
      result.args = spec.expanded;
      return result;
    }
  }

  if (first == QStringLiteral("bat") || first == QStringLiteral("battery")) {
    result.args = QStringList{QStringLiteral("devices"), QStringLiteral("battery")};
    if (tokens.size() == 1 || normalizeShellToken(tokens.at(1)) == QStringLiteral("all")) {
      result.args << QStringLiteral("--all");
    } else {
      result.args << tokens.mid(1);
    }
    return result;
  }

  if (kStructuredAtCommands.contains(first) || looksLikeAtTemplateToken(tokens.first())) {
    result.args = expandStructuredAtCommand(tokens);
    return result;
  }

  result.args = tokens;
  return result;
}

ShellCommandResolution resolveTestMode(const QStringList& tokens, ShellCommand::Mode* mode) {
  ShellCommandResolution result;
  const QString first = normalizeShellToken(tokens.first());

  if (first == QStringLiteral("q") || first == QStringLiteral("back") || first == QStringLiteral("normal")) {
    if (mode) *mode = ShellCommand::Mode::Normal;
    result.localOutput = QStringLiteral("Left test mode. Back to normal mode.");
    return result;
  }
  if (first == QStringLiteral("help") || first == QStringLiteral("?") || first == QStringLiteral("menu")) {
    result.localOutput = ShellCommand::testModeHelpText();
    return result;
  }
  if (first == QStringLiteral("1")) {
    result.localOutput = QStringLiteral("[test mode] 1 -> ping");
    result.args = QStringList{QStringLiteral("backend"), QStringLiteral("ping")};
    return result;
  }
  if (first == QStringLiteral("2")) {
    result.localOutput = QStringLiteral("[test mode] 2 -> status");
    result.args = QStringList{QStringLiteral("backend"), QStringLiteral("status")};
    return result;
  }
  if (first == QStringLiteral("3")) {
    result.localOutput = QStringLiteral("[test mode] 3 -> led all");
    result.args = QStringList{QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("LED"), QStringLiteral("--param"), QStringLiteral("0"), QStringLiteral("--all")};
    return result;
  }

  result.localOutput = QStringLiteral("Test mode only supports 1/2/3. Type help to show the menu, or q to return to normal mode.");
  return result;
}

bool expectArgs(const QString& name, const ShellCommandResolution& resolution, const QStringList& expectedArgs) {
  if (resolution.args == expectedArgs) return true;
  std::fprintf(stderr, "shell self-test failed: %s\n", name.toLocal8Bit().constData());
  return false;
}

bool expectTextContains(const QString& name, const QString& text, const QString& expectedToken) {
  if (text.contains(expectedToken)) return true;
  std::fprintf(stderr, "shell self-test failed: %s\n", name.toLocal8Bit().constData());
  return false;
}

}

ShellCommandResolution ShellCommand::resolve(const QString& line, Mode* mode) {
  ShellCommandResolution result;
  const QStringList tokens = normalizeAtLikeTokens(splitShellLine(line));
  if (tokens.isEmpty()) return result;

  const Mode effectiveMode = mode ? *mode : Mode::Normal;
  return effectiveMode == Mode::Test ? resolveTestMode(tokens, mode) : resolveNormalMode(tokens, mode);
}

QString ShellCommand::shellPrompt(Mode mode) {
  if (mode == Mode::Test) {
    return QStringLiteral("test(1=ping 2=status 3=led q=back)> ");
  }
  return QStringLiteral("headless> ");
}

QString ShellCommand::shellHelpText() {
  return QStringLiteral(
    "Short commands: ping, status, udp, list, dev, BAT, UUID 0, UWB 1, LED 0, start, stop, up, down, refresh, finishsd, test, quit\n"
    "OTA commands: otasend dss.bin 1 / otasend dss.bin 1 --flash / otaflash 1\n"
    "AT short form: NAME VALUE defaults to broadcast, for example: LED 0 / UWB 2 / BROD 7 / DATA 1 / CFG 0\n"
    "Generic AT form: AT+NAME VALUE also works, for example: AT+SLPC 0 / AT+SLEP 0 / AT+BROD 8 / AT+PPS 17\n"
    "UWB broadcast flow: AT+BROD 1 <master-ip-or-uuid6> [slave-ip-or-uuid6 ...]\n"
    "Long commands are still accepted directly, for example: backend status / devices at AT+LED --param 0 --all / devices battery A1B2C3\n"
    "Service commands: headless status|restart|stop|start / backend start|stop|restart / backend service status / service backend status\n"
    "Advanced backend commands: backend options auto_ntp true ntp_delay_ms 300 / backend finish-sd\n"
    "Raw command examples: devices raw send 192.168.137.77 --hex 41542B00000000000000000000000000454154 / devices raw broadcast --hex HEX\n"
    "Type help at to open the AT command submenu with exact headless control commands\n"
    "Type test to enter test mode. The prompt will show: 1=ping, 2=status, 3=flash LED on all devices\n"
    "Startup example: ./headless_app --config ./linux/split-headless.ini --with-backend");
}

QString ShellCommand::atCommandHelpText() {
  return QStringLiteral(
    "AT command submenu\n"
    "Format\n"
    "  - Broadcast to all devices: NAME VALUE\n"
    "  - Send to one device:      NAME VALUE DEVICE_IP_OR_UUID\n"
    "  - Default value 0:         NAME all  or  NAME DEVICE_IP_OR_UUID\n"
    "\n"
    "Exact command mappings\n"
    "  - AVG 0       : Request average value\n"
    "  - BROD 0      : UWB broadcast the previous command\n"
    "  - WIFI 0      : Disconnect Wi-Fi\n"
    "  - TCP 0       : Close TCP\n"
    "  - DATA 0      : Stop sampling\n"
    "  - DATA 1      : Start sampling\n"
    "  - DATA 2      : Stop real-time upload\n"
    "  - DATA 3      : Start real-time upload\n"
    "  - DATA 4      : Write sampled data to SD card\n"
    "  - DATA 5      : Stop writing sampled data to SD card\n"
    "  - CFG 0       : Request device config\n"
    "  - CFG 1       : Save device config to SD card\n"
    "  - CFG 2       : Load device config from SD card\n"
    "  - FILE 0      : Delete SD card data files\n"
    "  - FILE 0x1FFF : Upload SD card data files\n"
    "  - UUID 0      : Get device UUID\n"
    "  - GAIN 5      : Read current secondary gain\n"
    "  - SLPC <uint64>: Persistent sleep config; low32=RTC wake seconds, high32=auto-sleep countdown (0 or >=60)\n"
    "  - SLEP <uint64>: Compatibility command for the current run only\n"
    "  - STA 3       : Request STS3 status packet (168 bytes; STA 0 remains legacy-compatible)\n"
    "  - REC 0       : Stop data recording\n"
    "  - REC 1       : Start data recording\n"
    "  - RST 0       : Reboot device\n"
    "  - RST 1       : Restore factory settings\n"
    "  - BAT 0       : Upload battery voltage\n"
    "  - NTP 0       : Run NTP time sync\n"
    "  - PPS 0       : Enter timing mode on host or relay\n"
    "  - PPS 1       : Upload current timing status\n"
    "  - PPS 2       : Exit timing mode on host or relay\n"
    "  - PPS 3       : Upload time offset\n"
    "  - PPS 4       : Allow PPS again\n"
    "  - PPS 5       : Exit slave mode on slave or relay\n"
    "  - PPS 6       : Enter slave mode on slave or relay\n"
    "  - PPS 7       : Clear relay flag\n"
    "  - PPS 8       : Mark current device as relay\n"
    "  - PPS 9       : Upload locally computed CPU drift time\n"
    "  - PPS 10      : Exit infrared NTP mode\n"
    "  - PPS 11      : Enter infrared NTP mode as host\n"
    "  - PPS 12      : Enter infrared NTP mode as slave\n"
    "  - PPS 13      : Start computing and updating CPU drift\n"
    "  - PPS 14      : Stop computing and updating CPU drift\n"
    "  - PPS 15      : Upload current GPS-host status\n"
    "  - PPS 16      : Set current device as host\n"
    "  - PPS 17      : Clear host role on current device\n"
    "  - UWB 0       : Send timing packet\n"
    "  - UWB 1       : Start single-sided ranging\n"
    "  - UWB 2       : Start double-sided ranging\n"
    "  - LED 0       : Flash LED\n"
    "  - BROD 1      : UWB broadcast 1 (broadcast time)\n"
    "  - BROD 2      : UWB broadcast 2\n"
    "  - BROD 3      : UWB broadcast 3 (delete SD card data)\n"
    "  - BROD 4      : UWB broadcast 4 (start sampling)\n"
    "  - BROD 5      : UWB broadcast 5 (switch gain)\n"
    "  - BROD 6      : UWB broadcast 6\n"
    "  - BROD 7      : UWB broadcast 7 (enable Wi-Fi)\n"
    "  - BROD 8      : UWB broadcast 8 (disable Wi-Fi)\n"
    "  - BROD 9      : UWB broadcast 9 (restart TCP)\n"
    "  - BROD 10     : UWB broadcast 10 (disable TCP)\n"
    "\n"
    "Tip\n"
    "  - Replace all with a device IP or UUID suffix when you want to target one device.\n"
    "  - UWB broadcast time flow: AT+BROD 1 <master-ip-or-uuid6> [slave-ip-or-uuid6 ...]. If slaves are omitted, all other online devices are used.\n"
    "  - Long form is still supported: devices at AT+NAME --param VALUE --all");
}

QString ShellCommand::testModeHelpText() {
  return QStringLiteral(
    "Entered test mode\n"
    "1 = ping backend\n"
    "2 = show backend status\n"
    "3 = flash LED on all devices\n"
    "help = show this menu again\n"
    "q = leave test mode");
}

int ShellCommand::runSelfTest() {
  Mode mode = Mode::Normal;

  if (!expectArgs(QStringLiteral("ping shortcut"), resolve(QStringLiteral("ping"), &mode), {QStringLiteral("backend"), QStringLiteral("ping")})) return 1;
  if (!expectArgs(QStringLiteral("battery all shortcut"), resolve(QStringLiteral("bat all"), &mode), {QStringLiteral("devices"), QStringLiteral("battery"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("finish sd shortcut"), resolve(QStringLiteral("finishsd"), &mode), {QStringLiteral("backend"), QStringLiteral("finish-sd")})) return 1;
  if (!expectArgs(QStringLiteral("ota send shortcut"), resolve(QStringLiteral("otasend dss.bin 1"), &mode), {QStringLiteral("ota"), QStringLiteral("send"), QStringLiteral("dss.bin"), QStringLiteral("1")})) return 1;
  if (!expectArgs(QStringLiteral("ota send uppercase shortcut"), resolve(QStringLiteral("OTASEND dss.bin 1 --flash"), &mode), {QStringLiteral("ota"), QStringLiteral("send"), QStringLiteral("dss.bin"), QStringLiteral("1"), QStringLiteral("--flash")})) return 1;
  if (!expectArgs(QStringLiteral("ota flash shortcut"), resolve(QStringLiteral("otaflash 1"), &mode), {QStringLiteral("ota"), QStringLiteral("flash"), QStringLiteral("1")})) return 1;
  if (!expectArgs(QStringLiteral("led value shortcut"), resolve(QStringLiteral("LED 0"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+LED"), QStringLiteral("--param"), QStringLiteral("0"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("uwb value shortcut"), resolve(QStringLiteral("UWB 2"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+UWB"), QStringLiteral("--param"), QStringLiteral("2"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("brod enable wifi shortcut"), resolve(QStringLiteral("BROD 7"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+BROD"), QStringLiteral("--param"), QStringLiteral("7"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("brod disable tcp shortcut"), resolve(QStringLiteral("BROD 10"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+BROD"), QStringLiteral("--param"), QStringLiteral("10"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("data value shortcut"), resolve(QStringLiteral("DATA 1"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+DATA"), QStringLiteral("--param"), QStringLiteral("1"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("joined data param shortcut"), resolve(QStringLiteral("data1"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+DATA"), QStringLiteral("--param"), QStringLiteral("1"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("joined battery param shortcut"), resolve(QStringLiteral("bat0"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+BAT"), QStringLiteral("--param"), QStringLiteral("0"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("generic at slpc shortcut"), resolve(QStringLiteral("AT+SLPC 0"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+SLPC"), QStringLiteral("--param"), QStringLiteral("0"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("generic at slep shortcut"), resolve(QStringLiteral("AT+SLEP 0"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+SLEP"), QStringLiteral("--param"), QStringLiteral("0"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("lowercase at shortcut"), resolve(QStringLiteral("at+brod 1 000002"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+BROD"), QStringLiteral("--param"), QStringLiteral("1"), QStringLiteral("000002")})) return 1;
  if (!expectArgs(QStringLiteral("spaced at plus shortcut"), resolve(QStringLiteral("AT+ brod 1 000002"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+BROD"), QStringLiteral("--param"), QStringLiteral("1"), QStringLiteral("000002")})) return 1;
  if (!expectArgs(QStringLiteral("joined brod param shortcut"), resolve(QStringLiteral("brod1 000002"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+BROD"), QStringLiteral("--param"), QStringLiteral("1"), QStringLiteral("000002")})) return 1;
  if (!expectArgs(QStringLiteral("joined at brod param shortcut"), resolve(QStringLiteral("at+brod1 000002"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+BROD"), QStringLiteral("--param"), QStringLiteral("1"), QStringLiteral("000002")})) return 1;
  if (!expectArgs(QStringLiteral("generic at brod shortcut"), resolve(QStringLiteral("AT+BROD 8"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+BROD"), QStringLiteral("--param"), QStringLiteral("8"), QStringLiteral("--all")})) return 1;
  if (!expectArgs(QStringLiteral("uwb broadcast flow shortcut"), resolve(QStringLiteral("AT+BROD 1 000002 000003"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+BROD"), QStringLiteral("--param"), QStringLiteral("1"), QStringLiteral("000002"), QStringLiteral("000003")})) return 1;
  if (!expectArgs(QStringLiteral("generic at target shortcut"), resolve(QStringLiteral("AT+SLEP 1 dev01"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+SLEP"), QStringLiteral("--param"), QStringLiteral("1"), QStringLiteral("dev01")})) return 1;
  if (!expectArgs(QStringLiteral("led target shortcut"), resolve(QStringLiteral("led dev01"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("AT+LED"), QStringLiteral("--param"), QStringLiteral("0"), QStringLiteral("dev01")})) return 1;

  const ShellCommandResolution testEnter = resolve(QStringLiteral("test"), &mode);
  if (mode != Mode::Test) {
    std::fprintf(stderr, "shell self-test failed: enter test mode\n");
    return 1;
  }
  if (!expectTextContains(QStringLiteral("test mode help"), testEnter.localOutput, QStringLiteral("1 = ping backend"))) return 1;
  if (!expectArgs(QStringLiteral("test mode 1"), resolve(QStringLiteral("1"), &mode), {QStringLiteral("backend"), QStringLiteral("ping")})) return 1;
  if (!expectArgs(QStringLiteral("test mode 3"), resolve(QStringLiteral("3"), &mode), {QStringLiteral("devices"), QStringLiteral("at"), QStringLiteral("LED"), QStringLiteral("--param"), QStringLiteral("0"), QStringLiteral("--all")})) return 1;

  const ShellCommandResolution back = resolve(QStringLiteral("q"), &mode);
  if (mode != Mode::Normal) {
    std::fprintf(stderr, "shell self-test failed: exit test mode\n");
    return 1;
  }
  if (!expectTextContains(QStringLiteral("exit test mode text"), back.localOutput, QStringLiteral("Left test mode"))) return 1;

  std::puts("shell self-test passed");
  return 0;
}
