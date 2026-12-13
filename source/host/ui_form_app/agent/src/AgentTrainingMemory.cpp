#include "AgentTrainingMemory.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QJsonValue>
#include <QRegularExpression>
#include <QStringList>

namespace {

constexpr int kMaxTrainingEntries = 240;

bool looksLikeQuestionOrMetaPrompt(QString normalizedText) {
  normalizedText = normalizedText.trimmed();
  if (normalizedText.isEmpty()) return false;
  return normalizedText.contains(QStringLiteral("回答我的问题"))
    || normalizedText.contains(QStringLiteral("你怎么不回答"))
    || normalizedText.contains(QStringLiteral("为什么不回答"))
    || normalizedText.contains(QStringLiteral("怎么不回复"))
    || normalizedText.contains(QStringLiteral("为什么不回复"))
    || normalizedText.contains(QStringLiteral("能不能"))
    || normalizedText.contains(QStringLiteral("可不可以"))
    || normalizedText.contains(QStringLiteral("可以不可以"))
    || normalizedText.contains(QStringLiteral("是否可以"))
    || normalizedText.contains(QStringLiteral("能否"))
    || normalizedText.contains(QChar(0x5417))
    || normalizedText.contains(QChar(0x4e48));
}

bool looksLikeTrainingConversationPrompt(QString normalizedText) {
  normalizedText = normalizedText.trimmed();
  if (normalizedText.isEmpty()) return false;
  return normalizedText.contains(QStringLiteral("记住这次对话"))
    || normalizedText.contains(QStringLiteral("记住这次聊天"))
    || normalizedText.contains(QStringLiteral("训练你"))
    || normalizedText.contains(QStringLiteral("训练一下"))
    || normalizedText.contains(QStringLiteral("我要训练你"))
    || normalizedText.contains(QStringLiteral("下次不要再识别成"))
    || normalizedText.contains(QStringLiteral("不要再识别成"))
    || normalizedText.contains(QStringLiteral("这次识别错了"))
    || normalizedText.contains(QStringLiteral("我是在纠正你"))
    || normalizedText.contains(QStringLiteral("我是在训练你"))
    || normalizedText.contains(QStringLiteral("正常对话"))
    || normalizedText.contains(QStringLiteral("不是在下指令"))
    || normalizedText.contains(QStringLiteral("不是指令"));
}

}

AgentTrainingMemory::AgentTrainingMemory() {
  load();
}

void AgentTrainingMemory::recordRewrite(const QString& userText, const QString& workflowQuery, const QString& reasoning) {
  if (userText.trimmed().isEmpty() || workflowQuery.trimmed().isEmpty()) return;

  appendEntry(QJsonObject{
    {QStringLiteral("type"), QStringLiteral("rewrite")},
    {QStringLiteral("time"), QDateTime::currentDateTime().toString(Qt::ISODate)},
    {QStringLiteral("userText"), userText.trimmed()},
    {QStringLiteral("normalizedUserText"), normalizeText(userText)},
    {QStringLiteral("workflowQuery"), workflowQuery.trimmed()},
    {QStringLiteral("reasoning"), reasoning.trimmed()}
  });
}

void AgentTrainingMemory::recordToolOutcome(const QString& userText,
                                            const QString& toolName,
                                            const QJsonObject& arguments,
                                            const QString& summary,
                                            bool ok) {
  if (userText.trimmed().isEmpty() || toolName.trimmed().isEmpty()) return;

  appendEntry(QJsonObject{
    {QStringLiteral("type"), QStringLiteral("tool_outcome")},
    {QStringLiteral("time"), QDateTime::currentDateTime().toString(Qt::ISODate)},
    {QStringLiteral("userText"), userText.trimmed()},
    {QStringLiteral("normalizedUserText"), normalizeText(userText)},
    {QStringLiteral("toolName"), toolName.trimmed()},
    {QStringLiteral("arguments"), arguments},
    {QStringLiteral("summary"), summary.trimmed()},
    {QStringLiteral("ok"), ok}
  });
}

