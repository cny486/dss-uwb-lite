#include "AgentClient.h"
#include "AgentTrainingMemory.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTimer>

namespace {

QString envOrDefault(const char* key, const QString& defaultValue = QString()) {
  const QString value = qEnvironmentVariable(key);
  return value.trimmed().isEmpty() ? defaultValue : value.trimmed();
}

QString loadSystemPromptFromTipsFile() {
  const QString tipsPath = QCoreApplication::applicationDirPath() + QStringLiteral("/tips.txt");
  QFile tipsFile(tipsPath);
  if (!tipsFile.exists()) return QString();
  if (!tipsFile.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
  const QString content = QString::fromUtf8(tipsFile.readAll()).trimmed();
  return content;
}

QString responsePreview(const QByteArray& body, int maxChars = 400) {
  const QString text = QString::fromUtf8(body).trimmed();
  if (text.isEmpty()) return QString();
  return text.left(maxChars);
}

QString normalizeOperatorIntentText(QString text) {
  text = text.simplified().toLower();
  text.replace(QStringLiteral("“"), QStringLiteral(""));
  text.replace(QStringLiteral("”"), QStringLiteral(""));
  text.replace(QStringLiteral("\""), QStringLiteral(""));
  return text;
}

bool looksLikeQuestionOrMetaPrompt(const QString& text) {
  const QString normalized = normalizeOperatorIntentText(text);
  if (normalized.isEmpty()) return false;

  if (normalized.contains(QStringLiteral("回答我的问题"))
      || normalized.contains(QStringLiteral("你怎么不回答"))
      || normalized.contains(QStringLiteral("为什么不回答"))
      || normalized.contains(QStringLiteral("怎么不回复"))
      || normalized.contains(QStringLiteral("为什么不回复"))) {
    return true;
  }

  if (normalized.contains(QChar(0x5417))
      || normalized.contains(QChar(0x4e48))
      || normalized.contains(QStringLiteral("能不能"))
      || normalized.contains(QStringLiteral("可不可以"))
      || normalized.contains(QStringLiteral("可以不可以"))
      || normalized.contains(QStringLiteral("是否可以"))
      || normalized.contains(QStringLiteral("能否"))) {
    return true;
  }

  return false;
}

bool looksLikeTrainingConversationPrompt(const QString& text) {
  const QString normalized = normalizeOperatorIntentText(text);
  if (normalized.isEmpty()) return false;
  return normalized.contains(QStringLiteral("记住这次对话"))
    || normalized.contains(QStringLiteral("记住这次聊天"))
    || normalized.contains(QStringLiteral("训练你"))
    || normalized.contains(QStringLiteral("训练一下"))
    || normalized.contains(QStringLiteral("我要训练你"))
    || normalized.contains(QStringLiteral("下次不要再识别成"))
    || normalized.contains(QStringLiteral("不要再识别成"))
    || normalized.contains(QStringLiteral("这次识别错了"))
    || normalized.contains(QStringLiteral("你理解成"))
    || normalized.contains(QStringLiteral("理解错"))
    || normalized.contains(QStringLiteral("不是这个意思"))
    || normalized.contains(QStringLiteral("我的意思是"))
    || normalized.contains(QStringLiteral("我是想要"))
    || normalized.contains(QStringLiteral("我是在纠正你"))
    || normalized.contains(QStringLiteral("我是在训练你"))
    || normalized.contains(QStringLiteral("上一句"))
    || normalized.contains(QStringLiteral("上句话"))
    || normalized.contains(QStringLiteral("你只执行了"))
    || normalized.contains(QStringLiteral("忽略了第二个"))
    || normalized.contains(QStringLiteral("忽略了第二句"))
    || normalized.contains(QStringLiteral("第一个"))
    || normalized.contains(QStringLiteral("第二个"))
    || normalized.contains(QStringLiteral("两个事情"))
    || normalized.contains(QStringLiteral("正常对话"))
    || normalized.contains(QStringLiteral("不是在下指令"))
    || normalized.contains(QStringLiteral("不是指令"));
}

QString buildTrainingConversationReply() {
  return QStringLiteral("这句我会当成训练/纠错对话处理，不会执行设备动作。当前如果有真实模型可用，会直接把这类对话交给模型理解；如果没有真实模型，我会先把它当成本地训练提示保存，但不下发任何指令。");
}

bool looksLikeConfirmationReply(const QString& text) {
  const QString normalized = normalizeOperatorIntentText(text);
  return normalized == QStringLiteral("确认")
    || normalized == QStringLiteral("是")
    || normalized == QStringLiteral("好")
    || normalized == QStringLiteral("好的")
    || normalized == QStringLiteral("继续")
    || normalized == QStringLiteral("执行")
    || normalized == QStringLiteral("开始")
    || normalized == QStringLiteral("yes")
    || normalized == QStringLiteral("ok");
}

bool looksLikeCancellationReply(const QString& text) {
  const QString normalized = normalizeOperatorIntentText(text);
  return normalized == QStringLiteral("取消")
    || normalized == QStringLiteral("不用")
    || normalized == QStringLiteral("停止")
    || normalized == QStringLiteral("算了")
    || normalized == QStringLiteral("no");
}

bool looksLikeCapabilityQuestion(const QString& text) {
  const QString normalized = normalizeOperatorIntentText(text);
  if (normalized.isEmpty()) return false;
  return normalized.contains(QStringLiteral("什么功能"))
    || normalized.contains(QStringLiteral("哪些功能"))
    || normalized.contains(QStringLiteral("都有什么功能"))
    || normalized.contains(QStringLiteral("都有什么能力"))
    || normalized.contains(QStringLiteral("你会什么"))
    || normalized.contains(QStringLiteral("你能做什么"))
    || normalized.contains(QStringLiteral("可以做什么"))
    || normalized.contains(QStringLiteral("支持什么"));
}

bool looksLikeMetaAnswerPrompt(const QString& text) {
  const QString normalized = normalizeOperatorIntentText(text);
  if (normalized.isEmpty()) return false;
  return normalized.contains(QStringLiteral("回答我的问题"))
    || normalized.contains(QStringLiteral("你怎么不回答"))
    || normalized.contains(QStringLiteral("为什么不回答"))
    || normalized.contains(QStringLiteral("怎么不回复"))
    || normalized.contains(QStringLiteral("为什么不回复"));
}

QString buildCapabilityOverviewReply() {
  return QStringLiteral(
    "当前我已经接入的真实功能主要有：\n"
    "1. 查看在线设备列表，返回序号、UUID、时间等信息。\n"
    "2. 查看已知基站和基站优先相关状态。\n"
    "3. 查看最近日志、失败原因和关键反馈。\n"
    "4. 解析自然语言后，自动匹配现有 UI 工作流。\n"
    "5. 直接执行现有 UI 动作，包括按钮、复选框、下拉框、输入框等。\n"
    "6. 按现有 wifi 页流程发送 AT 模板，比如 SD 卡数据文件上传、UDP 广播等。\n"
    "7. 查询设备电压。\n"
    "8. 控制传感器采样和实时上传，包括开始、停止、请求状态。\n"
    "9. 执行传感器采样/上传循环测试，并返回真实完成轮次。\n"
    "10. 发起真实自动测距，并查询最近一次自动测距会话状态。\n"
    "11. 在云端模型失败时自动切到本地 OpenAI 兼容模型服务。\n"
    "如果你要我真正执行，直接说“执行某功能”或把目标说完整，比如“执行SD卡数据文件上传”或“查看全部设备电压”。");
}

bool isNearUdpToken(QString token) {
  token.remove(QRegularExpression(QStringLiteral("[^a-z]")));
  if (token == QStringLiteral("udp")) return true;
  if (token.size() != 3) return false;

  const QString target = QStringLiteral("udp");
  int mismatches = 0;
  for (int index = 0; index < 3; ++index) {
    if (token.at(index) != target.at(index)) {
      ++mismatches;
    }
  }
  return mismatches <= 1;
}

bool containsApproxUdpMention(const QString& normalizedText) {
  if (normalizedText.contains(QStringLiteral("udp"))) return true;

  const QStringList parts = normalizedText.split(QRegularExpression(QStringLiteral("[^a-z]+")), Qt::SkipEmptyParts);
  for (const QString& part : parts) {
    if (isNearUdpToken(part)) return true;
  }
  return false;
}

bool looksLikeHighConfidenceLocalShortcut(const QString& text) {
  const QString normalized = normalizeOperatorIntentText(text);
  if (normalized.isEmpty()) return false;

  const bool referencesAmbiguousUiControl = normalized.contains(QStringLiteral("参数"))
    || normalized.contains(QStringLiteral("频率"))
    || normalized.contains(QStringLiteral("滤波"))
    || normalized.contains(QStringLiteral("低通"))
    || normalized.contains(QStringLiteral("高通"))
    || normalized.contains(QStringLiteral("24位"))
    || normalized.contains(QStringLiteral("checkbox"))
    || normalized.contains(QStringLiteral("复选框"))
    || normalized.contains(QStringLiteral("按钮"))
    || normalized.contains(QStringLiteral("点一下"))
    || normalized.contains(QStringLiteral("点击"));
  const bool looksCompound = normalized.contains(QStringLiteral("然后"))
    || normalized.contains(QStringLiteral("同时"))
    || normalized.contains(QStringLiteral("并且"))
    || normalized.contains(QStringLiteral("再"))
    || normalized.contains(QStringLiteral("以及"))
    || normalized.contains(QStringLiteral("  "));
  if (referencesAmbiguousUiControl || looksCompound) return false;

  if (containsApproxUdpMention(normalized)) return true;
  if (normalized.contains(QStringLiteral("ota"))
      || normalized.contains(QStringLiteral("固件"))
      || normalized.contains(QStringLiteral("升级"))) {
    return true;
  }
  if ((normalized.contains(QStringLiteral("在线")) || normalized.contains(QStringLiteral("设备列表")))
      && !normalized.contains(QStringLiteral("哪里"))
      && !normalized.contains(QStringLiteral("在哪"))
      && !normalized.contains(QStringLiteral("结果"))) {
    return true;
  }
  if ((normalized.contains(QStringLiteral("电压")) || normalized.contains(QStringLiteral("电池")) || normalized.contains(QStringLiteral("bat")))
      && !normalized.contains(QStringLiteral("低压"))
      && !normalized.contains(QStringLiteral("哪里"))
      && !normalized.contains(QStringLiteral("在哪"))) {
    return true;
  }
  if (normalized.contains(QStringLiteral("最近日志"))
      || normalized.contains(QStringLiteral("失败原因"))
      || normalized == QStringLiteral("日志")) {
    return true;
  }
  if (normalized.contains(QStringLiteral("已知基站"))) return true;
  if ((normalized.contains(QStringLiteral("测距")) || normalized.contains(QStringLiteral("uwb")))
      && (normalized.contains(QStringLiteral("状态"))
          || normalized.contains(QStringLiteral("进度"))
          || normalized.contains(QStringLiteral("结果"))
          || normalized.contains(QStringLiteral("到哪")))) {
    return true;
  }
  if ((normalized.contains(QStringLiteral("采集")) || normalized.contains(QStringLiteral("采样")) || normalized.contains(QStringLiteral("上传")))
      && normalized.contains(QStringLiteral("状态"))) {
    return true;
  }
  if (normalized.contains(QStringLiteral("开始采样")) || normalized.contains(QStringLiteral("开启采样"))
      || normalized.contains(QStringLiteral("停止采样")) || normalized.contains(QStringLiteral("关闭采样"))
      || normalized.contains(QStringLiteral("停止上传")) || normalized.contains(QStringLiteral("关闭上传"))
      || normalized.contains(QStringLiteral("停止实时上传")) || normalized.contains(QStringLiteral("关闭实时上传"))
      || normalized.contains(QStringLiteral("开始上传")) || normalized.contains(QStringLiteral("开启上传"))
      || normalized.contains(QStringLiteral("开始实时上传")) || normalized.contains(QStringLiteral("开启实时上传"))) {
    return true;
  }
  return false;
}

bool looksLikeCompoundOperatorSentence(const QString& normalizedText) {
  const QString normalized = normalizedText.trimmed();
  if (normalized.isEmpty()) return false;
  if (normalized.contains(QStringLiteral("然后"))
      || normalized.contains(QStringLiteral("同时"))
      || normalized.contains(QStringLiteral("并且"))
      || normalized.contains(QStringLiteral("以及"))
      || normalized.contains(QRegularExpression(QStringLiteral("[，,；;。]")))) {
    return true;
  }

  static const QStringList kActionTokens = {
    QStringLiteral("查看"), QStringLiteral("查询"), QStringLiteral("开始"), QStringLiteral("停止"),
    QStringLiteral("打开"), QStringLiteral("关闭"), QStringLiteral("设置"), QStringLiteral("执行"),
    QStringLiteral("群发"), QStringLiteral("单发"), QStringLiteral("上传"), QStringLiteral("采样")
  };
  int hitCount = 0;
  for (const QString& token : kActionTokens) {
    if (normalized.contains(token)) ++hitCount;
    if (hitCount >= 2) return true;
  }
  return false;
}

bool looksLikeCompoundOperatorInstruction(QString normalized) {
  normalized = normalized.trimmed();
  if (normalized.isEmpty()) return false;
  if (normalized.contains(QStringLiteral("然后"))
      || normalized.contains(QStringLiteral("同时"))
      || normalized.contains(QStringLiteral("并且"))
      || normalized.contains(QStringLiteral("再"))
      || normalized.contains(QStringLiteral("以及"))
      || normalized.contains(QStringLiteral("；"))
      || normalized.contains(QStringLiteral(";"))
      || normalized.contains(QStringLiteral("，"))
      || normalized.contains(QStringLiteral(","))) {
    return true;
  }

  int verbHits = 0;
  const QStringList verbs = {
    QStringLiteral("打开"), QStringLiteral("关闭"), QStringLiteral("开启"), QStringLiteral("停止"),
    QStringLiteral("开始"), QStringLiteral("查看"), QStringLiteral("查询"), QStringLiteral("设置"),
    QStringLiteral("发送"), QStringLiteral("执行"), QStringLiteral("请求")
  };
  for (const QString& verb : verbs) {
    if (normalized.contains(verb)) ++verbHits;
  }
  return verbHits >= 2;
}

struct OperatorIntentRewriteResult {
  QString workflowQuery;
  QString reasoning;
  bool changed = false;
};

QString buildQuestionReply(const QString& text, const OperatorIntentRewriteResult& rewrite) {
  const QString normalized = normalizeOperatorIntentText(text);
  if (looksLikeCapabilityQuestion(text)) {
    return buildCapabilityOverviewReply();
  }

  if (normalized.contains(QStringLiteral("你怎么不回答"))
      || normalized.contains(QStringLiteral("为什么不回答"))
      || normalized.contains(QStringLiteral("回答我的问题"))) {
    if (!rewrite.workflowQuery.trimmed().isEmpty() && rewrite.workflowQuery.trimmed() != text.trimmed()) {
      return QStringLiteral("刚才那句如果你的意思是在问能力，我会先回答，不会直接执行。当前支持“%1”；如果你要我现在真正下发，请直接说“执行%1”或“现在开始%1”。")
        .arg(rewrite.workflowQuery.trimmed());
    }
    return QStringLiteral("刚才那类口令如果是在提问，我应该先回答，不应该直接下发。你可以直接问“支不支持某功能”，或者明确说“现在执行某功能”。");
  }

  if (!rewrite.workflowQuery.trimmed().isEmpty() && rewrite.workflowQuery.trimmed() != text.trimmed()) {
    return QStringLiteral("可以，当前已经接入“%1”这条现有流程。你这句是在提问，所以我先回答，不会自动执行；如果你要我现在真正下发，请直接说“执行%1”或“现在开始%1”。")
      .arg(rewrite.workflowQuery.trimmed());
  }

  return QStringLiteral("可以先回答你的问题；如果你的意思是让我真正执行，请直接说“执行某功能”或“现在开始某功能”，我再下发。");
}

OperatorIntentRewriteResult rewriteOperatorIntentForWorkflow(const QString& text) {
  OperatorIntentRewriteResult result;
  result.workflowQuery = text.trimmed();

  QString normalized = normalizeOperatorIntentText(text);
  const QString originalNormalized = normalized;
  normalized.replace(QStringLiteral("upd"), QStringLiteral("udp"));
  normalized.replace(QStringLiteral("udo"), QStringLiteral("udp"));
  normalized.replace(QStringLiteral("upo"), QStringLiteral("udp"));
  normalized.replace(QStringLiteral("utp"), QStringLiteral("udp"));
  normalized.replace(QStringLiteral("ud p"), QStringLiteral("udp"));
  normalized.replace(QStringLiteral("u dp"), QStringLiteral("udp"));
  normalized.replace(QStringLiteral("底通"), QStringLiteral("低通"));
  normalized.replace(QStringLiteral("高同"), QStringLiteral("高通"));
  normalized.replace(QStringLiteral("帮我"), QStringLiteral(""));
  normalized.replace(QStringLiteral("给我"), QStringLiteral(""));
  normalized.replace(QStringLiteral("一下子"), QStringLiteral(""));
  normalized.replace(QStringLiteral("一下"), QStringLiteral(""));
  normalized.replace(QStringLiteral("一把"), QStringLiteral(""));
  normalized.replace(QStringLiteral("先"), QStringLiteral(""));
  normalized = normalized.simplified();

  const bool looksCompound = looksLikeCompoundOperatorSentence(normalized);
  if (looksCompound) {
    result.reasoning = QStringLiteral("检测到复合设备指令，保留原句交给本地规划器继续拆分和关系分析。");
    result.changed = false;
    return result;
  }

  if (containsApproxUdpMention(normalized)
      && (normalized.contains(QStringLiteral("广播"))
          || normalized == QStringLiteral("udp")
          || normalized.startsWith(QStringLiteral("udp"))
          || normalized.endsWith(QStringLiteral("udp"))
          || normalized.size() <= 6)) {
    result.workflowQuery = QStringLiteral("UDP广播");
    result.reasoning = originalNormalized != normalized
      ? QStringLiteral("已将口令中的 UDP 近似拼写自动纠正，并归一为现有 UDP 广播动作。")
      : QStringLiteral("已将自然语言口令归一为现有 UDP 广播动作。");
    result.changed = result.workflowQuery != text.trimmed();
    return result;
  }

    if (!looksCompound
      && (normalized.contains(QStringLiteral("电压")) || normalized.contains(QStringLiteral("电池")) || normalized.contains(QStringLiteral("bat")))
      && !normalized.contains(QStringLiteral("低压"))) {
    const bool applyToAll = normalized.contains(QStringLiteral("全部"))
      || normalized.contains(QStringLiteral("所有"))
      || normalized.contains(QStringLiteral("都"))
      || normalized.contains(QStringLiteral("群发"));
    result.workflowQuery = applyToAll ? QStringLiteral("查看全部设备电压") : QStringLiteral("查看设备电压");
    result.reasoning = QStringLiteral("已将自然语言口令归一为现有设备电压查询流程。");
    result.changed = result.workflowQuery != text.trimmed();
    return result;
  }

    if (!looksCompound
      && (normalized.contains(QStringLiteral("sd")) || normalized.contains(QStringLiteral("sd卡")))
      && normalized.contains(QStringLiteral("上传"))) {
    const bool applyToAll = normalized.contains(QStringLiteral("全部"))
      || normalized.contains(QStringLiteral("所有"))
      || normalized.contains(QStringLiteral("都"))
      || normalized.contains(QStringLiteral("群发"));
    result.workflowQuery = applyToAll ? QStringLiteral("SD卡数据文件上传 群发") : QStringLiteral("SD卡数据文件上传");
    result.reasoning = QStringLiteral("已将自然语言口令归一为现有 SD 卡数据上传模板发送流程。");
    result.changed = result.workflowQuery != text.trimmed();
    return result;
  }

  if ((normalized.contains(QStringLiteral("采样")) || normalized.contains(QStringLiteral("上传")))
      && (normalized.contains(QStringLiteral("循环")) || normalized.contains(QStringLiteral("轮")) || normalized.contains(QStringLiteral("测试")))) {
    result.workflowQuery = text.trimmed();
    result.reasoning = QStringLiteral("已识别为采样/上传循环测试类口令，将交给本地高阶循环测试工作流继续解析。");
    result.changed = false;
    return result;
  }

  result.changed = false;
  return result;
}

}  // namespace

AgentClient::AgentClient(QObject* parent)
  : QObject(parent),
    networkManager_(new QNetworkAccessManager(this)),
    trainingMemory_(std::make_unique<AgentTrainingMemory>()) {
  loadServiceConfig();
}

AgentClient::Mode AgentClient::mode() const {
  return mode_;
}

AgentClient::ServiceConfig AgentClient::serviceConfig() const {
  return serviceConfig_;
}

void AgentClient::setServiceConfig(const ServiceConfig& config) {
  serviceConfig_ = config;
  serviceConfig_.enabled = serviceConfig_.endpoint.isValid()
    && !serviceConfig_.endpoint.toString().trimmed().isEmpty()
    && !serviceConfig_.apiKey.trimmed().isEmpty()
    && !serviceConfig_.model.trimmed().isEmpty();
  if (serviceConfig_.timeoutMs <= 0) serviceConfig_.timeoutMs = 60000;
  conversationMessages_ = QJsonArray();
  outboundMessages_ = QJsonArray();
  pendingToolCalls_.clear();
  pendingConfirmationAction_ = PendingConfirmationAction();
  currentRequestKind_ = ModelRequestKind::ConversationWithTools;
  systemPromptInjected_ = false;
  localFallbackActive_ = false;
}

void AgentClient::loadServiceConfig() {
  serviceConfig_.endpoint = QUrl(envOrDefault("AGENT_OPENAI_ENDPOINT", QStringLiteral("https://api.openai.com/v1/chat/completions")));
  serviceConfig_.apiKey = envOrDefault("AGENT_OPENAI_API_KEY", envOrDefault("OPENAI_API_KEY"));
  serviceConfig_.model = envOrDefault("AGENT_OPENAI_MODEL", QStringLiteral("gpt-4.1-mini"));
  serviceConfig_.localEndpoint = QUrl(envOrDefault("AGENT_LOCAL_OPENAI_ENDPOINT", QStringLiteral("http://127.0.0.1:11434/v1/chat/completions")));
  serviceConfig_.localApiKey = envOrDefault("AGENT_LOCAL_OPENAI_API_KEY", QStringLiteral("dummy"));
  serviceConfig_.localModel = envOrDefault("AGENT_LOCAL_OPENAI_MODEL");
  serviceConfig_.autoFallbackToLocal = envOrDefault("AGENT_LOCAL_OPENAI_AUTOFALLBACK", QStringLiteral("1")) != QStringLiteral("0");
  serviceConfig_.systemPrompt = envOrDefault(
    "AGENT_OPENAI_SYSTEM_PROMPT",
    QStringLiteral("你是一个桌面端 UWB 控制软件内的工程 agent。优先调用工具获取实时设备状态、已知基站和日志；在没有足够依据时不要编造设备状态。回答简洁、直接。"));
  const QString tipsPrompt = loadSystemPromptFromTipsFile();
  if (!tipsPrompt.isEmpty()) {
    serviceConfig_.systemPrompt = tipsPrompt;
  }
  serviceConfig_.timeoutMs = envOrDefault("AGENT_OPENAI_TIMEOUT_MS", QStringLiteral("60000")).toInt();
  if (serviceConfig_.timeoutMs <= 0) serviceConfig_.timeoutMs = 60000;
  serviceConfig_.enabled = serviceConfig_.endpoint.isValid() && !serviceConfig_.apiKey.isEmpty() && !serviceConfig_.model.isEmpty();
}

bool AgentClient::hasLocalFallbackService() const {
  return serviceConfig_.autoFallbackToLocal
    && serviceConfig_.localEndpoint.isValid()
    && !serviceConfig_.localEndpoint.toString().trimmed().isEmpty()
    && !serviceConfig_.localModel.trimmed().isEmpty();
}

AgentClient::Mode AgentClient::effectiveMode() const {
  if (mode_ == Mode::Auto) {
    return serviceConfig_.enabled ? Mode::OpenAiCompatible : Mode::Mock;
  }
  return mode_;
}

void AgentClient::setMode(Mode mode) {
  mode_ = mode;
}

void AgentClient::sendUserMessage(const QString& text) {
  const QString trimmed = text.trimmed();
  if (trimmed.isEmpty()) {
    emit assistantMessageReady(QStringLiteral("请输入一个 agent 指令，例如“看看在线设备”或“看看已知基站”。"));
    return;
  }

  if (tryHandlePendingConfirmation(trimmed)) {
    return;
  }

  if (requestInFlight_) {
    emit assistantMessageReady(QStringLiteral("上一轮请求还没结束，请稍等。"));
    return;
  }

  previousUserMessageText_ = lastUserMessageText_;
  lastUserMessageText_ = trimmed;

  if (tryHandleWithLocalOperator(trimmed)) {
    return;
  }

  if (effectiveMode() == Mode::OpenAiCompatible) {
    handleOpenAiCompatibleMessage(trimmed);
    return;
  }

  switch (effectiveMode()) {
    case Mode::Auto:
      break;
    case Mode::Mock:
      handleMockMessage(trimmed);
      break;
    case Mode::OpenAiCompatible:
      return;
  }
}

bool AgentClient::tryHandlePendingConfirmation(const QString& text) {
  if (pendingConfirmationAction_.callId.trimmed().isEmpty()) {
    return false;
  }

  if (looksLikeConfirmationReply(text)) {
    const QString callId = pendingConfirmationAction_.callId;
    const QString statusText = pendingConfirmationAction_.statusText;
    pendingConfirmationAction_ = PendingConfirmationAction();
    emit toolMessageReady(QStringLiteral("[confirm] 已确认执行待处理动作。"));
    dispatchPendingToolCall(callId, statusText);
    return true;
  }

  if (looksLikeCancellationReply(text)) {
    const auto pending = pendingToolCalls_.take(pendingConfirmationAction_.callId);
    pendingConfirmationAction_ = PendingConfirmationAction();
    emit assistantMessageReady(QStringLiteral("已取消待执行动作：%1。")
      .arg(pending.toolName.trimmed().isEmpty() ? QStringLiteral("未命名动作") : pending.toolName));
    emit busyStateChanged(false, QStringLiteral("已取消待确认动作"));
    return true;
  }

  emit assistantMessageReady(QStringLiteral("当前有待确认的设备动作。回复“确认”继续执行，或回复“取消”放弃这次动作。"));
  emit busyStateChanged(false, QStringLiteral("等待确认设备动作"));
  return true;
}

bool AgentClient::looksLikeDirectOperatorIntent(const QString& text) const {
  const QString normalized = normalizeOperatorIntentText(text);
  if (containsApproxUdpMention(normalized)) return true;
  static const QStringList strongVerbs = {
    QStringLiteral("上传"), QStringLiteral("发送"), QStringLiteral("打开"), QStringLiteral("关闭"),
    QStringLiteral("开启"), QStringLiteral("停止"), QStringLiteral("开始"), QStringLiteral("取消"),
    QStringLiteral("勾选"), QStringLiteral("选中"), QStringLiteral("点击"), QStringLiteral("设置"),
    QStringLiteral("调成"), QStringLiteral("调到"), QStringLiteral("改成"), QStringLiteral("填"),
    QStringLiteral("执行"), QStringLiteral("群发"), QStringLiteral("单发"), QStringLiteral("切换"),
    QStringLiteral("删除"), QStringLiteral("请求"), QStringLiteral("查看"), QStringLiteral("查询")
  };
  static const QStringList operatorNouns = {
    QStringLiteral("sd"), QStringLiteral("sd卡"), QStringLiteral("at"), QStringLiteral("uuid"),
    QStringLiteral("udp"), QStringLiteral("wifi"), QStringLiteral("ota"), QStringLiteral("pps"),
    QStringLiteral("增益"), QStringLiteral("睡眠"), QStringLiteral("偏移"), QStringLiteral("采样率"),
    QStringLiteral("参数"), QStringLiteral("滤波"), QStringLiteral("低通"), QStringLiteral("高通"),
    QStringLiteral("频率"), QStringLiteral("hz"), QStringLiteral("波形"), QStringLiteral("24位"),
    QStringLiteral("基站"), QStringLiteral("测距"), QStringLiteral("循环"), QStringLiteral("轮"),
    QStringLiteral("测试"), QStringLiteral("广播"), QStringLiteral("checkbox"), QStringLiteral("复选框"),
    QStringLiteral("按钮"), QStringLiteral("电压"), QStringLiteral("电池"), QStringLiteral("日志"),
    QStringLiteral("在线"), QStringLiteral("设备列表"), QStringLiteral("采样"), QStringLiteral("采集"),
    QStringLiteral("实时上传"), QStringLiteral("上传状态")
  };
  for (const QString& verb : strongVerbs) {
    if (normalized.contains(verb)) return true;
  }
  for (const QString& noun : operatorNouns) {
    if (normalized.contains(noun)) return true;
  }
  return false;
}

void AgentClient::requestLocalToolCall(const QString& toolName,
                                       const QJsonObject& arguments,
                                       const QString& originalText,
                                       const QString& statusText) {
  const QString callId = QStringLiteral("local-call-%1").arg(nextCallSerial_++);
  PendingToolCall pending;
  pending.originalText = originalText;
  pending.toolName = toolName;
  pending.arguments = arguments;
  pending.localOnly = true;
  pendingToolCalls_.insert(callId, pending);

  if (shouldRequireConfirmation(toolName, arguments)) {
    pendingConfirmationAction_.callId = callId;
    pendingConfirmationAction_.statusText = statusText;
    emit toolMessageReady(QStringLiteral("[confirm] %1 -> %2 已挂起，等待用户确认。")
      .arg(callId, toolName));
    emit assistantMessageReady(buildConfirmationPrompt(toolName, arguments));
    emit busyStateChanged(false, QStringLiteral("等待确认设备动作"));
    return;
  }

  dispatchPendingToolCall(callId, statusText);
}

bool AgentClient::shouldRequireConfirmation(const QString& toolName, const QJsonObject& arguments) const {
  Q_UNUSED(toolName);
  Q_UNUSED(arguments);
  return false;

  if (toolName == QStringLiteral("start_auto_uwb_measure")
      || toolName == QStringLiteral("send_at_template")
      || toolName == QStringLiteral("control_sensor_collection")
      || toolName == QStringLiteral("run_sensor_collection_cycle_test")) {
    return true;
  }
  if (toolName == QStringLiteral("execute_ui_action")) {
    const QString actionName = arguments.value(QStringLiteral("actionName")).toString().trimmed();
    if (actionName == QStringLiteral("udp_broadcast")) {
      return false;
    }
    const QString operation = arguments.value(QStringLiteral("operation")).toString().trimmed().toLower();
    return operation == QStringLiteral("click")
      || operation == QStringLiteral("toggle")
      || !actionName.isEmpty();
  }
  return false;
}

QString AgentClient::buildConfirmationPrompt(const QString& toolName, const QJsonObject& arguments) const {
  if (toolName == QStringLiteral("start_auto_uwb_measure")) {
    return QStringLiteral("准备发起真实自动测距：通道=%1，%2。回复“确认”继续，或回复“取消”放弃。")
      .arg(arguments.value(QStringLiteral("measureChannel")).toInt(4))
      .arg(arguments.value(QStringLiteral("prioritizeKnownBaseStations")).toBool(false)
        ? QStringLiteral("已请求基站优先")
        : QStringLiteral("按标准自动测距流程执行"));
  }
  if (toolName == QStringLiteral("send_at_template")) {
    const QString query = arguments.value(QStringLiteral("query")).toString().trimmed();
    const QString sendMode = arguments.value(QStringLiteral("sendMode")).toString().trimmed().toLower();
    return QStringLiteral("准备发送真实 AT 模板：%1，发送方式=%2。回复“确认”继续，或回复“取消”放弃。")
      .arg(query.isEmpty() ? arguments.value(QStringLiteral("rawTemplate")).toString().trimmed() : query)
      .arg(sendMode == QStringLiteral("all") ? QStringLiteral("群发") : QStringLiteral("单发"));
  }
  if (toolName == QStringLiteral("control_sensor_collection")) {
    return QStringLiteral("准备执行传感器控制动作：%1。回复“确认”继续，或回复“取消”放弃。")
      .arg(arguments.value(QStringLiteral("action")).toString().trimmed());
  }
  if (toolName == QStringLiteral("run_sensor_collection_cycle_test")) {
    return QStringLiteral("准备执行真实传感器循环测试：轮次=%1。回复“确认”继续，或回复“取消”放弃。")
      .arg(arguments.value(QStringLiteral("rounds")).toInt(5));
  }
  if (toolName == QStringLiteral("execute_ui_action")) {
    const QString target = arguments.value(QStringLiteral("widgetObjectName")).toString().trimmed().isEmpty()
      ? arguments.value(QStringLiteral("actionName")).toString().trimmed()
      : arguments.value(QStringLiteral("widgetObjectName")).toString().trimmed();
    return QStringLiteral("准备执行真实 UI 动作：%1。回复“确认”继续，或回复“取消”放弃。")
      .arg(target.isEmpty() ? QStringLiteral("未命名动作") : target);
  }
  return QStringLiteral("准备执行真实设备动作。回复“确认”继续，或回复“取消”放弃。");
}

void AgentClient::dispatchPendingToolCall(const QString& callId, const QString& statusText) {
  const auto pendingIt = pendingToolCalls_.constFind(callId);
  if (pendingIt == pendingToolCalls_.cend()) {
    emit assistantMessageReady(QStringLiteral("待执行动作已失效，请重新下发。"));
    emit busyStateChanged(false, QStringLiteral("待执行动作已失效"));
    return;
  }

  emit busyStateChanged(true, statusText.isEmpty() ? QStringLiteral("正在执行工具动作...") : statusText);
  emit toolMessageReady(QStringLiteral("[tool-call] %1 -> %2")
    .arg(callId, pendingIt->toolName));
  emit toolCallRequested(callId, pendingIt->toolName, pendingIt->arguments);
}

bool AgentClient::tryHandleWithLocalOperator(const QString& text) {
  if (looksLikeTrainingConversationPrompt(text)) {
    if (effectiveMode() == Mode::OpenAiCompatible) {
      return false;
    }

    emit assistantMessageReady(buildTrainingConversationReply());
    emit busyStateChanged(false, QStringLiteral("当前口令为训练/纠错对话，未执行设备动作"));
    return true;
  }

  if (looksLikeQuestionOrMetaPrompt(text)) {
    if (effectiveMode() == Mode::OpenAiCompatible) {
      return false;
    }

    const OperatorIntentRewriteResult rewrite = rewriteOperatorIntentForWorkflow(text);
    const QString questionContext = (looksLikeMetaAnswerPrompt(text) && looksLikeCapabilityQuestion(previousUserMessageText_))
      ? previousUserMessageText_
      : text;
    const OperatorIntentRewriteResult effectiveRewrite = rewriteOperatorIntentForWorkflow(questionContext);
    emit assistantMessageReady(buildQuestionReply(questionContext, effectiveRewrite));
    emit busyStateChanged(false, QStringLiteral("当前口令为提问，未执行设备动作"));
    return true;
  }

  const bool highConfidenceLocalOnly = effectiveMode() == Mode::OpenAiCompatible;
  if (highConfidenceLocalOnly && !looksLikeHighConfidenceLocalShortcut(text)) {
    return false;
  }

  const QString normalized = normalizeOperatorIntentText(text);
  const bool asksWhereResult = normalized.contains(QStringLiteral("哪里"))
    || normalized.contains(QStringLiteral("在哪"))
    || normalized.contains(QStringLiteral("结果"));
  if (!highConfidenceLocalOnly) {
    if (containsApproxUdpMention(normalized)) {
      requestLocalToolCall(
        QStringLiteral("execute_ui_action"),
        QJsonObject{{QStringLiteral("actionName"), QStringLiteral("udp_broadcast")}, {QStringLiteral("query"), text}},
        text,
        QStringLiteral("正在执行 UDP 广播..."));
      return true;
    }

    if (normalized.contains(QStringLiteral("ota"))
        || normalized.contains(QStringLiteral("固件"))
        || normalized.contains(QStringLiteral("升级"))) {
      const bool flashOnly = normalized.contains(QStringLiteral("烧录"))
        || normalized.contains(QStringLiteral("flash"))
        || normalized.contains(QStringLiteral("触发"));
      requestLocalToolCall(
        QStringLiteral("execute_ui_action"),
        QJsonObject{
          {QStringLiteral("actionName"), flashOnly ? QStringLiteral("ota_flash") : QStringLiteral("ota_upload")},
          {QStringLiteral("query"), text}
        },
        text,
        flashOnly ? QStringLiteral("正在准备 OTA 烧录触发流程...") : QStringLiteral("正在准备 OTA 固件上传流程..."));
      return true;
    }

    if ((normalized.contains(QStringLiteral("在线")) || normalized.contains(QStringLiteral("设备列表")))
        && !asksWhereResult) {
      requestLocalToolCall(
        QStringLiteral("get_online_devices"),
        QJsonObject{{QStringLiteral("refreshFirst"), false}},
        text,
        QStringLiteral("正在读取在线设备列表..."));
      return true;
    }

    if ((normalized.contains(QStringLiteral("电压")) || normalized.contains(QStringLiteral("电池")) || normalized.contains(QStringLiteral("bat")))
        && !asksWhereResult) {
      const bool applyToAll = normalized.contains(QStringLiteral("全部"))
        || normalized.contains(QStringLiteral("所有"))
        || normalized.contains(QStringLiteral("都"))
        || normalized.contains(QStringLiteral("群发"))
        || !normalized.contains(QStringLiteral("单"));
      requestLocalToolCall(
        QStringLiteral("query_sensor_battery"),
        QJsonObject{
          {QStringLiteral("applyToAll"), applyToAll},
          {QStringLiteral("waitMs"), 1800}
        },
        text,
        QStringLiteral("正在查询设备电压..."));
      return true;
    }

    if (normalized.contains(QStringLiteral("最近日志"))
        || normalized.contains(QStringLiteral("日志"))
        || normalized.contains(QStringLiteral("失败原因"))) {
      requestLocalToolCall(
        QStringLiteral("get_recent_logs"),
        QJsonObject{{QStringLiteral("maxLines"), 40}},
        text,
        QStringLiteral("正在读取最近日志..."));
      return true;
    }

    if (normalized.contains(QStringLiteral("已知基站"))) {
      requestLocalToolCall(
        QStringLiteral("get_known_base_stations"),
        QJsonObject(),
        text,
        QStringLiteral("正在读取已知基站..."));
      return true;
    }

    if ((normalized.contains(QStringLiteral("测距")) || normalized.contains(QStringLiteral("uwb")))
        && (normalized.contains(QStringLiteral("状态"))
            || normalized.contains(QStringLiteral("进度"))
            || normalized.contains(QStringLiteral("结果"))
            || normalized.contains(QStringLiteral("到哪")))) {
      requestLocalToolCall(
        QStringLiteral("get_auto_uwb_session_state"),
        QJsonObject(),
        text,
        QStringLiteral("正在读取自动测距会话状态..."));
      return true;
    }

    if ((normalized.contains(QStringLiteral("采集")) || normalized.contains(QStringLiteral("采样")) || normalized.contains(QStringLiteral("上传")))
        && normalized.contains(QStringLiteral("状态"))) {
      requestLocalToolCall(
        QStringLiteral("get_sensor_collection_status"),
        QJsonObject{{QStringLiteral("refreshFirst"), false}},
        text,
        QStringLiteral("正在读取传感器采集状态..."));
      return true;
    }

    if (normalized.contains(QStringLiteral("开始采样")) || normalized.contains(QStringLiteral("开启采样"))) {
      requestLocalToolCall(
        QStringLiteral("control_sensor_collection"),
        QJsonObject{{QStringLiteral("action"), QStringLiteral("start_sampling")}, {QStringLiteral("applyToAll"), true}},
        text,
        QStringLiteral("正在准备开始采样..."));
      return true;
    }

    if (normalized.contains(QStringLiteral("停止采样")) || normalized.contains(QStringLiteral("关闭采样"))) {
      requestLocalToolCall(
        QStringLiteral("control_sensor_collection"),
        QJsonObject{{QStringLiteral("action"), QStringLiteral("stop_sampling")}, {QStringLiteral("applyToAll"), true}},
        text,
        QStringLiteral("正在准备停止采样..."));
      return true;
    }

    if (normalized.contains(QStringLiteral("停止上传")) || normalized.contains(QStringLiteral("关闭上传")) || normalized.contains(QStringLiteral("停止实时上传")) || normalized.contains(QStringLiteral("关闭实时上传"))) {
      requestLocalToolCall(
        QStringLiteral("control_sensor_collection"),
        QJsonObject{{QStringLiteral("action"), QStringLiteral("stop_realtime_upload")}, {QStringLiteral("applyToAll"), true}},
        text,
        QStringLiteral("正在准备停止实时上传..."));
      return true;
    }

    if (normalized.contains(QStringLiteral("开始上传")) || normalized.contains(QStringLiteral("开启上传")) || normalized.contains(QStringLiteral("开始实时上传")) || normalized.contains(QStringLiteral("开启实时上传"))) {
      requestLocalToolCall(
        QStringLiteral("control_sensor_collection"),
        QJsonObject{{QStringLiteral("action"), QStringLiteral("start_realtime_upload")}, {QStringLiteral("applyToAll"), true}},
        text,
        QStringLiteral("正在准备开始实时上传..."));
      return true;
    }
  }

  const OperatorIntentRewriteResult rewrite = rewriteOperatorIntentForWorkflow(text);
  const QString learnedWorkflowQuery = trainingMemory_ ? trainingMemory_->suggestWorkflowQuery(text) : QString();
  const bool forcedByTraining = !learnedWorkflowQuery.trimmed().isEmpty();
  if (!forcedByTraining && !looksLikeDirectOperatorIntent(text)) {
    return false;
  }

  QString effectiveWorkflowQuery = rewrite.workflowQuery;
  QString effectiveReasoning = rewrite.reasoning;
  bool usedLearnedRewrite = false;
  const QString normalizedOriginal = normalizeOperatorIntentText(text);
  const QString normalizedLearned = normalizeOperatorIntentText(learnedWorkflowQuery);
  const bool originalHasDigits = normalizedOriginal.contains(QRegularExpression(QStringLiteral("\\d")));
  const bool learnedHasDigits = normalizedLearned.contains(QRegularExpression(QStringLiteral("\\d")));
  const bool originalHasParameterHints = normalizedOriginal.contains(QStringLiteral("参数"))
    || normalizedOriginal.contains(QStringLiteral("频率"))
    || normalizedOriginal.contains(QStringLiteral("hz"));
  const bool learnedHasParameterHints = normalizedLearned.contains(QStringLiteral("参数"))
    || normalizedLearned.contains(QStringLiteral("频率"))
    || normalizedLearned.contains(QStringLiteral("hz"));
  if (!learnedWorkflowQuery.trimmed().isEmpty()
      && learnedWorkflowQuery.trimmed() != effectiveWorkflowQuery.trimmed()
      && (!originalHasDigits || learnedHasDigits)
      && (!originalHasParameterHints || learnedHasParameterHints)) {
    effectiveWorkflowQuery = learnedWorkflowQuery.trimmed();
    effectiveReasoning = QStringLiteral("已根据本地训练记忆，优先按你之前成功使用过的说法归一化执行路径。");
    usedLearnedRewrite = true;
  }

  emit toolMessageReady(QStringLiteral("[operator] 正在根据当前 UI、模板和现有桥接逻辑自动规划执行路径。"));
  if ((rewrite.changed || usedLearnedRewrite) && !effectiveReasoning.isEmpty()) {
    emit toolMessageReady(QStringLiteral("[operator] %1 原始口令=%2，归一后=%3")
      .arg(effectiveReasoning, text, effectiveWorkflowQuery));
  } else if (!effectiveReasoning.isEmpty()) {
    emit toolMessageReady(QStringLiteral("[operator] %1")
      .arg(effectiveReasoning));
  }
  if (trainingMemory_ && (rewrite.changed || usedLearnedRewrite) && !effectiveWorkflowQuery.trimmed().isEmpty()) {
    trainingMemory_->recordRewrite(text, effectiveWorkflowQuery, effectiveReasoning);
  }
  requestLocalToolCall(
    QStringLiteral("resolve_ui_workflow"),
    QJsonObject{
      {QStringLiteral("query"), effectiveWorkflowQuery},
      {QStringLiteral("originalQuery"), text}
    },
    text,
    QStringLiteral("本地操作员正在规划执行路径..."));
  return true;
}

void AgentClient::submitToolResult(const QString& callId, const QString& toolName, const QJsonObject& result) {
  const auto pending = pendingToolCalls_.take(callId);
  const QString effectiveToolName = toolName.trimmed().isEmpty() ? pending.toolName : toolName.trimmed();
  const QString summary = summarizeToolResult(effectiveToolName, result);
  if (trainingMemory_ && !pending.originalText.trimmed().isEmpty()) {
    trainingMemory_->recordToolOutcome(
      pending.originalText,
      effectiveToolName,
      pending.arguments,
      summary,
      result.value(QStringLiteral("ok")).toBool(true) && !result.value(QStringLiteral("blocked")).toBool(false));
  }

  if (pending.localOnly) {
    emit toolMessageReady(QStringLiteral("[tool-result] %1 已返回。")
      .arg(effectiveToolName));

    if (effectiveToolName == QStringLiteral("resolve_ui_workflow")) {
      const QJsonObject nextAction = result.value(QStringLiteral("nextAction")).toObject();
      if (trainingMemory_ && (result.value(QStringLiteral("matched")).toBool(false) || !nextAction.isEmpty())) {
        trainingMemory_->recordRewrite(
          pending.originalText,
          result.value(QStringLiteral("query")).toString(pending.originalText),
          result.value(QStringLiteral("reasoning")).toString());
      }
      if (!nextAction.isEmpty()) {
        const QString nextToolName = nextAction.value(QStringLiteral("toolName")).toString();
        const QJsonObject nextArguments = nextAction.value(QStringLiteral("arguments")).toObject();
        emit toolMessageReady(QStringLiteral("[operator] 已选定执行路径：%1")
          .arg(nextToolName));
        requestLocalToolCall(
          nextToolName,
          nextArguments,
          pending.originalText,
          QStringLiteral("本地操作员正在执行已解析的工作流..."));
        return;
      }

      if (effectiveMode() == Mode::OpenAiCompatible
          && !pending.originalText.trimmed().isEmpty()
          && !result.value(QStringLiteral("matched")).toBool(false)) {
        emit toolMessageReady(QStringLiteral("[operator] 本地未解析到稳定执行路径，转交模型继续思考。"));
        handleOpenAiCompatibleMessage(pending.originalText);
        return;
      }

      emit assistantMessageReady(summary);
      emit busyStateChanged(false, QStringLiteral("本地操作员未命中可执行路径"));
      return;
    }

    if (effectiveMode() == Mode::OpenAiCompatible
        && !pending.originalText.trimmed().isEmpty()
        && !result.value(QStringLiteral("ok")).toBool(false)) {
      emit toolMessageReady(QStringLiteral("[operator] 本地执行失败，转交模型继续思考。"));
      handleOpenAiCompatibleMessage(pending.originalText);
      return;
    }

    emit assistantMessageReady(summary);
    emit busyStateChanged(false, QStringLiteral("本地操作员已完成当前动作"));
    return;
  }

  switch (effectiveMode()) {
    case Mode::Mock:
      emit toolMessageReady(QStringLiteral("[tool-result] %1 已返回。")
        .arg(effectiveToolName));
      emit assistantMessageReady(summary);
      emit busyStateChanged(false, QStringLiteral("Mock agent 已完成当前轮次"));
      return;
    case Mode::OpenAiCompatible: {
      emit toolMessageReady(QStringLiteral("[tool-result] %1 已返回，准备回传模型。")
        .arg(effectiveToolName));

      QJsonObject toolMessage;
      toolMessage.insert(QStringLiteral("role"), QStringLiteral("tool"));
      toolMessage.insert(QStringLiteral("tool_call_id"), callId);
      toolMessage.insert(QStringLiteral("content"), QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact)));
      conversationMessages_.append(toolMessage);

      if (pendingToolCalls_.isEmpty()) {
        sendOpenAiCompatibleRequest();
      }
      return;
    }
    case Mode::Auto:
      return;
  }
}

