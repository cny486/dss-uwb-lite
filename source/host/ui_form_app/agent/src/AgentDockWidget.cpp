#include "AgentDockWidget.h"

#include <QDateTime>
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTextBrowser>
#include <QTextEdit>
#include <QVBoxLayout>
#include <QWidget>

namespace {

QString sanitizeInlineMarkdown(const QString& text) {
  QString value = text.toHtmlEscaped();
  value.replace(QStringLiteral("`"), QString());
  value.replace(QStringLiteral("**"), QString());
  value.replace(QStringLiteral("__"), QString());
  return value.trimmed();
}

bool isMarkdownTableSeparatorLine(const QString& line) {
  const QString trimmed = line.trimmed();
  if (!trimmed.startsWith(QLatin1Char('|')) || !trimmed.endsWith(QLatin1Char('|'))) return false;
  for (const QChar ch : trimmed) {
    if (ch == QLatin1Char('|') || ch == QLatin1Char('-') || ch == QLatin1Char(':') || ch.isSpace()) continue;
    return false;
  }
  return true;
}

QStringList splitMarkdownTableRow(const QString& line) {
  QString trimmed = line.trimmed();
  if (trimmed.startsWith(QLatin1Char('|'))) trimmed.remove(0, 1);
  if (trimmed.endsWith(QLatin1Char('|'))) trimmed.chop(1);
  QStringList cells = trimmed.split(QLatin1Char('|'));
  for (QString& cell : cells) {
    cell = sanitizeInlineMarkdown(cell);
  }
  return cells;
}

QString renderMarkdownTable(const QStringList& lines, int* consumedLines) {
  if (consumedLines) *consumedLines = 0;
  if (lines.size() < 2) return QString();
  if (!lines.at(0).trimmed().startsWith(QLatin1Char('|'))) return QString();
  if (!isMarkdownTableSeparatorLine(lines.at(1))) return QString();

  const QStringList headerCells = splitMarkdownTableRow(lines.at(0));
  if (headerCells.isEmpty()) return QString();

  QString html = QStringLiteral(
    "<table style=\"border-collapse:collapse;width:100%;margin:6px 0;font-family:'Segoe UI','Microsoft YaHei UI';font-size:13px;\">"
    "<thead><tr>");
  for (const QString& headerCell : headerCells) {
    html += QStringLiteral("<th style=\"border:1px solid #d7dfea;padding:6px 8px;background:#f4f7fb;text-align:left;\">%1</th>")
      .arg(headerCell);
  }
  html += QStringLiteral("</tr></thead><tbody>");

  int rowCount = 0;
  int lineIndex = 2;
  while (lineIndex < lines.size()) {
    const QString rowLine = lines.at(lineIndex).trimmed();
    if (!rowLine.startsWith(QLatin1Char('|')) || isMarkdownTableSeparatorLine(rowLine)) break;
    const QStringList rowCells = splitMarkdownTableRow(rowLine);
    html += QStringLiteral("<tr>");
    for (int cellIndex = 0; cellIndex < headerCells.size(); ++cellIndex) {
      const QString cellText = cellIndex < rowCells.size() ? rowCells.at(cellIndex) : QString();
      html += QStringLiteral("<td style=\"border:1px solid #d7dfea;padding:6px 8px;vertical-align:top;\">%1</td>")
        .arg(cellText.isEmpty() ? QStringLiteral("&nbsp;") : cellText);
    }
    html += QStringLiteral("</tr>");
    ++rowCount;
    ++lineIndex;
  }

  if (rowCount == 0) return QString();
  html += QStringLiteral("</tbody></table>");
  if (consumedLines) *consumedLines = lineIndex;
  return html;
}

QString formatMessageBody(const QString& text) {
  const QStringList lines = text.split(QChar('\n'));
  QStringList fragments;

  for (int index = 0; index < lines.size();) {
    int consumedLines = 0;
    const QString tableHtml = renderMarkdownTable(lines.mid(index), &consumedLines);
    if (!tableHtml.isEmpty() && consumedLines > 0) {
      fragments << tableHtml;
      index += consumedLines;
      continue;
    }

    QString escaped = lines.at(index).toHtmlEscaped();
    if (!escaped.isEmpty()) {
      fragments << QStringLiteral("<div style=\"white-space:pre-wrap;font-family:'Consolas','Courier New','Microsoft YaHei UI';\">%1</div>")
        .arg(escaped);
    } else {
      fragments << QStringLiteral("<div style=\"height:8px;\"></div>");
    }
    ++index;
  }

  return fragments.join(QString());
}

bool looksLikeIntentRewriteSummary(const QString& text) {
  const QString normalized = text.simplified();
  return (normalized.contains(QStringLiteral("理解为")) || normalized.contains(QStringLiteral("归一为")))
    && (normalized.contains(QStringLiteral("你的输入")) || normalized.contains(QStringLiteral("口令")));
}

bool looksLikeExecutionResultSummary(const QString& text) {
  const QString normalized = text.simplified();
  return normalized.startsWith(QStringLiteral("已点击"))
    || normalized.startsWith(QStringLiteral("已执行"))
    || normalized.startsWith(QStringLiteral("已按现有 ui"))
    || normalized.contains(QStringLiteral("当前状态="))
    || normalized.contains(QStringLiteral("当前值="))
    || normalized.contains(QStringLiteral("发送方式="));
}

bool looksLikeTrainingSummary(const QString& text) {
  const QString normalized = text.simplified().toLower();
  return normalized.contains(QStringLiteral("训练"))
    || normalized.contains(QStringLiteral("训练记忆"))
    || normalized.contains(QStringLiteral("agent_training_memory"))
    || normalized.contains(QStringLiteral("跨电脑"))
    || normalized.contains(QStringLiteral("便携训练"))
    || normalized.contains(QStringLiteral("加载之前的训练数据"));
}

QString formatAssistantHighlightCard(const QString& text) {
  const QString bodyHtml = formatMessageBody(text);
  return QStringLiteral(
    "<div style=\"margin:4px 0 8px 0;padding:10px 12px;border:1px solid #f0c36d;border-left:5px solid #d97706;"
    "background:linear-gradient(135deg,#fff7df 0%,#fff1c2 100%);border-radius:10px;box-shadow:0 2px 8px rgba(217,119,6,0.10);\">"
    "<div style=\"font-family:'Segoe UI','Microsoft YaHei UI';font-size:12px;font-weight:700;color:#9a6700;letter-spacing:0.5px;margin-bottom:6px;\">"
    "AI 纠错识别结果</div>%1</div>")
    .arg(bodyHtml);
}

QString formatExecutionResultCard(const QString& text) {
  const QString bodyHtml = formatMessageBody(text);
  return QStringLiteral(
    "<div style=\"margin:4px 0 8px 0;padding:10px 12px;border:1px solid #8ec5ff;border-left:5px solid #1677ff;"
    "background:linear-gradient(135deg,#eef6ff 0%,#dcecff 100%);border-radius:10px;box-shadow:0 2px 8px rgba(22,119,255,0.10);\">"
    "<div style=\"font-family:'Segoe UI','Microsoft YaHei UI';font-size:12px;font-weight:700;color:#0f5cc0;letter-spacing:0.5px;margin-bottom:6px;\">"
    "设备执行反馈</div>%1</div>")
    .arg(bodyHtml);
}

QString formatTrainingResultCard(const QString& text) {
  const QString bodyHtml = formatMessageBody(text);
  return QStringLiteral(
    "<div style=\"margin:4px 0 8px 0;padding:10px 12px;border:1px solid #7dd3a7;border-left:5px solid #15803d;"
    "background:linear-gradient(135deg,#eefcf3 0%,#d9f7e5 100%);border-radius:10px;box-shadow:0 2px 8px rgba(21,128,61,0.10);\">"
    "<div style=\"font-family:'Segoe UI','Microsoft YaHei UI';font-size:12px;font-weight:700;color:#166534;letter-spacing:0.5px;margin-bottom:6px;\">"
    "训练记忆反馈</div>%1</div>")
    .arg(bodyHtml);
}

QString stampedLine(const QString& role, const QString& text) {
  QString bodyHtml = formatMessageBody(text);
  if (role == QStringLiteral("Agent") && looksLikeIntentRewriteSummary(text)) {
    bodyHtml = formatAssistantHighlightCard(text);
  } else if (role == QStringLiteral("Agent") && looksLikeTrainingSummary(text)) {
    bodyHtml = formatTrainingResultCard(text);
  } else if (role == QStringLiteral("Agent") && looksLikeExecutionResultSummary(text)) {
    bodyHtml = formatExecutionResultCard(text);
  }
  return QStringLiteral("[%1] <b>%2</b><br/>%3<br/>")
    .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")), role, bodyHtml);
}

}  // namespace

