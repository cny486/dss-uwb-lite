#pragma once

#include <QUrl>

class QString;

struct RuntimeConfigEndpoint {
  QString host;
  int port = 0;
};

struct RuntimeConfig {
  QString configPath;
  QString logDir;
  QString backendEnvFile;
  bool autoStartAgent = false;
  bool autoStartCommandServer = false;
  bool autoStartBackendSupervisor = false;

  RuntimeConfigEndpoint controlEndpoint;
  RuntimeConfigEndpoint sensorsEndpoint;
  RuntimeConfigEndpoint uwbEndpoint;
  RuntimeConfigEndpoint cloudEndpoint;
  bool cloudAutoConnect = false;
  QString cloudBoardId;
  QString cloudBoardToken;

  QString serialDevice;
  int serialBaudRate = 115200;
  bool serialCliEnabled = false;

  QUrl agentEndpoint;
  QString agentModel;
  QUrl localAgentEndpoint;
  QString localAgentModel;

  static RuntimeConfig defaults();
  static bool loadFromFile(const QString& filePath, RuntimeConfig* outConfig, QString* errorMessage);

  QString summary() const;
};