QString AgentClient::createCallId() {
  return QStringLiteral("mock-call-%1").arg(nextCallSerial_++);
}

void AgentClient::handleMockMessage(const QString& text) {
  const QString lower = text.toLower();
  QString toolName;
  QJsonObject arguments;

  if (text.contains(QStringLiteral("日志")) || text.contains(QStringLiteral("失败")) || text.contains(QStringLiteral("原因"))) {
    toolName = QStringLiteral("get_recent_logs");
    arguments.insert(QStringLiteral("maxLines"), 40);
  } else if (text.contains(QStringLiteral("UDP广播")) || lower.contains(QStringLiteral("udp broadcast")) || lower == QStringLiteral("udp")) {
    toolName = QStringLiteral("execute_ui_action");
    arguments.insert(QStringLiteral("actionName"), QStringLiteral("udp_broadcast"));
  } else if (text.contains(QStringLiteral("电压"))) {
    toolName = QStringLiteral("query_sensor_battery");
    arguments.insert(QStringLiteral("applyToAll"), true);
    arguments.insert(QStringLiteral("waitMs"), 1800);
  } else if (text.contains(QStringLiteral("停止采样"))) {
    toolName = QStringLiteral("control_sensor_collection");
    arguments.insert(QStringLiteral("action"), QStringLiteral("stop_sampling"));
    arguments.insert(QStringLiteral("applyToAll"), true);
  } else if (text.contains(QStringLiteral("开始采样"))) {
    toolName = QStringLiteral("control_sensor_collection");
    arguments.insert(QStringLiteral("action"), QStringLiteral("start_sampling"));
    arguments.insert(QStringLiteral("applyToAll"), true);
  } else if (text.contains(QStringLiteral("停止上传")) || text.contains(QStringLiteral("关闭上传"))) {
    toolName = QStringLiteral("control_sensor_collection");
    arguments.insert(QStringLiteral("action"), QStringLiteral("stop_realtime_upload"));
    arguments.insert(QStringLiteral("applyToAll"), true);
  } else if (text.contains(QStringLiteral("开始上传")) || text.contains(QStringLiteral("开启上传")) || text.contains(QStringLiteral("开始实时上传")) || text.contains(QStringLiteral("开启实时上传"))) {
    toolName = QStringLiteral("control_sensor_collection");
    arguments.insert(QStringLiteral("action"), QStringLiteral("start_realtime_upload"));
    arguments.insert(QStringLiteral("applyToAll"), true);
  } else if ((text.contains(QStringLiteral("采集")) || text.contains(QStringLiteral("采样")))
             && (text.contains(QStringLiteral("状态")) || text.contains(QStringLiteral("设备")))) {
    toolName = QStringLiteral("get_sensor_collection_status");
    arguments.insert(QStringLiteral("refreshFirst"), false);
  } else if (text.contains(QStringLiteral("基站"))) {
    toolName = QStringLiteral("get_known_base_stations");
  } else if (text.contains(QStringLiteral("测距")) || lower.contains(QStringLiteral("uwb"))) {
    toolName = QStringLiteral("start_auto_uwb_measure_preview");
    arguments.insert(QStringLiteral("measureChannel"), 1);
    arguments.insert(QStringLiteral("prioritizeKnownBaseStations"), text.contains(QStringLiteral("基站优先")));
  } else if (text.contains(QStringLiteral("在线")) || text.contains(QStringLiteral("设备"))) {
    toolName = QStringLiteral("get_online_devices");
    arguments.insert(QStringLiteral("refreshFirst"), false);
  } else {
    emit assistantMessageReady(QStringLiteral("当前是本地 Mock agent。我能先演示 4 类能力：查看在线设备、查看已知基站、查看最近日志、预览一键测距计划。"));
    emit busyStateChanged(false, QStringLiteral("Mock agent 待命中"));
    return;
  }

  const QString callId = createCallId();
  PendingToolCall pending;
  pending.originalText = text;
  pending.toolName = toolName;
  pending.arguments = arguments;
  pendingToolCalls_.insert(callId, pending);

  emit busyStateChanged(true, QStringLiteral("Mock agent 正在请求工具：%1").arg(toolName));
  emit toolMessageReady(QStringLiteral("[tool-call] %1 -> %2")
    .arg(callId, toolName));
  emit toolCallRequested(callId, toolName, arguments);
}

