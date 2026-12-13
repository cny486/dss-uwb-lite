#include "RuntimeConfig.h"

#include <QFileInfo>
#include <QSettings>
#include <QString>

namespace {

RuntimeConfigEndpoint readEndpoint(QSettings& settings,
                                   const QString& group,
                                   const RuntimeConfigEndpoint& defaults) {
  RuntimeConfigEndpoint endpoint = defaults;
  settings.beginGroup(group);
  endpoint.host = settings.value(QStringLiteral("host"), defaults.host).toString().trimmed();
  endpoint.port = settings.value(QStringLiteral("port"), defaults.port).toInt();
  settings.endGroup();
  return endpoint;
}

}

RuntimeConfig RuntimeConfig::defaults() {
  RuntimeConfig config;
  config.logDir = QStringLiteral("logs/headless");
  config.backendEnvFile = QStringLiteral("./split-headless.env");
  config.controlEndpoint = {QStringLiteral("0.0.0.0"), 54320};
  config.sensorsEndpoint = {QStringLiteral("0.0.0.0"), 54321};
  config.uwbEndpoint = {QStringLiteral("0.0.0.0"), 54322};
  config.cloudEndpoint = {QStringLiteral("127.0.0.1"), 55420};
  config.cloudBoardId = QStringLiteral("h618-dev");
  config.serialDevice = QStringLiteral("/dev/ttyS3");
  config.serialBaudRate = 115200;
  config.serialCliEnabled = false;
  config.agentEndpoint = QUrl(QStringLiteral("http://127.0.0.1:11434/v1/chat/completions"));
  config.agentModel = QStringLiteral("qwen2.5-coder:7b");
  config.localAgentEndpoint = QUrl(QStringLiteral("http://127.0.0.1:11434/v1/chat/completions"));
  config.localAgentModel = QStringLiteral("qwen2.5-coder:7b");
  return config;
}

