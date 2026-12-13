#pragma once

#include <QObject>
#include <QJsonArray>
#include <QHash>
#include <QJsonObject>
#include <QUrl>
#include <QString>
#include <memory>

#include "AgentTrainingMemory.h"

class QNetworkAccessManager;
class QNetworkReply;

class AgentClient : public QObject {
  Q_OBJECT
public:
  struct ServiceConfig {
    bool enabled = false;
    QUrl endpoint;
    QString apiKey;
    QString model;
    QUrl localEndpoint;
    QString localApiKey;
    QString localModel;
    bool autoFallbackToLocal = true;
    QString systemPrompt;
    int timeoutMs = 60000;
  };

  enum class Mode {
    Auto,
    Mock,
    OpenAiCompatible,
  };

  explicit AgentClient(QObject* parent = nullptr);

  void setMode(Mode mode);
  Mode mode() const;
  ServiceConfig serviceConfig() const;
  void setServiceConfig(const ServiceConfig& config);
  void sendUserMessage(const QString& text);
  void submitToolResult(const QString& callId, const QString& toolName, const QJsonObject& result);

signals:
  void assistantMessageReady(const QString& text);
  void toolCallRequested(const QString& callId, const QString& toolName, const QJsonObject& arguments);
  void toolMessageReady(const QString& text);
  void busyStateChanged(bool busy, const QString& statusText);

private:
  enum class ModelRequestKind {
    ConversationWithTools,
    IntentAnalysis,
  };

  struct PendingToolCall {
    QString originalText;
    QString toolName;
    QJsonObject arguments;
    bool localOnly = false;
  };

  struct PendingConfirmationAction {
    QString callId;
    QString statusText;
  };

  void loadServiceConfig();
  Mode effectiveMode() const;
  QString createCallId();
  bool tryHandleWithLocalOperator(const QString& text);
  bool tryHandlePendingConfirmation(const QString& text);
  bool looksLikeDirectOperatorIntent(const QString& text) const;
  void requestLocalToolCall(const QString& toolName, const QJsonObject& arguments, const QString& originalText, const QString& statusText);
  bool shouldRequireConfirmation(const QString& toolName, const QJsonObject& arguments) const;
  QString buildConfirmationPrompt(const QString& toolName, const QJsonObject& arguments) const;
  void dispatchPendingToolCall(const QString& callId, const QString& statusText = QString());
  void handleMockMessage(const QString& text);
  void handleOpenAiCompatibleMessage(const QString& text);
  QJsonArray buildIntentAnalysisMessages(const QString& text) const;
  void ensureSystemPromptMessage();
  void sendOpenAiCompatibleRequest();
  void handleOpenAiCompatibleReply(QNetworkReply* reply);
  void handleIntentAnalysisResult(const QString& assistantText, const QString& reasoningContent);
  bool hasLocalFallbackService() const;
  QJsonArray buildToolSchemas() const;
  QString buildModelUserContent(const QString& text) const;
  QJsonObject parseIntentAnalysisReply(const QString& text) const;
  QString extractAssistantText(const QJsonValue& contentValue) const;
  QString summarizeToolResult(const QString& toolName, const QJsonObject& result) const;
  QString effectiveSystemPrompt() const;

  Mode mode_ = Mode::Auto;
  int nextCallSerial_ = 1;
  QNetworkAccessManager* networkManager_ = nullptr;
  ServiceConfig serviceConfig_;
  QJsonArray conversationMessages_;
  bool systemPromptInjected_ = false;
  bool requestInFlight_ = false;
  QHash<QString, PendingToolCall> pendingToolCalls_;
  QString previousUserMessageText_;
  QString lastUserMessageText_;
  QString pendingIntentAnalysisText_;
  QJsonArray outboundMessages_;
  ModelRequestKind currentRequestKind_ = ModelRequestKind::ConversationWithTools;
  bool localFallbackActive_ = false;
  bool localFallbackAttemptedForCurrentMessage_ = false;
  PendingConfirmationAction pendingConfirmationAction_;
  std::unique_ptr<AgentTrainingMemory> trainingMemory_;
};