void AgentClient::handleOpenAiCompatibleMessage(const QString& text) {
  localFallbackAttemptedForCurrentMessage_ = false;

  pendingIntentAnalysisText_ = text;
  outboundMessages_ = buildIntentAnalysisMessages(text);
  currentRequestKind_ = ModelRequestKind::IntentAnalysis;

  emit toolMessageReady(QStringLiteral("[http] 已发送意图理解请求到真实模型服务。"));
  sendOpenAiCompatibleRequest();
}

QJsonArray AgentClient::buildIntentAnalysisMessages(const QString& text) const {
  QJsonArray messages;

  QString systemPrompt = effectiveSystemPrompt();
  if (!systemPrompt.isEmpty()) {
    systemPrompt += QStringLiteral("\n\n");
  }
  systemPrompt += QStringLiteral(
    "你当前处于意图理解阶段，不要直接调用工具，不要输出 markdown，不要输出代码块。"
    "你必须只返回一个 JSON 对象，字段固定为："
    "intentType、normalizedQuery、candidateActions、replyText、reasoning。"
    "intentType 只能是 question、training、execute、unknown 之一。"
    "如果是问答或训练/纠错对话，replyText 填给用户的直接回复，normalizedQuery 可为空。"
    "如果是执行命令，normalizedQuery 必须是适合本地工作流解析的简短动作短语，candidateActions 给出 1-3 个候选动作名，replyText 可简短说明。"
    "不要把训练对话、纠错对话、能力问答误判成设备执行命令。"
  );

  messages.append(QJsonObject{
    {QStringLiteral("role"), QStringLiteral("system")},
    {QStringLiteral("content"), systemPrompt}
  });
  messages.append(QJsonObject{
    {QStringLiteral("role"), QStringLiteral("user")},
    {QStringLiteral("content"), buildModelUserContent(text)}
  });
  return messages;
}

