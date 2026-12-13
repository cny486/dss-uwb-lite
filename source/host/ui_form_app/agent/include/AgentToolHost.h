#pragma once

#include <QJsonObject>

class QString;

class AgentToolHost {
public:
  virtual ~AgentToolHost() = default;

  virtual QJsonObject agentGetOnlineDevices(bool refreshFirst = false) = 0;
  virtual QJsonObject agentResolveUiWorkflow(const QJsonObject& args) const = 0;
  virtual QJsonObject agentInspectUiAction(const QJsonObject& args) const = 0;
  virtual QJsonObject agentExecuteUiAction(const QJsonObject& args) = 0;
  virtual QJsonObject agentSendAtTemplate(const QJsonObject& args) = 0;
  virtual QJsonObject agentRunSensorCollectionCycleTest(const QJsonObject& args) = 0;
  virtual QJsonObject agentGetSensorCollectionStatus(bool refreshFirst = false) const = 0;
  virtual QJsonObject agentControlSensorCollection(const QJsonObject& args) = 0;
  virtual QJsonObject agentQuerySensorBattery(const QJsonObject& args) = 0;
  virtual QJsonObject agentGetKnownBaseStationsTool() const = 0;
  virtual QJsonObject agentGetRecentLogs(int maxLines = 40) const = 0;
  virtual QJsonObject agentPreviewAutoUwbMeasure(const QJsonObject& args) const = 0;
  virtual QJsonObject agentStartAutoUwbMeasure(const QJsonObject& args) = 0;
  virtual QJsonObject agentGetAutoUwbSessionState() const = 0;
};