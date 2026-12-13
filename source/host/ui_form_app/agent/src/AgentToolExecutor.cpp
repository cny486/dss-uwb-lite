#include "AgentToolExecutor.h"

#include "AgentToolHost.h"

AgentToolExecutor::AgentToolExecutor(AgentToolHost* host, QObject* parent)
  : QObject(parent),
    host_(host) {}

QJsonObject AgentToolExecutor::execute(const QString& toolName, const QJsonObject& arguments) {
  if (!host_) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("AgentToolHost 不可用")}};
  }

  if (toolName == QStringLiteral("get_online_devices")) {
    return host_->agentGetOnlineDevices(arguments.value(QStringLiteral("refreshFirst")).toBool(false));
  }
  if (toolName == QStringLiteral("resolve_ui_workflow")) {
    return host_->agentResolveUiWorkflow(arguments);
  }
  if (toolName == QStringLiteral("inspect_ui_action")) {
    return host_->agentInspectUiAction(arguments);
  }
  if (toolName == QStringLiteral("execute_ui_action")) {
    return host_->agentExecuteUiAction(arguments);
  }
  if (toolName == QStringLiteral("send_at_template")) {
    return host_->agentSendAtTemplate(arguments);
  }
  if (toolName == QStringLiteral("run_sensor_collection_cycle_test")) {
    return host_->agentRunSensorCollectionCycleTest(arguments);
  }
  if (toolName == QStringLiteral("get_sensor_collection_status")) {
    return host_->agentGetSensorCollectionStatus(arguments.value(QStringLiteral("refreshFirst")).toBool(false));
  }
  if (toolName == QStringLiteral("control_sensor_collection")) {
    return host_->agentControlSensorCollection(arguments);
  }
  if (toolName == QStringLiteral("query_sensor_battery")) {
    return host_->agentQuerySensorBattery(arguments);
  }
  if (toolName == QStringLiteral("get_known_base_stations")) {
    return host_->agentGetKnownBaseStationsTool();
  }
  if (toolName == QStringLiteral("get_recent_logs")) {
    return host_->agentGetRecentLogs(arguments.value(QStringLiteral("maxLines")).toInt(40));
  }
  if (toolName == QStringLiteral("start_auto_uwb_measure")) {
    return host_->agentStartAutoUwbMeasure(arguments);
  }
  if (toolName == QStringLiteral("get_auto_uwb_session_state")) {
    return host_->agentGetAutoUwbSessionState();
  }
  if (toolName == QStringLiteral("start_auto_uwb_measure_preview")) {
    return host_->agentPreviewAutoUwbMeasure(arguments);
  }

  return QJsonObject{
    {QStringLiteral("ok"), false},
    {QStringLiteral("error"), QStringLiteral("未知工具：%1").arg(toolName)}
  };
}