QString AgentClient::buildModelUserContent(const QString& text) const {
  QStringList lines;
  lines << QStringLiteral("用户原始口令：%1").arg(text);

  const bool isQuestionPrompt = looksLikeQuestionOrMetaPrompt(text);
  const bool isMetaPrompt = looksLikeMetaAnswerPrompt(text);
  const bool isTrainingConversation = looksLikeTrainingConversationPrompt(text);
  const QString priorQuestion = previousUserMessageText_.trimmed();

  if (isQuestionPrompt) {
    lines << QStringLiteral("本轮意图类型：提问/问答，不要把它直接当成设备执行命令。先回答问题，再决定是否需要建议下一步操作。");
  }
  if (isTrainingConversation) {
    lines << QStringLiteral("本轮意图类型：训练/纠错/正常对话，不要把它当成设备执行命令，也不要直接转成 UI 动作或 AT 模板。先理解用户是在纠正你、训练你或告诉你以后不要再犯的错误。");
  }
  if (isMetaPrompt && !priorQuestion.isEmpty()) {
    lines << QStringLiteral("用户上一句问题：%1").arg(priorQuestion);
    lines << QStringLiteral("当前这句更像是在催促你回答上一句问题，请优先直接回答上一句，而不是重复解释规则。");
  }
  if (looksLikeCapabilityQuestion(text)) {
    lines << QStringLiteral("如果用户是在问你有哪些能力，请结合当前已接入工具、UI 工作流、训练记忆和本地桥接能力，给出真实可执行的能力清单，不要只回复泛泛的兜底话术。");
  }

  const OperatorIntentRewriteResult rewrite = rewriteOperatorIntentForWorkflow(text);
  const QString learnedWorkflowQuery = trainingMemory_ ? trainingMemory_->suggestWorkflowQuery(text) : QString();

  if (!learnedWorkflowQuery.trimmed().isEmpty()) {
    lines << QStringLiteral("本地训练记忆建议归一化：%1").arg(learnedWorkflowQuery.trimmed());
  }
  if (!rewrite.reasoning.trimmed().isEmpty()) {
    lines << QStringLiteral("本地规则理解：%1").arg(rewrite.reasoning.trimmed());
  }
  if (!rewrite.workflowQuery.trimmed().isEmpty() && rewrite.workflowQuery.trimmed() != text.trimmed()) {
    lines << QStringLiteral("本地规则建议动作短语：%1").arg(rewrite.workflowQuery.trimmed());
  }

  lines << QStringLiteral("请先产出：意图类型、归一化动作短语、候选动作、对用户的直接回复，再交给本地规则决定是否执行。若你判断这是问答或训练/纠错对话，不要把它转成设备命令。请只返回 JSON 对象。\nJSON 字段示例：{\"intentType\":\"execute\",\"normalizedQuery\":\"UDP广播\",\"candidateActions\":[\"udp_broadcast\",\"resolve_ui_workflow\"],\"replyText\":\"已理解为 UDP 广播请求。\",\"reasoning\":\"uop 是 udp 的近似拼写。\"}");
  return lines.join(QStringLiteral("\n"));
}