bool RuntimeConfig::loadFromFile(const QString& filePath,
                                 RuntimeConfig* outConfig,
                                 QString* errorMessage) {
  if (!outConfig) {
    if (errorMessage) *errorMessage = QStringLiteral("RuntimeConfig output object is null");
    return false;
  }

  QFileInfo fileInfo(filePath);
  if (!fileInfo.exists() || !fileInfo.isFile()) {
    if (errorMessage) *errorMessage = QStringLiteral("config file does not exist");
    return false;
  }

  RuntimeConfig config = defaults();
  config.configPath = fileInfo.absoluteFilePath();

  QSettings settings(config.configPath, QSettings::IniFormat);

  settings.beginGroup(QStringLiteral("runtime"));
  config.logDir = settings.value(QStringLiteral("log_dir"), config.logDir).toString().trimmed();
  config.backendEnvFile = settings.value(QStringLiteral("backend_env_file"), config.backendEnvFile).toString().trimmed();
  config.autoStartAgent = settings.value(QStringLiteral("auto_start_agent"), config.autoStartAgent).toBool();
  config.autoStartCommandServer = settings.value(QStringLiteral("auto_start_command_server"), config.autoStartCommandServer).toBool();
  config.autoStartBackendSupervisor = settings.value(QStringLiteral("auto_start_backend_supervisor"), config.autoStartBackendSupervisor).toBool();
  settings.endGroup();

  config.controlEndpoint = readEndpoint(settings, QStringLiteral("backend_control"), config.controlEndpoint);
  config.sensorsEndpoint = readEndpoint(settings, QStringLiteral("backend_sensors"), config.sensorsEndpoint);
  config.uwbEndpoint = readEndpoint(settings, QStringLiteral("backend_uwb"), config.uwbEndpoint);

  settings.beginGroup(QStringLiteral("cloud"));
  config.cloudAutoConnect = settings.value(QStringLiteral("auto_connect"), config.cloudAutoConnect).toBool();
  config.cloudBoardId = settings.value(QStringLiteral("board_id"), config.cloudBoardId).toString().trimmed();
  config.cloudBoardToken = settings.value(QStringLiteral("board_token"), config.cloudBoardToken).toString().trimmed();
  settings.endGroup();
  config.cloudEndpoint = readEndpoint(settings, QStringLiteral("cloud"), config.cloudEndpoint);

  settings.beginGroup(QStringLiteral("serial"));
  config.serialDevice = settings.value(QStringLiteral("device"), config.serialDevice).toString().trimmed();
  config.serialBaudRate = settings.value(QStringLiteral("baud_rate"), config.serialBaudRate).toInt();
  config.serialCliEnabled = settings.value(QStringLiteral("cli_enabled"), config.serialCliEnabled).toBool();
  settings.endGroup();

  settings.beginGroup(QStringLiteral("agent"));
  config.agentEndpoint = QUrl(settings.value(QStringLiteral("endpoint"), config.agentEndpoint.toString()).toString().trimmed());
  config.agentModel = settings.value(QStringLiteral("model"), config.agentModel).toString().trimmed();
  config.localAgentEndpoint = QUrl(settings.value(QStringLiteral("local_endpoint"), config.localAgentEndpoint.toString()).toString().trimmed());
  config.localAgentModel = settings.value(QStringLiteral("local_model"), config.localAgentModel).toString().trimmed();
  settings.endGroup();

  if (config.logDir.isEmpty()) {
    config.logDir = defaults().logDir;
  }
  if (config.controlEndpoint.host.isEmpty()) {
    config.controlEndpoint.host = defaults().controlEndpoint.host;
  }
  if (config.sensorsEndpoint.host.isEmpty()) {
    config.sensorsEndpoint.host = defaults().sensorsEndpoint.host;
  }
  if (config.uwbEndpoint.host.isEmpty()) {
    config.uwbEndpoint.host = defaults().uwbEndpoint.host;
  }
  if (config.controlEndpoint.port <= 0) {
    config.controlEndpoint.port = defaults().controlEndpoint.port;
  }
  if (config.sensorsEndpoint.port <= 0) {
    config.sensorsEndpoint.port = defaults().sensorsEndpoint.port;
  }
  if (config.uwbEndpoint.port <= 0) {
    config.uwbEndpoint.port = defaults().uwbEndpoint.port;
  }
  if (config.cloudEndpoint.host.isEmpty()) {
    config.cloudEndpoint.host = defaults().cloudEndpoint.host;
  }
  if (config.cloudEndpoint.port <= 0) {
    config.cloudEndpoint.port = defaults().cloudEndpoint.port;
  }
  if (config.serialBaudRate <= 0) {
    config.serialBaudRate = defaults().serialBaudRate;
  }

  *outConfig = config;
  if (errorMessage) errorMessage->clear();
  return true;
}

QString RuntimeConfig::summary() const {
  return QStringLiteral("config=%1 control=%2:%3 sensors=%4:%5 uwb=%6:%7 cloud=%8:%9 cloudAuto=%10 serial=%11@%12 serialCli=%13 logDir=%14 autoAgent=%15 autoCommandServer=%16")
    .arg(configPath,
         controlEndpoint.host)
    .arg(controlEndpoint.port)
    .arg(sensorsEndpoint.host)
    .arg(sensorsEndpoint.port)
    .arg(uwbEndpoint.host)
    .arg(uwbEndpoint.port)
    .arg(cloudEndpoint.host)
    .arg(cloudEndpoint.port)
    .arg(cloudAutoConnect ? QStringLiteral("true") : QStringLiteral("false"))
    .arg(serialDevice)
    .arg(serialBaudRate)
    .arg(serialCliEnabled ? QStringLiteral("true") : QStringLiteral("false"))
    .arg(logDir,
         autoStartAgent ? QStringLiteral("true") : QStringLiteral("false"),
         autoStartCommandServer ? QStringLiteral("true") : QStringLiteral("false"));
}
