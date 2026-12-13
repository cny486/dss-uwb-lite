#pragma once

#include <QWidget>

#include "AgentClient.h"

class QLabel;
class QCheckBox;
class QComboBox;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QStackedWidget;
class QTextBrowser;
class QTextEdit;

class AgentDockWidget : public QWidget {
  Q_OBJECT
public:
  explicit AgentDockWidget(QWidget* parent = nullptr);

  void setServiceConfig(const AgentClient::ServiceConfig& config);
  void setModeSelection(AgentClient::Mode mode);
  void appendUserMessage(const QString& text);
  void appendAssistantMessage(const QString& text);
  void appendToolMessage(const QString& text);
  void setBusy(bool busy, const QString& statusText = QString());

signals:
  void userMessageSubmitted(const QString& text);
  void serviceConfigSubmitted(AgentClient::Mode mode, const AgentClient::ServiceConfig& config);

private:
  QStackedWidget* stackedWidget_ = nullptr;
  QPushButton* openConfigButton_ = nullptr;
  QPushButton* backFromConfigButton_ = nullptr;
  QComboBox* modeCombo_ = nullptr;
  QLineEdit* endpointEdit_ = nullptr;
  QLineEdit* apiKeyEdit_ = nullptr;
  QLineEdit* modelEdit_ = nullptr;
  QCheckBox* localFallbackCheck_ = nullptr;
  QLineEdit* localEndpointEdit_ = nullptr;
  QLineEdit* localApiKeyEdit_ = nullptr;
  QLineEdit* localModelEdit_ = nullptr;
  QSpinBox* timeoutSpin_ = nullptr;
  QTextEdit* systemPromptEdit_ = nullptr;
  QPushButton* applyConfigButton_ = nullptr;
  QTextBrowser* transcriptBrowser_ = nullptr;
  QLineEdit* inputEdit_ = nullptr;
  QPushButton* sendButton_ = nullptr;
  QPushButton* clearButton_ = nullptr;
  QLabel* statusLabel_ = nullptr;
};