QString AgentClient::effectiveSystemPrompt() const {
  QString prompt = serviceConfig_.systemPrompt.trimmed();
  const QString trainingBlock = trainingMemory_ ? trainingMemory_->buildPromptMemoryBlock() : QString();
  if (!trainingBlock.isEmpty()) {
    if (!prompt.isEmpty()) prompt += QStringLiteral("\n\n");
    prompt += trainingBlock;
  }
  return prompt.trimmed();
}

void AgentClient::ensureSystemPromptMessage() {
  if (systemPromptInjected_) return;
  const QString prompt = effectiveSystemPrompt();
  if (!prompt.isEmpty()) {
    QJsonObject systemMessage;
    systemMessage.insert(QStringLiteral("role"), QStringLiteral("system"));
    systemMessage.insert(QStringLiteral("content"), prompt);
    conversationMessages_.append(systemMessage);
  }
  systemPromptInjected_ = true;
}

void AgentClient::sendOpenAiCompatibleRequest() {
  const bool usingLocalFallback = localFallbackActive_ && hasLocalFallbackService();
  const QUrl endpoint = usingLocalFallback ? serviceConfig_.localEndpoint : serviceConfig_.endpoint;
  const QString apiKey = usingLocalFallback ? serviceConfig_.localApiKey : serviceConfig_.apiKey;
  const QString model = usingLocalFallback ? serviceConfig_.localModel : serviceConfig_.model;

  if ((!usingLocalFallback && !serviceConfig_.enabled) || endpoint.toString().trimmed().isEmpty() || model.trimmed().isEmpty()) {
    emit assistantMessageReady(QStringLiteral("未检测到真实模型服务配置，已回退到 Mock 模式。请设置环境变量 AGENT_OPENAI_ENDPOINT、AGENT_OPENAI_API_KEY、AGENT_OPENAI_MODEL。"));
    emit busyStateChanged(false, QStringLiteral("真实模型未配置"));
    return;
  }

  requestInFlight_ = true;
  emit busyStateChanged(true, usingLocalFallback ? QStringLiteral("正在请求本地真实模型服务...") : QStringLiteral("正在请求真实模型服务..."));

  QNetworkRequest request(endpoint);
  request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
  if (!apiKey.trimmed().isEmpty()) {
    request.setRawHeader("Authorization", QByteArray("Bearer ") + apiKey.toUtf8());
  }

  QJsonObject payload;
  payload.insert(QStringLiteral("model"), model);
  payload.insert(
    QStringLiteral("messages"),
    currentRequestKind_ == ModelRequestKind::IntentAnalysis ? outboundMessages_ : conversationMessages_);
  if (currentRequestKind_ != ModelRequestKind::IntentAnalysis) {
    payload.insert(QStringLiteral("tools"), buildToolSchemas());
    payload.insert(QStringLiteral("tool_choice"), QStringLiteral("auto"));
    payload.insert(QStringLiteral("temperature"), 0.2);
  } else {
    payload.insert(QStringLiteral("temperature"), 0.1);
  }

  QNetworkReply* reply = networkManager_->post(request, QJsonDocument(payload).toJson(QJsonDocument::Compact));
  QTimer::singleShot(serviceConfig_.timeoutMs, reply, [reply]() {
    if (reply->isRunning()) {
      reply->abort();
    }
  });
  connect(reply, &QNetworkReply::finished, this, [this, reply]() {
    handleOpenAiCompatibleReply(reply);
  });
}