QString AgentTrainingMemory::suggestWorkflowQuery(const QString& userText) const {
  const QString normalized = normalizeText(userText);
  if (normalized.isEmpty()) return QString();
  if (looksLikeQuestionOrMetaPrompt(normalized)) return QString();
  if (looksLikeTrainingConversationPrompt(normalized)) return QString();

  const bool originalHasDigits = normalized.contains(QRegularExpression(QStringLiteral("\\d")));
  const bool originalHasParameterHints = normalized.contains(QStringLiteral("参数"))
    || normalized.contains(QStringLiteral("频率"))
    || normalized.contains(QStringLiteral("hz"));

  QString bestWorkflow;
  int bestScore = 0;
  for (int index = entries_.size() - 1; index >= 0; --index) {
    const QJsonObject entry = entries_.at(index).toObject();
    if (entry.value(QStringLiteral("type")).toString() != QStringLiteral("rewrite")) continue;

    const QString candidateText = entry.value(QStringLiteral("normalizedUserText")).toString();
    const QString workflowQuery = entry.value(QStringLiteral("workflowQuery")).toString().trimmed();
    if (candidateText.isEmpty() || workflowQuery.isEmpty()) continue;
    const QString normalizedWorkflow = normalizeText(workflowQuery);
    if (originalHasDigits && !normalizedWorkflow.contains(QRegularExpression(QStringLiteral("\\d")))) continue;
    if (originalHasParameterHints
        && !(normalizedWorkflow.contains(QStringLiteral("参数"))
             || normalizedWorkflow.contains(QStringLiteral("频率"))
             || normalizedWorkflow.contains(QStringLiteral("hz")))) {
      continue;
    }
    if (candidateText == normalized) return workflowQuery;

    const int score = overlapScore(normalized, candidateText);
    if (score > bestScore) {
      bestScore = score;
      bestWorkflow = workflowQuery;
    }
  }

  return bestScore >= 92 ? bestWorkflow : QString();
}

QString AgentTrainingMemory::buildPromptMemoryBlock() const {
  QStringList lines;
  lines << QStringLiteral("以下是本地训练记忆（可跨电脑随软件目录迁移），请优先复用这些已验证过的用户说法和执行习惯：");

  QStringList seenRewrites;
  for (int index = entries_.size() - 1; index >= 0; --index) {
    const QJsonObject entry = entries_.at(index).toObject();
    if (entry.value(QStringLiteral("type")).toString() != QStringLiteral("rewrite")) continue;
    const QString userText = entry.value(QStringLiteral("userText")).toString().trimmed();
    const QString workflowQuery = entry.value(QStringLiteral("workflowQuery")).toString().trimmed();
    if (userText.isEmpty() || workflowQuery.isEmpty()) continue;

    const QString dedupeKey = userText + QStringLiteral("=>") + workflowQuery;
    if (seenRewrites.contains(dedupeKey)) continue;
    seenRewrites << dedupeKey;
    lines << QStringLiteral("- 用户说“%1”时，可优先归一为“%2”。").arg(userText, workflowQuery);
    if (seenRewrites.size() >= 8) break;
  }

  QStringList seenOutcomes;
  for (int index = entries_.size() - 1; index >= 0; --index) {
    const QJsonObject entry = entries_.at(index).toObject();
    if (entry.value(QStringLiteral("type")).toString() != QStringLiteral("tool_outcome")) continue;
    if (!entry.value(QStringLiteral("ok")).toBool(false)) continue;

    const QString userText = entry.value(QStringLiteral("userText")).toString().trimmed();
    const QString toolName = entry.value(QStringLiteral("toolName")).toString().trimmed();
    const QString summary = entry.value(QStringLiteral("summary")).toString().trimmed();
    if (userText.isEmpty() || toolName.isEmpty() || summary.isEmpty()) continue;

    const QString dedupeKey = userText + QStringLiteral("=>") + toolName;
    if (seenOutcomes.contains(dedupeKey)) continue;
    seenOutcomes << dedupeKey;
    lines << QStringLiteral("- 用户说“%1”时，曾成功执行 %2：%3").arg(userText, toolName, summary);
    if (seenOutcomes.size() >= 6) break;
  }

  if (lines.size() == 1) return QString();
  return lines.join(QStringLiteral("\n"));
}

