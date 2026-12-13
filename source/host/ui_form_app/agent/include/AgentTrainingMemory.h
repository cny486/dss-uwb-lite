#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

class AgentTrainingMemory {
public:
  AgentTrainingMemory();

  void recordRewrite(const QString& userText, const QString& workflowQuery, const QString& reasoning);
  void recordToolOutcome(const QString& userText,
                         const QString& toolName,
                         const QJsonObject& arguments,
                         const QString& summary,
                         bool ok);

  QString suggestWorkflowQuery(const QString& userText) const;
  QString buildPromptMemoryBlock() const;

private:
  QString storagePath() const;
  QString portableStoragePath() const;
  void load();
  void save() const;
  void appendEntry(const QJsonObject& entry);
  QJsonArray loadEntriesFromPath(const QString& path) const;
  void mergeEntries(const QJsonArray& incomingEntries);
  QString entryIdentity(const QJsonObject& entry) const;
  QString normalizeText(QString text) const;
  int overlapScore(const QString& left, const QString& right) const;

  QJsonArray entries_;
};