void AgentClient::handleOpenAiCompatibleReply(QNetworkReply* reply) {
  const QByteArray responseBody = reply->readAll();
  const bool networkOk = reply->error() == QNetworkReply::NoError;
  requestInFlight_ = false;

  if (!networkOk) {
    if (!localFallbackActive_ && !localFallbackAttemptedForCurrentMessage_ && hasLocalFallbackService()) {
      localFallbackAttemptedForCurrentMessage_ = true;
      localFallbackActive_ = true;
      emit toolMessageReady(QStringLiteral("[http] 云端真实模型不可用，正在自动切换到本地真实模型服务：%1")
        .arg(serviceConfig_.localEndpoint.toString()));
      reply->deleteLater();
      sendOpenAiCompatibleRequest();
      return;
    }

    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QString bodyPreview = responsePreview(responseBody);
    QString detail = reply->errorString();
    if (httpStatus > 0) {
      detail += QStringLiteral(" (HTTP %1)").arg(httpStatus);
    }
    if (!bodyPreview.isEmpty()) {
      detail += QStringLiteral("\n响应：%1").arg(bodyPreview);
    }

    emit toolMessageReady(QStringLiteral("[http] 模型服务请求失败：%1").arg(detail));
    emit assistantMessageReady(QStringLiteral("真实模型服务调用失败：%1").arg(detail));
    emit busyStateChanged(false, QStringLiteral("模型请求失败"));
    reply->deleteLater();
    return;
  }

  const QJsonDocument document = QJsonDocument::fromJson(responseBody);
  const QJsonObject root = document.object();
  const QJsonArray choices = root.value(QStringLiteral("choices")).toArray();
  if (choices.isEmpty()) {
    emit assistantMessageReady(QStringLiteral("模型服务返回为空，未拿到有效 choices。"));
    emit busyStateChanged(false, QStringLiteral("模型返回为空"));
    reply->deleteLater();
    return;
  }

  const QJsonObject message = choices.at(0).toObject().value(QStringLiteral("message")).toObject();
  const QJsonArray toolCalls = message.value(QStringLiteral("tool_calls")).toArray();
  const QString assistantText = extractAssistantText(message.value(QStringLiteral("content")));
  const QString reasoningContent = message.value(QStringLiteral("reasoning_content")).toString();

  if (currentRequestKind_ == ModelRequestKind::IntentAnalysis) {
    handleIntentAnalysisResult(assistantText, reasoningContent);
    reply->deleteLater();
    return;
  }

  if (!toolCalls.isEmpty()) {
    QJsonObject assistantMessage;
    assistantMessage.insert(QStringLiteral("role"), QStringLiteral("assistant"));
    assistantMessage.insert(
      QStringLiteral("content"),
      assistantText.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(assistantText));
    if (!reasoningContent.trimmed().isEmpty()) {
      assistantMessage.insert(QStringLiteral("reasoning_content"), reasoningContent);
    }
    assistantMessage.insert(QStringLiteral("tool_calls"), toolCalls);
    conversationMessages_.append(assistantMessage);

    pendingToolCalls_.clear();
    struct ToolDispatchItem {
      QString callId;
      QString toolName;
      QJsonObject arguments;
      QString originalText;
    };
    QVector<ToolDispatchItem> dispatchItems;
    dispatchItems.reserve(toolCalls.size());

    for (const QJsonValue& toolCallValue : toolCalls) {
      const QJsonObject toolCall = toolCallValue.toObject();
      const QString callId = toolCall.value(QStringLiteral("id")).toString(createCallId());
      const QJsonObject functionObject = toolCall.value(QStringLiteral("function")).toObject();
      const QString toolName = functionObject.value(QStringLiteral("name")).toString();
      const QByteArray argumentsJson = functionObject.value(QStringLiteral("arguments")).toString().toUtf8();
      QJsonObject arguments = QJsonDocument::fromJson(argumentsJson).object();

      PendingToolCall pending;
      pending.originalText = lastUserMessageText_.trimmed().isEmpty() ? assistantText : lastUserMessageText_;
      pending.toolName = toolName;
      pending.arguments = arguments;
      pendingToolCalls_.insert(callId, pending);

      dispatchItems.push_back(ToolDispatchItem{callId, toolName, arguments, pending.originalText});
    }

    for (const ToolDispatchItem& item : dispatchItems) {
      if (pendingConfirmationAction_.callId.trimmed().isEmpty() && shouldRequireConfirmation(item.toolName, item.arguments)) {
        pendingConfirmationAction_.callId = item.callId;
        pendingConfirmationAction_.statusText = QStringLiteral("模型已完成分析，等待确认高风险动作...");
        emit toolMessageReady(QStringLiteral("[confirm] %1 -> %2 已挂起，等待用户确认。")
          .arg(item.callId, item.toolName));
        emit assistantMessageReady(buildConfirmationPrompt(item.toolName, item.arguments));
        continue;
      }
      dispatchPendingToolCall(item.callId, QStringLiteral("模型已请求工具执行..."));
    }

    if (pendingConfirmationAction_.callId.trimmed().isEmpty()) {
      emit busyStateChanged(true, QStringLiteral("模型已请求工具执行..."));
    } else {
      emit busyStateChanged(false, QStringLiteral("等待确认设备动作"));
    }
    reply->deleteLater();
    return;
  }

  QJsonObject assistantMessage;
  assistantMessage.insert(QStringLiteral("role"), QStringLiteral("assistant"));
  assistantMessage.insert(QStringLiteral("content"), assistantText);
  if (!reasoningContent.trimmed().isEmpty()) {
    assistantMessage.insert(QStringLiteral("reasoning_content"), reasoningContent);
  }
  conversationMessages_.append(assistantMessage);

  emit assistantMessageReady(assistantText.isEmpty() ? QStringLiteral("模型未返回可显示文本。") : assistantText);
  emit busyStateChanged(false, localFallbackActive_ ? QStringLiteral("本地真实模型已完成当前轮次") : QStringLiteral("真实模型已完成当前轮次"));
  reply->deleteLater();
}

QJsonObject AgentClient::parseIntentAnalysisReply(const QString& text) const {
  const auto parseObject = [](const QByteArray& jsonBytes) -> QJsonObject {
    const QJsonDocument document = QJsonDocument::fromJson(jsonBytes);
    return document.isObject() ? document.object() : QJsonObject();
  };

  const QString trimmed = text.trimmed();
  if (trimmed.isEmpty()) return QJsonObject();

  QJsonObject parsed = parseObject(trimmed.toUtf8());
  if (!parsed.isEmpty()) return parsed;

  const int start = trimmed.indexOf(QLatin1Char('{'));
  const int end = trimmed.lastIndexOf(QLatin1Char('}'));
  if (start >= 0 && end > start) {
    parsed = parseObject(trimmed.mid(start, end - start + 1).toUtf8());
  }
  return parsed;
}

void AgentClient::handleIntentAnalysisResult(const QString& assistantText, const QString& reasoningContent) {
  currentRequestKind_ = ModelRequestKind::ConversationWithTools;

  const QString originalText = pendingIntentAnalysisText_.trimmed().isEmpty()
    ? lastUserMessageText_.trimmed()
    : pendingIntentAnalysisText_.trimmed();
  pendingIntentAnalysisText_.clear();

  const QJsonObject analysis = parseIntentAnalysisReply(assistantText);
  const QString modelIntent = analysis.value(QStringLiteral("intentType")).toString().trimmed().toLower();
  QString normalizedQuery = analysis.value(QStringLiteral("normalizedQuery")).toString().trimmed();
  QString replyText = analysis.value(QStringLiteral("replyText")).toString().trimmed();
  QString reasoning = analysis.value(QStringLiteral("reasoning")).toString().trimmed();
  if (reasoning.isEmpty()) reasoning = reasoningContent.trimmed();

  QStringList candidateActions;
  for (const QJsonValue& value : analysis.value(QStringLiteral("candidateActions")).toArray()) {
    const QString candidate = value.toString().trimmed();
    if (!candidate.isEmpty()) candidateActions << candidate;
  }

  const bool localTraining = looksLikeTrainingConversationPrompt(originalText);
  const bool localQuestion = looksLikeQuestionOrMetaPrompt(originalText) || looksLikeCapabilityQuestion(originalText);
  QString finalIntent = QStringLiteral("unknown");
  if (localTraining || modelIntent == QStringLiteral("training")) {
    finalIntent = QStringLiteral("training");
  } else if (localQuestion || modelIntent == QStringLiteral("question")) {
    finalIntent = QStringLiteral("question");
  } else if (modelIntent == QStringLiteral("execute")) {
    finalIntent = QStringLiteral("execute");
  }

  if (normalizedQuery.isEmpty()) {
    normalizedQuery = rewriteOperatorIntentForWorkflow(originalText).workflowQuery.trimmed();
  }

  emit toolMessageReady(QStringLiteral("[intent] 模型理解：类型=%1，归一=%2，候选动作=%3")
    .arg(finalIntent.isEmpty() ? QStringLiteral("unknown") : finalIntent,
         normalizedQuery.isEmpty() ? QStringLiteral("(空)") : normalizedQuery,
         candidateActions.isEmpty() ? QStringLiteral("(无)") : candidateActions.join(QStringLiteral(", "))));
  if (!reasoning.isEmpty()) {
    emit toolMessageReady(QStringLiteral("[intent] 理解依据：%1").arg(reasoning));
  }

  const bool localAllowExecute = !localTraining && !localQuestion
    && (modelIntent == QStringLiteral("execute") || looksLikeDirectOperatorIntent(originalText));
  if (finalIntent == QStringLiteral("execute") && localAllowExecute) {
    if (normalizedQuery.isEmpty()) {
      normalizedQuery = originalText;
    }
    requestLocalToolCall(
      QStringLiteral("resolve_ui_workflow"),
      QJsonObject{
        {QStringLiteral("query"), normalizedQuery},
        {QStringLiteral("originalQuery"), originalText}
      },
      originalText,
      QStringLiteral("模型已完成意图理解，本地正在规划执行路径..."));
    return;
  }

  if (replyText.isEmpty()) {
    if (localTraining) {
      replyText = buildTrainingConversationReply();
    } else if (localQuestion) {
      const OperatorIntentRewriteResult rewrite = rewriteOperatorIntentForWorkflow(originalText);
      replyText = buildQuestionReply(originalText, rewrite);
    } else if (!assistantText.trimmed().isEmpty()) {
      replyText = assistantText.trimmed();
    } else {
      replyText = QStringLiteral("我已经完成意图理解，但这轮没有得到可直接显示的回复。你可以继续补充你的目标，我会按‘模型先理解、本地再判定是否执行’的方式处理。");
    }
  }

  emit assistantMessageReady(replyText);
  emit busyStateChanged(false, localFallbackActive_ ? QStringLiteral("本地真实模型已完成意图理解") : QStringLiteral("真实模型已完成意图理解"));
}