AgentDockWidget::AgentDockWidget(QWidget* parent)
  : QWidget(parent) {
  setObjectName(QStringLiteral("agent_page_widget"));

  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(10, 10, 10, 10);
  layout->setSpacing(8);

  stackedWidget_ = new QStackedWidget(this);
  layout->addWidget(stackedWidget_, 1);

  auto* chatPage = new QWidget(this);
  auto* chatLayout = new QVBoxLayout(chatPage);
  chatLayout->setContentsMargins(0, 0, 0, 0);
  chatLayout->setSpacing(8);

  auto* chatHeader = new QHBoxLayout();
  auto* pageTitle = new QLabel(QStringLiteral("Agent 助手"), chatPage);
  pageTitle->setStyleSheet(QStringLiteral("font-weight:700;font-size:16px;"));
  chatHeader->addWidget(pageTitle);
  chatHeader->addStretch();
  openConfigButton_ = new QPushButton(QStringLiteral("配置"), chatPage);
  chatHeader->addWidget(openConfigButton_);
  chatLayout->addLayout(chatHeader);

  auto* introLabel = new QLabel(QStringLiteral("当前为 Agent 工作页。默认显示对话与工具调用记录；模型服务配置已收进单独配置页。"), chatPage);
  introLabel->setWordWrap(true);
  chatLayout->addWidget(introLabel);

  transcriptBrowser_ = new QTextBrowser(chatPage);
  transcriptBrowser_->setOpenExternalLinks(false);
  chatLayout->addWidget(transcriptBrowser_, 1);

  statusLabel_ = new QLabel(QStringLiteral("待命中"), chatPage);
  chatLayout->addWidget(statusLabel_);

  auto* inputRow = new QHBoxLayout();
  inputEdit_ = new QLineEdit(chatPage);
  inputEdit_->setPlaceholderText(QStringLiteral("例如：看看在线设备 / 看看已知基站 / 看看最近日志 / 预览测距"));
  sendButton_ = new QPushButton(QStringLiteral("发送"), chatPage);
  clearButton_ = new QPushButton(QStringLiteral("清空"), chatPage);
  inputRow->addWidget(inputEdit_, 1);
  inputRow->addWidget(sendButton_);
  inputRow->addWidget(clearButton_);
  chatLayout->addLayout(inputRow);

  auto* configPage = new QWidget(this);
  auto* configPageLayout = new QVBoxLayout(configPage);
  configPageLayout->setContentsMargins(0, 0, 0, 0);
  configPageLayout->setSpacing(8);

  auto* configHeader = new QHBoxLayout();
  backFromConfigButton_ = new QPushButton(QStringLiteral("返回"), configPage);
  configHeader->addWidget(backFromConfigButton_);
  auto* configPageTitle = new QLabel(QStringLiteral("模型服务配置"), configPage);
  configPageTitle->setStyleSheet(QStringLiteral("font-weight:700;font-size:16px;"));
  configHeader->addWidget(configPageTitle);
  configHeader->addStretch();
  configPageLayout->addLayout(configHeader);

  auto* configHint = new QLabel(QStringLiteral("在这里切换 Mock/真实服务模式，并配置 Endpoint、Key、Model 等参数。"), configPage);
  configHint->setWordWrap(true);
  configPageLayout->addWidget(configHint);

  auto* configFrame = new QFrame(configPage);
  configFrame->setFrameShape(QFrame::StyledPanel);
  auto* configLayout = new QVBoxLayout(configFrame);
  configLayout->setContentsMargins(10, 10, 10, 10);
  configLayout->setSpacing(8);
  auto* configTitle = new QLabel(QStringLiteral("模型服务配置"), configFrame);
  configTitle->setStyleSheet(QStringLiteral("font-weight:700;"));
  configLayout->addWidget(configTitle);

  auto* formLayout = new QFormLayout();
  formLayout->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
  formLayout->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);

  modeCombo_ = new QComboBox(configFrame);
  modeCombo_->addItem(QStringLiteral("自动"), static_cast<int>(AgentClient::Mode::Auto));
  modeCombo_->addItem(QStringLiteral("仅 Mock"), static_cast<int>(AgentClient::Mode::Mock));
  modeCombo_->addItem(QStringLiteral("真实服务"), static_cast<int>(AgentClient::Mode::OpenAiCompatible));
  formLayout->addRow(QStringLiteral("模式"), modeCombo_);

  endpointEdit_ = new QLineEdit(configFrame);
  endpointEdit_->setPlaceholderText(QStringLiteral("https://api.openai.com/v1/chat/completions"));
  formLayout->addRow(QStringLiteral("Endpoint"), endpointEdit_);

  apiKeyEdit_ = new QLineEdit(configFrame);
  apiKeyEdit_->setEchoMode(QLineEdit::PasswordEchoOnEdit);
  apiKeyEdit_->setPlaceholderText(QStringLiteral("输入 API Key"));
  formLayout->addRow(QStringLiteral("API Key"), apiKeyEdit_);

  modelEdit_ = new QLineEdit(configFrame);
  modelEdit_->setPlaceholderText(QStringLiteral("gpt-4.1-mini"));
  formLayout->addRow(QStringLiteral("Model"), modelEdit_);

  localFallbackCheck_ = new QCheckBox(QStringLiteral("云端失败时自动切换到本地真实模型"), configFrame);
  localFallbackCheck_->setChecked(true);
  formLayout->addRow(QStringLiteral("本地回退"), localFallbackCheck_);

  localEndpointEdit_ = new QLineEdit(configFrame);
  localEndpointEdit_->setPlaceholderText(QStringLiteral("http://127.0.0.1:11434/v1/chat/completions"));
  formLayout->addRow(QStringLiteral("本地 Endpoint"), localEndpointEdit_);

  localApiKeyEdit_ = new QLineEdit(configFrame);
  localApiKeyEdit_->setPlaceholderText(QStringLiteral("本地服务可留空或填 dummy"));
  formLayout->addRow(QStringLiteral("本地 API Key"), localApiKeyEdit_);

  localModelEdit_ = new QLineEdit(configFrame);
  localModelEdit_->setPlaceholderText(QStringLiteral("例如 qwen2.5:7b / deepseek-r1:7b / lm-studio 当前模型名"));
  formLayout->addRow(QStringLiteral("本地 Model"), localModelEdit_);

  timeoutSpin_ = new QSpinBox(configFrame);
  timeoutSpin_->setRange(1000, 300000);
  timeoutSpin_->setSingleStep(1000);
  timeoutSpin_->setSuffix(QStringLiteral(" ms"));
  formLayout->addRow(QStringLiteral("超时"), timeoutSpin_);

  systemPromptEdit_ = new QTextEdit(configFrame);
  systemPromptEdit_->setPlaceholderText(QStringLiteral("可选：覆盖默认系统提示词"));
  systemPromptEdit_->setFixedHeight(68);
  formLayout->addRow(QStringLiteral("系统提示词"), systemPromptEdit_);

  configLayout->addLayout(formLayout);

  auto* configButtonRow = new QHBoxLayout();
  configButtonRow->addStretch();
  applyConfigButton_ = new QPushButton(QStringLiteral("应用配置"), configFrame);
  configButtonRow->addWidget(applyConfigButton_);
  configLayout->addLayout(configButtonRow);
  configPageLayout->addWidget(configFrame);
  configPageLayout->addStretch();

  stackedWidget_->addWidget(chatPage);
  stackedWidget_->addWidget(configPage);
  stackedWidget_->setCurrentWidget(chatPage);

  connect(sendButton_, &QPushButton::clicked, this, [this]() {
    const QString text = inputEdit_->text().trimmed();
    if (text.isEmpty()) return;
    inputEdit_->clear();
    emit userMessageSubmitted(text);
  });
  connect(openConfigButton_, &QPushButton::clicked, this, [this, configPage]() {
    if (stackedWidget_) stackedWidget_->setCurrentWidget(configPage);
  });
  connect(backFromConfigButton_, &QPushButton::clicked, this, [this, chatPage]() {
    if (stackedWidget_) stackedWidget_->setCurrentWidget(chatPage);
  });
  connect(applyConfigButton_, &QPushButton::clicked, this, [this]() {
    AgentClient::ServiceConfig config;
    config.endpoint = QUrl(endpointEdit_ ? endpointEdit_->text().trimmed() : QString());
    config.apiKey = apiKeyEdit_ ? apiKeyEdit_->text().trimmed() : QString();
    config.model = modelEdit_ ? modelEdit_->text().trimmed() : QString();
    config.autoFallbackToLocal = localFallbackCheck_ ? localFallbackCheck_->isChecked() : true;
    config.localEndpoint = QUrl(localEndpointEdit_ ? localEndpointEdit_->text().trimmed() : QString());
    config.localApiKey = localApiKeyEdit_ ? localApiKeyEdit_->text().trimmed() : QString();
    config.localModel = localModelEdit_ ? localModelEdit_->text().trimmed() : QString();
    config.systemPrompt = systemPromptEdit_ ? systemPromptEdit_->toPlainText().trimmed() : QString();
    config.timeoutMs = timeoutSpin_ ? timeoutSpin_->value() : 60000;
    config.enabled = config.endpoint.isValid()
      && !config.endpoint.toString().trimmed().isEmpty()
      && !config.apiKey.isEmpty()
      && !config.model.isEmpty();
    const AgentClient::Mode mode = modeCombo_
      ? static_cast<AgentClient::Mode>(modeCombo_->currentData().toInt())
      : AgentClient::Mode::Auto;
    emit serviceConfigSubmitted(mode, config);
    if (stackedWidget_) stackedWidget_->setCurrentIndex(0);
  });
  connect(inputEdit_, &QLineEdit::returnPressed, sendButton_, &QPushButton::click);
  connect(clearButton_, &QPushButton::clicked, transcriptBrowser_, &QTextBrowser::clear);

  appendAssistantMessage(QStringLiteral("Agent 骨架已加载。你可以先输入“看看在线设备”之类的命令试跑。"));
}

