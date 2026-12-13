#pragma once

#include <QObject>
#include <QJsonObject>

class AgentToolHost;

class AgentToolExecutor : public QObject {
  Q_OBJECT
public:
  explicit AgentToolExecutor(AgentToolHost* host, QObject* parent = nullptr);

  QJsonObject execute(const QString& toolName, const QJsonObject& arguments);

private:
  AgentToolHost* host_ = nullptr;
};