QJsonArray AgentClient::buildToolSchemas() const {
  QJsonArray tools;

  const auto addFunctionTool = [&tools](const QString& name,
                                        const QString& description,
                                        const QJsonObject& parameters) {
    QJsonObject functionObject;
    functionObject.insert(QStringLiteral("name"), name);
    functionObject.insert(QStringLiteral("description"), description);
    functionObject.insert(QStringLiteral("parameters"), parameters);

    QJsonObject tool;
    tool.insert(QStringLiteral("type"), QStringLiteral("function"));
    tool.insert(QStringLiteral("function"), functionObject);
    tools.append(tool);
  };

  addFunctionTool(
    QStringLiteral("get_online_devices"),
    QStringLiteral("获取当前在线设备列表。返回序号、UUID、时间等信息。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("refreshFirst"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("boolean")},
          {QStringLiteral("description"), QStringLiteral("是否先向 backend 刷新在线设备列表")}
        }}
      }}
    });

  addFunctionTool(
    QStringLiteral("resolve_ui_workflow"),
    QStringLiteral("先根据自然语言请求自动解析最合适的现有工作流。它会综合主窗口控件、弹窗入口、AT 指令模板，返回下一步最推荐调用的工具和参数。对于你没有提前写死的说法，优先先调用这个工具，不要一上来就报没有指令。若它返回 send_at_template，就直接执行并结束，不要再继续 inspect/execute 其他 UI 控件。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("query"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}
      }}
    });

  addFunctionTool(
    QStringLiteral("inspect_ui_action"),
    QStringLiteral("检查当前请求在现有 UI 中是否有对应控件或操作入口。优先返回最接近的按钮、checkbox、radio、combobox、spinbox、lineedit，并给出建议执行参数。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("query"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}
      }}
    });

  addFunctionTool(
    QStringLiteral("execute_ui_action"),
    QStringLiteral("执行现有 UI 动作。既支持旧的 actionName，也支持按 widgetObjectName 直接操作本地控件，可用于点击按钮、勾选或取消 checkbox/radio、设置 combobox、spinbox、lineedit。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("actionName"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("widgetObjectName"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("query"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("operation"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("checked"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("sendMode"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("triggerSend"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("rawTemplate"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("index"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}},
        {QStringLiteral("value"), QJsonObject{{QStringLiteral("type"), QStringLiteral("number")}}},
        {QStringLiteral("text"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}
      }}
    });

  addFunctionTool(
    QStringLiteral("send_at_template"),
    QStringLiteral("按 wifi 页现有流程直接发送一条 AT 指令模板。你只需要提供 query 或 rawTemplate；如果用户说全部、都需要、群发，就把 sendMode 设为 all。这个工具会自己完成模板匹配、填充发送框，并调用单发或群发。只要它成功返回，就表示真实发送动作已经完成；不要再继续调用 inspect_ui_action、resolve_ui_workflow、execute_ui_action 去点 pushButton_3、textEdit_3 或 send 按钮。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("query"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("rawTemplate"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("sendMode"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("applyToAll"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("target"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("targets"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("array")},
          {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}
        }}
      }}
    });

  addFunctionTool(
    QStringLiteral("run_sensor_collection_cycle_test"),
    QStringLiteral("执行真实的传感器采样/上传循环测试。该工具会在前端本地完成每轮的开始采样、开始上传、停止上传、停止采样，并加入等待、请求状态包和采样状态校验。只能汇报实际完成的轮次，禁止把未执行的轮次写成成功或预计成功。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("rounds"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}},
        {QStringLiteral("applyToAll"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("target"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("targets"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("array")},
          {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}
        }},
        {QStringLiteral("refreshFirst"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("samplingWarmupMs"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}},
        {QStringLiteral("uploadObserveMs"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}},
        {QStringLiteral("settleMs"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}}
      }}
    });

  addFunctionTool(
    QStringLiteral("query_sensor_battery"),
    QStringLiteral("按现有 UI 的电压查询流程向设备发送 AT+BAT 0，并等待设备反馈后返回电压结果。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("applyToAll"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("target"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
        {QStringLiteral("targets"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("array")},
          {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}
        }},
        {QStringLiteral("refreshFirst"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("waitMs"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}}
      }}
    });

  addFunctionTool(
    QStringLiteral("get_sensor_collection_status"),
    QStringLiteral("获取当前在线传感器设备的采集状态，包括是否在采样、最近状态时间、电池电压和增益等缓存信息。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("refreshFirst"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("boolean")},
          {QStringLiteral("description"), QStringLiteral("是否先向 backend 刷新在线设备列表")}
        }}
      }}
    });

  addFunctionTool(
    QStringLiteral("control_sensor_collection"),
    QStringLiteral("控制传感器采集相关动作，可开始/停止采样、开始/停止实时上传、请求状态包。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("action"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("string")},
          {QStringLiteral("description"), QStringLiteral("可选值：start_sampling, stop_sampling, start_realtime_upload, stop_realtime_upload, request_status")}
        }},
        {QStringLiteral("applyToAll"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("boolean")},
          {QStringLiteral("description"), QStringLiteral("是否对所有在线传感器设备群发")}
        }},
        {QStringLiteral("target"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("string")},
          {QStringLiteral("description"), QStringLiteral("单个目标设备，可填 IP 或 UUID 后6位")}
        }},
        {QStringLiteral("targets"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("array")},
          {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}},
          {QStringLiteral("description"), QStringLiteral("多个目标设备，可填 IP 或 UUID 后6位")}
        }}
      }}
    });

  addFunctionTool(
    QStringLiteral("get_known_base_stations"),
    QStringLiteral("获取当前已知基站列表及其来源。"),
    QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}, {QStringLiteral("properties"), QJsonObject()}});

  addFunctionTool(
    QStringLiteral("get_recent_logs"),
    QStringLiteral("获取最近的系统日志，用于失败原因排查。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("maxLines"), QJsonObject{
          {QStringLiteral("type"), QStringLiteral("integer")},
          {QStringLiteral("description"), QStringLiteral("最多返回多少行日志")}
        }}
      }}
    });

  addFunctionTool(
    QStringLiteral("start_auto_uwb_measure"),
    QStringLiteral("执行真实自动测距。该动作会复用当前 UI 内的一键测距编排逻辑，属于真实设备动作，执行前应先确认。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("measureChannel"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}},
        {QStringLiteral("prioritizeKnownBaseStations"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("sendGroupsInParallel"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("skipResetBefore"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
        {QStringLiteral("skipResetAfter"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}}
      }}
    });

  addFunctionTool(
    QStringLiteral("get_auto_uwb_session_state"),
    QStringLiteral("获取当前或最近一次自动测距会话状态，包括活动状态、进度文本和最近运行报告。"),
    QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}, {QStringLiteral("properties"), QJsonObject()}});

  addFunctionTool(
    QStringLiteral("start_auto_uwb_measure_preview"),
    QStringLiteral("预览一键测距计划，不直接执行设备动作。"),
    QJsonObject{
      {QStringLiteral("type"), QStringLiteral("object")},
      {QStringLiteral("properties"), QJsonObject{
        {QStringLiteral("measureChannel"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}},
        {QStringLiteral("prioritizeKnownBaseStations"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}}
      }}
    });

  return tools;
}

QString AgentClient::extractAssistantText(const QJsonValue& contentValue) const {
  if (contentValue.isString()) {
    return contentValue.toString().trimmed();
  }

  if (!contentValue.isArray()) {
    return QString();
  }

  QStringList parts;
  const QJsonArray contentArray = contentValue.toArray();
  for (const QJsonValue& itemValue : contentArray) {
    const QJsonObject item = itemValue.toObject();
    const QString type = item.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("text")) {
      parts << item.value(QStringLiteral("text")).toString();
    }
  }
  return parts.join(QStringLiteral("\n")).trimmed();
}