void AgentDockWidget::setServiceConfig(const AgentClient::ServiceConfig& config) {
  if (endpointEdit_) endpointEdit_->setText(config.endpoint.toString());
  if (apiKeyEdit_) apiKeyEdit_->setText(config.apiKey);
  if (modelEdit_) modelEdit_->setText(config.model);
  if (localFallbackCheck_) localFallbackCheck_->setChecked(config.autoFallbackToLocal);
  if (localEndpointEdit_) localEndpointEdit_->setText(config.localEndpoint.toString());
  if (localApiKeyEdit_) localApiKeyEdit_->setText(config.localApiKey);
  if (localModelEdit_) localModelEdit_->setText(config.localModel);
  if (timeoutSpin_) timeoutSpin_->setValue(config.timeoutMs > 0 ? config.timeoutMs : 60000);
  if (systemPromptEdit_) systemPromptEdit_->setPlainText(config.systemPrompt);
}

void AgentDockWidget::setModeSelection(AgentClient::Mode mode) {
  if (!modeCombo_) return;
  const int targetValue = static_cast<int>(mode);
  for (int index = 0; index < modeCombo_->count(); ++index) {
    if (modeCombo_->itemData(index).toInt() == targetValue) {
      modeCombo_->setCurrentIndex(index);
      return;
    }
  }
}

void AgentDockWidget::appendUserMessage(const QString& text) {
  if (!transcriptBrowser_) return;
  transcriptBrowser_->append(stampedLine(QStringLiteral("你"), text));
}

void AgentDockWidget::appendAssistantMessage(const QString& text) {
  if (!transcriptBrowser_) return;
  transcriptBrowser_->append(stampedLine(QStringLiteral("Agent"), text));
}

void AgentDockWidget::appendToolMessage(const QString& text) {
  if (!transcriptBrowser_) return;
  transcriptBrowser_->append(stampedLine(QStringLiteral("Tool"), text));
}

void AgentDockWidget::setBusy(bool busy, const QString& statusText) {
  if (sendButton_) sendButton_->setEnabled(!busy);
  if (inputEdit_) inputEdit_->setEnabled(!busy);
  if (applyConfigButton_) applyConfigButton_->setEnabled(!busy);
  if (statusLabel_) {
    statusLabel_->setText(statusText.isEmpty()
      ? (busy ? QStringLiteral("处理中") : QStringLiteral("待命中"))
      : statusText);
  }
}