QString AgentTrainingMemory::storagePath() const {
  return QCoreApplication::applicationDirPath() + QStringLiteral("/agent_training_memory.json");
}

QString AgentTrainingMemory::portableStoragePath() const {
  return QCoreApplication::applicationDirPath() + QStringLiteral("/agent_training_memory_portable.json");
}

void AgentTrainingMemory::load() {
  entries_ = QJsonArray();
  mergeEntries(loadEntriesFromPath(storagePath()));
  mergeEntries(loadEntriesFromPath(portableStoragePath()));
  save();
}

void AgentTrainingMemory::save() const {
  const QJsonObject root{{QStringLiteral("entries"), entries_}};
  const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);

  QFile primaryFile(storagePath());
  if (primaryFile.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
    primaryFile.write(payload);
  }

  QFile portableFile(portableStoragePath());
  if (portableFile.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
    portableFile.write(payload);
  }
}

void AgentTrainingMemory::appendEntry(const QJsonObject& entry) {
  mergeEntries(QJsonArray{entry});
  save();
}

QJsonArray AgentTrainingMemory::loadEntriesFromPath(const QString& path) const {
  QFile file(path);
  if (!file.exists()) return QJsonArray();
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return QJsonArray();

  const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
  return document.object().value(QStringLiteral("entries")).toArray();
}

void AgentTrainingMemory::mergeEntries(const QJsonArray& incomingEntries) {
  if (incomingEntries.isEmpty()) return;

  QStringList knownIds;
  knownIds.reserve(entries_.size() + incomingEntries.size());
  for (const QJsonValue& value : entries_) {
    const QString id = entryIdentity(value.toObject());
    if (!id.isEmpty()) knownIds << id;
  }

  for (const QJsonValue& value : incomingEntries) {
    const QJsonObject entry = value.toObject();
    const QString id = entryIdentity(entry);
    if (id.isEmpty() || knownIds.contains(id)) continue;
    entries_.append(entry);
    knownIds << id;
  }

  while (entries_.size() > kMaxTrainingEntries) {
    entries_.removeAt(0);
  }
}

QString AgentTrainingMemory::entryIdentity(const QJsonObject& entry) const {
  const QString type = entry.value(QStringLiteral("type")).toString().trimmed();
  const QString userText = entry.value(QStringLiteral("userText")).toString().trimmed();
  const QString time = entry.value(QStringLiteral("time")).toString().trimmed();
  if (type == QStringLiteral("rewrite")) {
    return type + QStringLiteral("|") + userText + QStringLiteral("|")
      + entry.value(QStringLiteral("workflowQuery")).toString().trimmed() + QStringLiteral("|") + time;
  }
  if (type == QStringLiteral("tool_outcome")) {
    return type + QStringLiteral("|") + userText + QStringLiteral("|")
      + entry.value(QStringLiteral("toolName")).toString().trimmed() + QStringLiteral("|") + time;
  }
  return QString();
}

QString AgentTrainingMemory::normalizeText(QString text) const {
  text = text.simplified().toLower();
  text.replace(QStringLiteral("“"), QStringLiteral(""));
  text.replace(QStringLiteral("”"), QStringLiteral(""));
  text.replace(QStringLiteral("\""), QStringLiteral(""));
  text.replace(QStringLiteral("帮我"), QStringLiteral(""));
  text.replace(QStringLiteral("给我"), QStringLiteral(""));
  text.replace(QStringLiteral("一下子"), QStringLiteral(""));
  text.replace(QStringLiteral("一下"), QStringLiteral(""));
  text.replace(QStringLiteral("我说的是"), QStringLiteral(""));
  text.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
  return text.trimmed();
}

int AgentTrainingMemory::overlapScore(const QString& left, const QString& right) const {
  if (left.isEmpty() || right.isEmpty()) return 0;
  if (left == right) return 100;
  if (left.contains(right) || right.contains(left)) return 85;

  int commonChars = 0;
  for (const QChar ch : left) {
    if (ch.isSpace()) continue;
    if (right.contains(ch)) ++commonChars;
  }

  QString compactLeft = left;
  compactLeft.remove(QChar(' '));
  return (commonChars * 100) / std::max(1, static_cast<int>(compactLeft.size()));
}