QString AgentClient::summarizeToolResult(const QString& toolName, const QJsonObject& result) const {
  if (!result.value(QStringLiteral("ok")).toBool(false)) {
    return QStringLiteral("工具 %1 执行失败：%2")
      .arg(toolName, result.value(QStringLiteral("error")).toString(QStringLiteral("未知错误")));
  }

  if (toolName == QStringLiteral("get_online_devices")) {
    const QJsonArray devices = result.value(QStringLiteral("devices")).toArray();
    QStringList lines;
    lines << QStringLiteral("序号  UUID     时间")
          << QStringLiteral("----  -------  ----------------");
    for (int index = 0; index < devices.size(); ++index) {
      const QJsonObject device = devices.at(index).toObject();
      const QString serial = QString::number(device.value(QStringLiteral("serial")).toInt(index + 1)).leftJustified(4, QLatin1Char(' '));
      const QString uuid6 = device.value(QStringLiteral("uuid6")).toString().isEmpty()
        ? QStringLiteral("(无UUID)")
        : device.value(QStringLiteral("uuid6")).toString();
      const QString uuidColumn = uuid6.leftJustified(7, QLatin1Char(' '), true);
      const QString timeText = device.value(QStringLiteral("time")).toString(QStringLiteral("未记录"));
      lines << QStringLiteral("%1  %2  %3").arg(serial, uuidColumn, timeText);
    }
    if (devices.isEmpty()) {
      lines << QStringLiteral("(当前没有在线设备)");
    }
    return QStringLiteral("当前在线设备 %1 台\n%2")
      .arg(devices.size())
      .arg(lines.join(QStringLiteral("\n")));
  }

  if (toolName == QStringLiteral("resolve_ui_workflow")) {
    const QJsonObject nextAction = result.value(QStringLiteral("nextAction")).toObject();
    if (!nextAction.isEmpty()) {
      return QStringLiteral("已解析到推荐工作流：下一步调用 %1。原因：%2。按这个 nextAction 执行后，不要再回头额外试探别的 UI 步骤。")
        .arg(nextAction.value(QStringLiteral("toolName")).toString())
        .arg(result.value(QStringLiteral("reasoning")).toString());
    }
    return QStringLiteral("未解析到明确工作流：%1")
      .arg(result.value(QStringLiteral("reasoning")).toString(QStringLiteral("当前未找到合适路径。")));
  }

  if (toolName == QStringLiteral("get_sensor_collection_status")) {
    const QJsonArray devices = result.value(QStringLiteral("devices")).toArray();
    QStringList lines;
    lines << QStringLiteral("| 序号 | UUID | IP | 采样状态 | 时间 | 电压 | 增益 |")
          << QStringLiteral("| --- | --- | --- | --- | --- | --- | --- |");
    for (int index = 0; index < devices.size(); ++index) {
      const QJsonObject device = devices.at(index).toObject();
      const QString uuid6 = device.value(QStringLiteral("uuid6")).toString().isEmpty() ? QStringLiteral("(空)") : device.value(QStringLiteral("uuid6")).toString();
      const QString samplingText = device.value(QStringLiteral("samplingKnown")).toBool(false)
        ? (device.value(QStringLiteral("isSampling")).toBool(false) ? QStringLiteral("采样中") : QStringLiteral("未采样"))
        : QStringLiteral("未知");
      const qint64 batteryMv = static_cast<qint64>(device.value(QStringLiteral("batteryMv")).toDouble(-1));
      const QString batteryText = batteryMv > 0
        ? QStringLiteral("%1 V").arg(QString::number(static_cast<double>(batteryMv) / 1000.0, 'f', 2))
        : QStringLiteral("未知");
      const int gain = device.value(QStringLiteral("gain")).toInt(-1);
      const QString gainText = gain >= 0 ? QString::number(gain) : QStringLiteral("未知");
      lines << QStringLiteral("| %1 | %2 | %3 | %4 | %5 | %6 | %7 |")
        .arg(index + 1)
        .arg(uuid6)
        .arg(device.value(QStringLiteral("ip")).toString())
        .arg(samplingText)
        .arg(device.value(QStringLiteral("time")).toString(QStringLiteral("未记录")))
        .arg(batteryText)
        .arg(gainText);
    }
    if (devices.isEmpty()) {
      lines << QStringLiteral("| - | - | - | 当前没有在线传感器设备 | - | - | - |");
    }
    return QStringLiteral("当前在线传感器设备 %1 台，已知状态 %2 台，采样中 %3 台。\n%4")
      .arg(devices.size())
      .arg(result.value(QStringLiteral("knownStatusCount")).toInt())
      .arg(result.value(QStringLiteral("samplingCount")).toInt())
      .arg(lines.join(QStringLiteral("\n")));
  }

  if (toolName == QStringLiteral("start_auto_uwb_measure")) {
    QStringList lines;
    lines << result.value(QStringLiteral("summary")).toString(QStringLiteral("自动测距已执行。"));
    lines << QStringLiteral("通道=%1，设备=%2，成功=%3，失败=%4")
      .arg(result.value(QStringLiteral("measureChannel")).toInt())
      .arg(result.value(QStringLiteral("sessionDeviceCount")).toInt(result.value(QStringLiteral("selectedDeviceCount")).toInt()))
      .arg(result.value(QStringLiteral("successCount")).toInt())
      .arg(result.value(QStringLiteral("failedCount")).toInt());
    const QJsonArray notes = result.value(QStringLiteral("notes")).toArray();
    for (const QJsonValue& value : notes) {
      const QString note = value.toString().trimmed();
      if (!note.isEmpty()) lines << QStringLiteral("说明：%1").arg(note);
    }
    return lines.join(QStringLiteral("\n"));
  }

  if (toolName == QStringLiteral("get_auto_uwb_session_state")) {
    QStringList lines;
    lines << result.value(QStringLiteral("summary")).toString(QStringLiteral("已返回自动测距会话状态。"));
    lines << QStringLiteral("phase=%1, active=%2, paused=%3")
      .arg(result.value(QStringLiteral("phase")).toString())
      .arg(result.value(QStringLiteral("active")).toBool(false) ? QStringLiteral("true") : QStringLiteral("false"))
      .arg(result.value(QStringLiteral("paused")).toBool(false) ? QStringLiteral("true") : QStringLiteral("false"));
    const QString progressText = result.value(QStringLiteral("progressText")).toString().trimmed();
    if (!progressText.isEmpty()) {
      lines << QStringLiteral("进度：%1").arg(progressText);
    }
    return lines.join(QStringLiteral("\n"));
  }

  if (toolName == QStringLiteral("inspect_ui_action")) {
    if (result.contains(QStringLiteral("bestPopupLauncher"))) {
      const QJsonObject bestPopup = result.value(QStringLiteral("bestPopupLauncher")).toObject();
      const QJsonObject suggested = bestPopup.value(QStringLiteral("suggestedExecution")).toObject();
      return QStringLiteral("已识别到弹窗入口：按钮=%1，对象名=%2，弹窗标题=%3。说明：%4。建议执行：点击 %5")
        .arg(bestPopup.value(QStringLiteral("buttonText")).toString())
        .arg(bestPopup.value(QStringLiteral("widgetObjectName")).toString())
        .arg(bestPopup.value(QStringLiteral("dialogTitle")).toString())
        .arg(bestPopup.value(QStringLiteral("summary")).toString())
        .arg(suggested.value(QStringLiteral("widgetObjectName")).toString());
    }
    if (result.contains(QStringLiteral("bestTemplate"))) {
      const QJsonObject bestTemplate = result.value(QStringLiteral("bestTemplate")).toObject();
      const QJsonObject suggested = bestTemplate.value(QStringLiteral("suggestedExecution")).toObject();
      const QString sendMode = suggested.value(QStringLiteral("sendMode")).toString();
      const QString extra = sendMode.isEmpty() ? QString() : QStringLiteral("，sendMode=%1").arg(sendMode);
      return QStringLiteral("已在 AT 指令模板列表中找到匹配项：中文=%1，模板=%2，来源按钮=%3。优先直接调用 send_at_template；若必须走 UI 动作，再执行：actionName=%4%5")
        .arg(bestTemplate.value(QStringLiteral("description")).toString())
        .arg(bestTemplate.value(QStringLiteral("rawTemplate")).toString())
        .arg(bestTemplate.value(QStringLiteral("sourceButtonObjectName")).toString())
        .arg(suggested.value(QStringLiteral("actionName")).toString())
        .arg(extra);
    }
    if (result.contains(QStringLiteral("bestMatch"))) {
      const QJsonObject bestMatch = result.value(QStringLiteral("bestMatch")).toObject();
      const QJsonObject suggested = bestMatch.value(QStringLiteral("suggestedExecution")).toObject();
      QString extra;
      if (suggested.contains(QStringLiteral("checked"))) {
        extra = QStringLiteral("，建议 checked=%1").arg(suggested.value(QStringLiteral("checked")).toBool() ? QStringLiteral("true") : QStringLiteral("false"));
      }
      return QStringLiteral("已找到最接近的 UI 控件：文本=%1，对象名=%2，类型=%3。建议执行：operation=%4%5")
        .arg(bestMatch.value(QStringLiteral("text")).toString())
        .arg(bestMatch.value(QStringLiteral("widgetObjectName")).toString())
        .arg(bestMatch.value(QStringLiteral("controlType")).toString())
        .arg(suggested.value(QStringLiteral("operation")).toString())
        .arg(extra);
    }
    if (result.value(QStringLiteral("matched")).toBool(false)) {
      return QStringLiteral("已找到相关 UI 操作：按钮=%1，对象名=%2，槽函数=%3。逻辑：%4")
        .arg(result.value(QStringLiteral("buttonText")).toString())
        .arg(result.value(QStringLiteral("buttonObjectName")).toString())
        .arg(result.value(QStringLiteral("handler")).toString())
        .arg(result.value(QStringLiteral("logicSummary")).toString());
    }
    return result.value(QStringLiteral("error")).toString(QStringLiteral("未找到相关 UI 操作映射。"));
  }

  if (toolName == QStringLiteral("execute_ui_action")) {
    if (result.contains(QStringLiteral("rawTemplate"))) {
      const QString sendMode = result.value(QStringLiteral("sendMode")).toString();
      const QString suffix = sendMode.isEmpty() ? QString() : QStringLiteral(" 发送方式=%1").arg(sendMode == QStringLiteral("all") ? QStringLiteral("群发") : QStringLiteral("单发"));
      return result.value(QStringLiteral("summary")).toString(QStringLiteral("已执行 UI 动作。")) + suffix;
    }
    const QJsonObject after = result.value(QStringLiteral("after")).toObject();
    QString suffix;
    if (after.contains(QStringLiteral("checked"))) {
      suffix = QStringLiteral(" 当前状态=%1").arg(after.value(QStringLiteral("checked")).toBool(false) ? QStringLiteral("勾选") : QStringLiteral("未勾选"));
    } else if (after.contains(QStringLiteral("currentText"))) {
      suffix = QStringLiteral(" 当前值=%1").arg(after.value(QStringLiteral("currentText")).toString());
    } else if (after.contains(QStringLiteral("value"))) {
      suffix = QStringLiteral(" 当前值=%1").arg(after.value(QStringLiteral("value")).toVariant().toString());
    }
    return result.value(QStringLiteral("summary")).toString(QStringLiteral("已执行 UI 动作。")) + suffix;
  }

  if (toolName == QStringLiteral("send_at_template")) {
    return result.value(QStringLiteral("summary")).toString(QStringLiteral("已发送 AT 指令模板。发送成功后不要继续试探其他 UI 步骤。"));
  }

  if (toolName == QStringLiteral("run_sensor_collection_cycle_test")) {
    const int completed = result.value(QStringLiteral("roundsCompleted")).toInt();
    const int planned = result.value(QStringLiteral("roundsPlanned")).toInt();
    QString text = result.value(QStringLiteral("summary")).toString(QStringLiteral("循环测试已执行完成。"));
    text += QStringLiteral("\n实际执行=%1/%2 轮。").arg(completed).arg(planned);
    const QString limitations = result.value(QStringLiteral("limitations")).toString();
    if (!limitations.isEmpty()) {
      text += QStringLiteral("\n限制：%1").arg(limitations);
    }
    return text;
  }

  if (toolName == QStringLiteral("query_sensor_battery")) {
    const QJsonArray devices = result.value(QStringLiteral("devices")).toArray();
    QStringList lines;
    lines << QStringLiteral("| 序号 | UUID | IP | 电压 | 更新时间 | 本次反馈 |")
          << QStringLiteral("| --- | --- | --- | --- | --- | --- |");
    for (int index = 0; index < devices.size(); ++index) {
      const QJsonObject device = devices.at(index).toObject();
      const qint64 batteryMv = static_cast<qint64>(device.value(QStringLiteral("batteryMv")).toDouble(-1));
      const QString batteryText = batteryMv >= 0
        ? QStringLiteral("%1 mV").arg(batteryMv)
        : QStringLiteral("暂无数据");
      lines << QStringLiteral("| %1 | %2 | %3 | %4 | %5 | %6 |")
        .arg(index + 1)
        .arg(device.value(QStringLiteral("uuid6")).toString().isEmpty() ? QStringLiteral("—") : device.value(QStringLiteral("uuid6")).toString())
        .arg(device.value(QStringLiteral("ip")).toString())
        .arg(batteryText)
        .arg(device.value(QStringLiteral("updatedAt")).toString(QStringLiteral("未记录")))
        .arg(device.value(QStringLiteral("fresh")).toBool(false) ? QStringLiteral("是") : QStringLiteral("否"));
    }
    if (devices.isEmpty()) {
      lines << QStringLiteral("| - | - | - | 当前没有在线传感器设备 | - | - |");
    }
    return QStringLiteral("%1\n本次收到 %2/%3 台设备的电压反馈。\n%4")
      .arg(result.value(QStringLiteral("summary")).toString(QStringLiteral("已完成设备电压查询。")))
      .arg(result.value(QStringLiteral("freshCount")).toInt())
      .arg(result.value(QStringLiteral("targetCount")).toInt())
      .arg(lines.join(QStringLiteral("\n")));
  }

  if (toolName == QStringLiteral("control_sensor_collection")) {
    return result.value(QStringLiteral("summary")).toString(QStringLiteral("传感器采集控制命令已下发。"));
  }

  if (toolName == QStringLiteral("get_known_base_stations")) {
    const QJsonArray stations = result.value(QStringLiteral("stations")).toArray();
    QStringList labels;
    for (const auto& stationValue : stations) {
      const QJsonObject station = stationValue.toObject();
      labels << QStringLiteral("%1(%2,%3)")
        .arg(station.value(QStringLiteral("uuid6")).toString())
        .arg(QString::number(station.value(QStringLiteral("x")).toDouble(), 'f', 1))
        .arg(QString::number(station.value(QStringLiteral("y")).toDouble(), 'f', 1));
    }
    return QStringLiteral("当前已知基站来源：%1；共 %2 个。%3")
      .arg(result.value(QStringLiteral("source")).toString(QStringLiteral("none")))
      .arg(stations.size())
      .arg(labels.isEmpty() ? QStringLiteral("当前没有已知基站。") : QStringLiteral("基站：%1").arg(labels.join(QStringLiteral("，"))));
  }

  if (toolName == QStringLiteral("get_recent_logs")) {
    const QJsonArray logs = result.value(QStringLiteral("logs")).toArray();
    const QString latestLog = logs.isEmpty() ? QStringLiteral("无") : logs.at(logs.size() - 1).toString();
    return QStringLiteral("已抓取最近 %1 条日志。最新一条：%2")
      .arg(logs.size())
      .arg(latestLog);
  }

  if (toolName == QStringLiteral("start_auto_uwb_measure_preview")) {
    return result.value(QStringLiteral("summary")).toString(QStringLiteral("测距预览已完成。"));
  }

  return QStringLiteral("工具 %1 已执行完成。")
    .arg(toolName);
}