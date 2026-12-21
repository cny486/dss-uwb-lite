#include "AppWindow.h"
#include "LiteAppearance.h"
#include "DeviceSettingsPanel.h"
#include "SessionArchive.h"
#include "AgentClient.h"
#include "AgentDockWidget.h"
#include "AgentToolExecutor.h"
#include "SystemFilePlotHostPage.h"
#include "IUwbApp.h"
#if HAS_EMBEDDED_UWB_VIEW
#include "UwbView.h"
#endif
#include <QHostAddress>
#include <QJsonArray>
#include <QIntValidator>
#include <algorithm>
#include "waveform_plot_helper_light.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QLabel>
#include <QTableWidget>
#include <QHeaderView>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QAbstractButton>
#include <QPushButton>
#include <QDir>
#include <QRegularExpression>
#include <QThread>
#include <QApplication>
#include <QCoreApplication>
#include <cstring>
#include <cmath>
#include <limits>
#include <memory>
#include <QDialog>
#include <QListWidget>
#include <QDialogButtonBox>
#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDateTime>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QInputDialog>
#include <QLineEdit>
#include <QMessageBox>
#include <QNetworkProxy>
#include <QFile>
#include <QSaveFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QTimer>
#include <QFont>
#include <QFontDatabase>
#include <QImage>
#include <QPainter>
#include <QPen>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QProcess>
#include <QProcessEnvironment>
#include <QFutureWatcher>
#include <QPluginLoader>
#include <QRandomGenerator>
#include <QPushButton>
#include <QScrollArea>
#include <QScreen>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSpacerItem>
#include <QStyle>
#include <QStackedWidget>
#include <QRadioButton>
#include <QTabBar>
#include <QSettings>
#include <QTextBrowser>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextTable>
#include <QTextStream>
#include <QUrl>
#include <QMap>
#include <QWheelEvent>
#include <QtConcurrent>
#include <cmath>
#include "OtaDialog.h"
#include <cmath>
#if HAS_QXLSX
#include <xlsxdocument.h>
#endif

#include "cmd_templates.h"

static int batteryPercentFromVoltage(double volts);
static QString formatBatteryVoltageWithPercent(double volts);

namespace {

constexpr qsizetype kMaxWavePayloadBytesForUi = 768 * 1024;
constexpr qsizetype kMaxWaveBase64CharsForUi = ((kMaxWavePayloadBytesForUi + 2) / 3) * 4 + 16;
constexpr qsizetype kMaxUwbViewRangeQueue = 512;
constexpr int kMaxUwbViewFeedsPerTick = 12;
constexpr qint64 kMaxUwbViewQueuedAgeMs = 3000;

QString uwbViewPairKey(quint32 selfAddr, quint32 targetAddr) {
  const quint32 a = qMin(selfAddr, targetAddr);
  const quint32 b = qMax(selfAddr, targetAddr);
  return QStringLiteral("%1:%2").arg(a).arg(b);
}
constexpr size_t kMaxWaveSamplesU16PerFrame = 120000;
constexpr size_t kMaxWaveDevicesInUi = 128;
// 实时多通道波形保留最近约 1 分钟；设备正常每秒发送一个数据包时对应 60 帧。
constexpr size_t kMaxWaveFramesPerDevice = 60;
constexpr qint64 kWaveWarnIntervalMs = 5000;

QString rawBytesToReadableText(const QByteArray& bytes)
{
  if (bytes.isEmpty()) return QString();

  const QString utf8 = QString::fromUtf8(bytes);
  const bool validUtf8 = !utf8.contains(QChar::ReplacementCharacter);
  QString readable;
  readable.reserve(bytes.size() * 2);
  if (validUtf8) {
    for (const QChar ch : utf8) {
      if (ch == QLatin1Char('\r')) readable += QStringLiteral("\\r");
      else if (ch == QLatin1Char('\n')) readable += QStringLiteral("\\n");
      else if (ch == QLatin1Char('\t')) readable += QStringLiteral("\\t");
      else if (ch.isPrint()) readable += ch;
      else readable += QStringLiteral("\\u%1").arg(static_cast<quint16>(ch.unicode()), 4, 16, QLatin1Char('0')).toUpper();
    }
    return readable;
  }

  for (const char byte : bytes) {
    const unsigned char value = static_cast<unsigned char>(byte);
    if (value >= 0x20 && value <= 0x7E) readable += QChar(value);
    else if (value == '\r') readable += QStringLiteral("\\r");
    else if (value == '\n') readable += QStringLiteral("\\n");
    else if (value == '\t') readable += QStringLiteral("\\t");
    else readable += QStringLiteral("\\x%1").arg(value, 2, 16, QLatin1Char('0')).toUpper();
  }
  return readable;
}

static quint16 readSdBeU16(const QByteArray& bytes, int offset)
{
  return (static_cast<quint16>(static_cast<quint8>(bytes.at(offset))) << 8)
       | static_cast<quint16>(static_cast<quint8>(bytes.at(offset + 1)));
}

static quint32 readSdBeU32(const QByteArray& bytes, int offset)
{
  return (static_cast<quint32>(static_cast<quint8>(bytes.at(offset))) << 24)
       | (static_cast<quint32>(static_cast<quint8>(bytes.at(offset + 1))) << 16)
       | (static_cast<quint32>(static_cast<quint8>(bytes.at(offset + 2))) << 8)
       | static_cast<quint32>(static_cast<quint8>(bytes.at(offset + 3)));
}

static quint64 readSdBeU64(const QByteArray& bytes, int offset)
{
  quint64 value = 0;
  for (int i = 0; i < 8; ++i) {
    value = (value << 8) | static_cast<quint64>(static_cast<quint8>(bytes.at(offset + i)));
  }
  return value;
}

static quint16 sdHeaderCrc16(const QByteArray& bytes, int offset)
{
  quint16 crc = 0xFFFF;
  for (int i = 0; i < 20; ++i) {
    crc ^= static_cast<quint16>(static_cast<quint8>(bytes.at(offset + i))) << 8;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x8000u)
        ? static_cast<quint16>((crc << 1) ^ 0x1021u)
        : static_cast<quint16>(crc << 1);
    }
  }
  return crc;
}

static QString sdFrameTypeName(quint8 type)
{
  switch (type) {
    case 0x01: return QStringLiteral("UPLOAD_REQUEST");
    case 0x02: return QStringLiteral("MANIFEST_INFO");
    case 0x03: return QStringLiteral("UPLOAD_READY");
    case 0x04: return QStringLiteral("DATA_PACKET");
    case 0x05: return QStringLiteral("MISSING_REQUEST");
    case 0x06: return QStringLiteral("RETRANSMIT_ACK");
    case 0x07: return QStringLiteral("COMPLETE");
    case 0x08: return QStringLiteral("COMPLETE_ACK");
    case 0x09: return QStringLiteral("CANCEL");
    case 0x0A: return QStringLiteral("STATUS");
    case 0x0B: return QStringLiteral("ERROR");
    default: return QStringLiteral("UNKNOWN_0x%1").arg(type, 2, 16, QLatin1Char('0')).toUpper();
  }
}

static QString describeSdUploadRawFrame(const QByteArray& bytes)
{
  constexpr int kHeaderBytes = 24;
  constexpr quint32 kMaxPayloadBytes = 16u * 1024u * 1024u;
  for (int offset = 0; offset + kHeaderBytes <= bytes.size(); ++offset) {
    if (bytes.at(offset) != 'S' || bytes.at(offset + 1) != 'D') continue;
    if (static_cast<quint8>(bytes.at(offset + 2)) != 1u
        || readSdBeU16(bytes, offset + 4) != kHeaderBytes) continue;

    const quint32 payloadBytes = readSdBeU32(bytes, offset + 6);
    if (payloadBytes > kMaxPayloadBytes) continue;
    const qint64 frameBytes = static_cast<qint64>(kHeaderBytes) + payloadBytes;
    if (offset + frameBytes > bytes.size()) continue;
    if (sdHeaderCrc16(bytes, offset) != readSdBeU16(bytes, offset + 20)) continue;

    const quint8 type = static_cast<quint8>(bytes.at(offset + 3));
    const quint32 transferId = readSdBeU32(bytes, offset + 10);
    const quint32 sequence = readSdBeU32(bytes, offset + 14);
    QString description = QStringLiteral("SD_UPLOAD/%1 bytes=%2 transfer_id=0x%3 sequence=%4")
      .arg(sdFrameTypeName(type))
      .arg(frameBytes)
      .arg(QString::number(transferId, 16).rightJustified(8, QLatin1Char('0')).toUpper())
      .arg(sequence);

    if (type == 0x02u && payloadBytes == 20u) {
      const int payloadOffset = offset + kHeaderBytes;
      const quint32 packetSize = readSdBeU32(bytes, payloadOffset);
      const quint32 packetCount = readSdBeU32(bytes, payloadOffset + 4);
      const quint64 totalBytes = readSdBeU64(bytes, payloadOffset + 8);
      const quint32 manifestCrc = readSdBeU32(bytes, payloadOffset + 16);
      description += QStringLiteral(" packet_size=%1 packet_count=%2 total_bytes=%3 manifest_crc32=0x%4")
        .arg(packetSize)
        .arg(packetCount)
        .arg(QString::number(totalBytes))
        .arg(QString::number(manifestCrc, 16).rightJustified(8, QLatin1Char('0')).toUpper());
    }
    return description;
  }
  return QString();
}

QString findUwbPluginPath() {
  const QString pluginName =
#ifdef _WIN32
    QStringLiteral("libUwbAppPlugin.dll");
#else
    QStringLiteral("libUwbAppPlugin.so");
#endif

  const QString appDir = QCoreApplication::applicationDirPath();
  QStringList candidates;
  candidates << QDir(appDir).filePath(QStringLiteral("plugins/%1").arg(pluginName));
  candidates << QDir(appDir).filePath(QStringLiteral("uwb-dll/plugins/%1").arg(pluginName));
  candidates << QDir(appDir).filePath(QStringLiteral("../uwb-dll/plugins/%1").arg(pluginName));

  QString dir = appDir;
  for (int i = 0; i < 8; ++i) {
    QDir current(dir);
    candidates << current.filePath(QStringLiteral("uwb-dll/plugins/%1").arg(pluginName));
    candidates << current.filePath(QStringLiteral("../uwb-dll/plugins/%1").arg(pluginName));
    if (!current.cdUp()) break;
    const QString parent = current.absolutePath();
    if (parent == dir) break;
    dir = parent;
  }

  candidates.removeDuplicates();
  for (const QString& candidate : candidates) {
    const QFileInfo info(candidate);
    if (info.exists() && info.isFile()) return info.absoluteFilePath();
  }
  return QString();
}

QString findUwbStandalonePath() {
  const QString exeName =
#ifdef _WIN32
    QStringLiteral("uwb_ui_demo.exe");
#else
    QStringLiteral("uwb_ui_demo");
#endif

  const QString appDir = QCoreApplication::applicationDirPath();
  QStringList candidates;
  candidates << QDir(appDir).filePath(QStringLiteral("uwb-dll/%1").arg(exeName));
  candidates << QDir(appDir).filePath(exeName);
  candidates << QDir(appDir).filePath(QStringLiteral("../uwb-dll/%1").arg(exeName));

  QString dir = appDir;
  for (int i = 0; i < 8; ++i) {
    QDir current(dir);
    candidates << current.filePath(QStringLiteral("uwb-dll/%1").arg(exeName));
    candidates << current.filePath(QStringLiteral("../uwb-dll/%1").arg(exeName));
    if (!current.cdUp()) break;
    const QString parent = current.absolutePath();
    if (parent == dir) break;
    dir = parent;
  }

  candidates.removeDuplicates();
  for (const QString& candidate : candidates) {
    const QFileInfo info(candidate);
    if (info.exists() && info.isFile()) return info.absoluteFilePath();
  }
  return QString();
}

void prependProcessPathForUwbRuntime(const QString& pluginPath) {
  const QString pluginDir = QFileInfo(pluginPath).absolutePath();
  const QString uwbRoot = QFileInfo(pluginDir).absolutePath();
  if (uwbRoot.isEmpty()) return;

#ifdef _WIN32
  const QString currentPath = qEnvironmentVariable("PATH");
  if (!currentPath.split(QLatin1Char(';'), Qt::SkipEmptyParts).contains(uwbRoot, Qt::CaseInsensitive)) {
    qputenv("PATH", QFile::encodeName(uwbRoot + QLatin1Char(';') + currentPath));
  }
#endif
  QCoreApplication::addLibraryPath(uwbRoot);
  QCoreApplication::addLibraryPath(pluginDir);
}

QWidget* createUwbErrorPage(const QString& title, const QString& detail, QWidget* parent) {
  auto* page = new QWidget(parent);
  auto* layout = new QVBoxLayout(page);
  layout->setContentsMargins(24, 24, 24, 24);
  layout->setSpacing(12);

  auto* heading = new QLabel(title, page);
  QFont headingFont = heading->font();
  headingFont.setPointSize(14);
  headingFont.setBold(true);
  heading->setFont(headingFont);

  auto* body = new QLabel(detail, page);
  body->setWordWrap(true);
  body->setTextInteractionFlags(Qt::TextSelectableByMouse);

  layout->addWidget(heading);
  layout->addWidget(body);
  layout->addStretch(1);
  return page;
}

class EmbeddedUwbSpinWheelBlocker : public QObject {
public:
  explicit EmbeddedUwbSpinWheelBlocker(QObject* parent) : QObject(parent) {}

protected:
  bool eventFilter(QObject* watched, QEvent* event) override {
    if (event->type() == QEvent::Wheel && qobject_cast<QAbstractSpinBox*>(watched)) {
      return true;
    }
    return QObject::eventFilter(watched, event);
  }
};

void polishEmbeddedUwbPage(QWidget* root) {
  if (!root) return;

  root->setProperty("embeddedUwbPage", true);
  root->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
  root->setMinimumSize(1280, 980);
  root->setStyleSheet(root->styleSheet() + QStringLiteral(R"(
QWidget[embeddedUwbPage="true"] QPushButton {
  min-height: 30px;
  padding: 4px 10px;
  border-radius: 8px;
}
QWidget[embeddedUwbPage="true"] QLineEdit,
QWidget[embeddedUwbPage="true"] QComboBox,
QWidget[embeddedUwbPage="true"] QSpinBox,
QWidget[embeddedUwbPage="true"] QDoubleSpinBox {
  min-height: 28px;
  padding: 2px 8px;
  border-radius: 8px;
}
QWidget[embeddedUwbPage="true"] QLabel {
  padding: 0;
}
)"));

  const auto layouts = root->findChildren<QLayout*>();
  for (QLayout* layout : layouts) {
    layout->setSpacing(std::min(layout->spacing() < 0 ? 8 : layout->spacing(), 8));
    const QMargins m = layout->contentsMargins();
    layout->setContentsMargins(std::min(m.left(), 10),
                               std::min(m.top(), 10),
                               std::min(m.right(), 10),
                               std::min(m.bottom(), 10));
  }

  for (QPushButton* button : root->findChildren<QPushButton*>()) {
    button->setMinimumHeight(30);
    button->setMaximumHeight(42);
    button->setMinimumWidth(0);
    button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  }

  for (QLineEdit* edit : root->findChildren<QLineEdit*>()) {
    edit->setMinimumHeight(28);
    edit->setMaximumHeight(38);
    edit->setMinimumWidth(0);
    edit->setMaximumWidth(QWIDGETSIZE_MAX);
    edit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  }

  for (QComboBox* combo : root->findChildren<QComboBox*>()) {
    combo->setMinimumHeight(30);
    combo->setMaximumHeight(40);
    combo->setMinimumWidth(0);
    combo->setMaximumWidth(QWIDGETSIZE_MAX);
    combo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  }

  for (QAbstractSpinBox* spin : root->findChildren<QAbstractSpinBox*>()) {
    spin->setMinimumHeight(28);
    spin->setMaximumHeight(38);
    spin->setMinimumWidth(0);
    spin->setMaximumWidth(QWIDGETSIZE_MAX);
    spin->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    spin->setKeyboardTracking(false);
    spin->installEventFilter(new EmbeddedUwbSpinWheelBlocker(spin));
  }

  for (QLabel* label : root->findChildren<QLabel*>()) {
    label->setMinimumWidth(0);
    label->setWordWrap(false);
    label->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
  }
}

QString normalizeUiLookupText(QString text) {
  text = text.simplified().toLower();
  text.replace(QStringLiteral("“"), QStringLiteral(""));
  text.replace(QStringLiteral("”"), QStringLiteral(""));
  text.replace(QStringLiteral("'"), QStringLiteral(""));
  text.replace(QStringLiteral("\""), QStringLiteral(""));
  return text;
}

QString extractUuidDisplaySuffix(QString text) {
  text = text.trimmed();
  if (text.isEmpty()) return QString();

  static const QRegularExpression legacyUuidRe(QStringLiteral("^[0-9A-Fa-f]{6}$"));
  if (legacyUuidRe.match(text).hasMatch()) {
    return text.toUpper();
  }

  static const QRegularExpression tunnelUuidRe(
    QStringLiteral("^DSS-UWB-[DB]-([0-9]{6})$"), QRegularExpression::CaseInsensitiveOption);
  const auto tunnelMatch = tunnelUuidRe.match(text);
  if (tunnelMatch.hasMatch()) return tunnelMatch.captured(1);

  static const QRegularExpression modernUuidRe(
    QStringLiteral("^(?:0+)?dss-[0-9]{4,6}-[A-Za-z0-9_-]+-[pPeEbB]-([0-9]{6})$"));
  const QRegularExpressionMatch modernMatch = modernUuidRe.match(text);
  if (modernMatch.hasMatch()) {
    return modernMatch.captured(1);
  }

  static const QRegularExpression fullHexRe(QStringLiteral("^[0-9A-Fa-f]{7,}$"));
  if (fullHexRe.match(text).hasMatch()) {
    text = text.toUpper();
    if (text.size() > 6) text = text.right(6);
    return text;
  }

  return QString();
}

QString choosePreferredUuidDisplay(const QString& currentText,
                                  const QString& suffixText,
                                  const QString& displayText = QString()) {
  const QString normalizedDisplay = extractUuidDisplaySuffix(displayText);
  if (!normalizedDisplay.isEmpty()) return normalizedDisplay;

  const QString normalizedCurrent = extractUuidDisplaySuffix(currentText);
  if (!normalizedCurrent.isEmpty()) return normalizedCurrent;

  return extractUuidDisplaySuffix(suffixText);
}

QString normalizeUuidDisplayText(QString text) {
  text = text.trimmed();
  if (text.isEmpty()) return QString();

  static const QRegularExpression legacyUuidRe(QStringLiteral("^[0-9A-Fa-f]{6}$"));
  if (legacyUuidRe.match(text).hasMatch()) {
    return text.toUpper();
  }

  static const QRegularExpression tunnelUuidRe(
    QStringLiteral("^DSS-UWB-[DB]-[0-9]{6}$"), QRegularExpression::CaseInsensitiveOption);
  if (tunnelUuidRe.match(text).hasMatch()) return text.toUpper();

  static const QRegularExpression modernUuidRe(
    QStringLiteral("^(?:0+)?(dss-[0-9]{4,6}-[A-Za-z0-9_-]+-[pPeEbB]-[0-9]{6})$"));
  const QRegularExpressionMatch modernMatch = modernUuidRe.match(text);
  if (modernMatch.hasMatch()) {
    QString normalized = modernMatch.captured(1).trimmed();
    if (normalized.size() >= 3) normalized.replace(0, 3, QStringLiteral("dss"));
    const int modelSep = normalized.lastIndexOf(QLatin1Char('-'), normalized.size() - 8);
    if (modelSep >= 0 && modelSep + 1 < normalized.size()) {
      normalized[modelSep + 1] = normalized[modelSep + 1].toLower();
    }
    return normalized;
  }

  static const QRegularExpression fullHexRe(QStringLiteral("^[0-9A-Fa-f]{7,}$"));
  if (fullHexRe.match(text).hasMatch()) {
    return text.toUpper();
  }

  return QString();
}

QString choosePreferredUuidLogText(const QString& currentText,
                                   const QString& suffixText,
                                   const QString& displayText = QString()) {
  const QString normalizedDisplay = normalizeUuidDisplayText(displayText);
  if (!normalizedDisplay.isEmpty()) return normalizedDisplay;

  const QString normalizedCurrent = normalizeUuidDisplayText(currentText);
  if (!normalizedCurrent.isEmpty()) return normalizedCurrent;

  return normalizeUuidDisplayText(suffixText);
}

QString stripUiActionWords(QString text) {
  static const QStringList kNoiseWords = {
    QStringLiteral("请"),
    QStringLiteral("帮我"),
    QStringLiteral("你把"),
    QStringLiteral("把"),
    QStringLiteral("将"),
    QStringLiteral("给我"),
    QStringLiteral("关闭"),
    QStringLiteral("打开"),
    QStringLiteral("开启"),
    QStringLiteral("取消勾选"),
    QStringLiteral("取消选中"),
    QStringLiteral("取消"),
    QStringLiteral("勾选"),
    QStringLiteral("选中"),
    QStringLiteral("点一下"),
    QStringLiteral("点击"),
    QStringLiteral("执行"),
    QStringLiteral("设置"),
    QStringLiteral("checkbox"),
    QStringLiteral("check box"),
    QStringLiteral("复选框"),
    QStringLiteral("按钮"),
    QStringLiteral("里面"),
    QStringLiteral("中的"),
    QStringLiteral("里的"),
    QStringLiteral("那个"),
    QStringLiteral("这个")
  };

  text = normalizeUiLookupText(text);
  for (const QString& word : kNoiseWords) {
    text.replace(word, QString());
  }
  return text.simplified();
}

QStringList splitCompoundUiClauses(QString text) {
  text = text.trimmed();
  if (text.isEmpty()) return {};

  text.replace(QStringLiteral("底通"), QStringLiteral("低通"));
  text.replace(QStringLiteral("高同"), QStringLiteral("高通"));
  text.replace(QRegularExpression(QStringLiteral("[，,；;。]+")), QStringLiteral("|"));
  text.replace(QRegularExpression(QStringLiteral("(?:然后|接着|随后|并且|同时)")), QStringLiteral("|"));
  text.replace(QRegularExpression(QStringLiteral("\\s+(?=(?:打开|关闭|开启|启用|禁用|取消|设置|设为|改成|调成|调到|填|查看|查询|发送|执行|停止|开始|请求|获取))")), QStringLiteral("|"));

  QStringList clauses;
  const QStringList rawParts = text.split(QStringLiteral("|"), Qt::SkipEmptyParts);
  for (QString part : rawParts) {
    part = part.simplified();
    if (!part.isEmpty()) clauses.push_back(part);
  }
  return clauses;
}

bool clauseLooksLikeParameterSupplement(const QString& clause) {
  const QString normalized = normalizeUiLookupText(clause);
  return normalized.contains(QStringLiteral("参数"))
    || normalized.contains(QStringLiteral("频率"))
    || normalized.contains(QStringLiteral("截止"))
    || normalized.contains(QStringLiteral("hz"))
    || normalized.contains(QStringLiteral("填"))
    || normalized.contains(QStringLiteral("设"))
    || normalized.contains(QStringLiteral("调"))
    || normalized.contains(QRegularExpression(QStringLiteral("\\d")));
}

QString compoundStepSubjectKey(const QJsonObject& step) {
  const QString toolName = step.value(QStringLiteral("toolName")).toString().trimmed();
  const QJsonObject arguments = step.value(QStringLiteral("arguments")).toObject();
  const QString actionName = arguments.value(QStringLiteral("actionName")).toString().trimmed();
  const QString widgetObjectName = arguments.value(QStringLiteral("widgetObjectName")).toString().trimmed();

  if (toolName == QStringLiteral("query_sensor_battery")) return QStringLiteral("battery");
  if (toolName == QStringLiteral("send_at_template")) return QStringLiteral("at_template");
  if (toolName == QStringLiteral("control_sensor_collection")) return QStringLiteral("sensor_collection");
  if (toolName == QStringLiteral("get_sensor_collection_status")) return QStringLiteral("sensor_collection");
  if (toolName == QStringLiteral("get_online_devices")) return QStringLiteral("online_devices");
  if (toolName == QStringLiteral("get_recent_logs")) return QStringLiteral("recent_logs");
  if (toolName == QStringLiteral("get_known_base_stations")) return QStringLiteral("known_base_stations");
  if (toolName == QStringLiteral("start_auto_uwb_measure") || toolName == QStringLiteral("get_auto_uwb_session_state")) return QStringLiteral("uwb");

  const QString combined = normalizeUiLookupText(actionName + QStringLiteral(" ") + widgetObjectName);
  if (combined.contains(QStringLiteral("lowpass")) || widgetObjectName == QStringLiteral("filterCheck") || widgetObjectName == QStringLiteral("lowcutEdit")) {
    return QStringLiteral("filter.lowpass");
  }
  if (combined.contains(QStringLiteral("highpass")) || widgetObjectName == QStringLiteral("highpassCheck") || widgetObjectName == QStringLiteral("highcutEdit")) {
    return QStringLiteral("filter.highpass");
  }
  if (combined.contains(QStringLiteral("ota"))) return QStringLiteral("ota");
  if (combined.contains(QStringLiteral("udp"))) return QStringLiteral("udp");
  return toolName.isEmpty() ? QString() : toolName;
}

QJsonObject analyzeCompoundRelation(const QString& previousClause, const QJsonObject& previousStep, const QString& currentClause, const QJsonObject& currentStep) {
  const QString previousSubject = compoundStepSubjectKey(previousStep);
  const QString currentSubject = compoundStepSubjectKey(currentStep);

  QString relation = QStringLiteral("independent");
  QString handling = QStringLiteral("独立拆分，顺序执行。");
  if (!previousSubject.isEmpty() && previousSubject == currentSubject) {
    relation = clauseLooksLikeParameterSupplement(currentClause)
      ? QStringLiteral("supplement")
      : QStringLiteral("linked");
    handling = relation == QStringLiteral("supplement")
      ? QStringLiteral("后句是在补充前句的参数，需关联理解并顺序执行。")
      : QStringLiteral("前后两句指向同一对象，需关联理解并顺序执行。");
  } else if (previousSubject.startsWith(QStringLiteral("filter.")) && currentSubject.startsWith(QStringLiteral("filter."))) {
    relation = QStringLiteral("same_domain_parallel");
    handling = QStringLiteral("前后两句同属滤波域，但对象不同，应拆分后分别执行。");
  }

  return QJsonObject{
    {QStringLiteral("previousClause"), previousClause},
    {QStringLiteral("currentClause"), currentClause},
    {QStringLiteral("previousSubject"), previousSubject},
    {QStringLiteral("currentSubject"), currentSubject},
    {QStringLiteral("relation"), relation},
    {QStringLiteral("handling"), handling}
  };
}

bool supportsCompoundPlanTool(const QString& toolName) {
  static const QSet<QString> kSupportedTools = {
    QStringLiteral("execute_ui_action"),
    QStringLiteral("send_at_template"),
    QStringLiteral("query_sensor_battery"),
    QStringLiteral("control_sensor_collection"),
    QStringLiteral("get_sensor_collection_status"),
    QStringLiteral("get_online_devices"),
    QStringLiteral("get_recent_logs"),
    QStringLiteral("get_known_base_stations"),
    QStringLiteral("start_auto_uwb_measure"),
    QStringLiteral("get_auto_uwb_session_state")
  };
  return kSupportedTools.contains(toolName.trimmed());
}

QString inheritClauseSubject(const QString& previousClause, QString clause) {
  if (previousClause.isEmpty()) return clause;
  const QString normalizedClause = normalizeUiLookupText(clause);
  if (!clauseLooksLikeParameterSupplement(clause)) return clause;

  if (!normalizedClause.contains(QStringLiteral("低通"))
      && !normalizedClause.contains(QStringLiteral("高通"))
      && normalizeUiLookupText(previousClause).contains(QStringLiteral("低通"))) {
    return QStringLiteral("低通滤波 ") + clause;
  }
  if (!normalizedClause.contains(QStringLiteral("低通"))
      && !normalizedClause.contains(QStringLiteral("高通"))
      && normalizeUiLookupText(previousClause).contains(QStringLiteral("高通"))) {
    return QStringLiteral("高通滤波 ") + clause;
  }
  if (!normalizedClause.contains(QStringLiteral("ota"))
      && !clause.contains(QStringLiteral("固件"))
      && normalizeUiLookupText(previousClause).contains(QStringLiteral("ota"))) {
    return QStringLiteral("OTA ") + clause;
  }
  return clause;
}

bool inferCheckedStateFromText(const QString& text, bool* ok) {
  const QString normalized = normalizeUiLookupText(text);
  if (normalized.contains(QStringLiteral("取消勾选")) ||
      normalized.contains(QStringLiteral("取消选中")) ||
      normalized.contains(QStringLiteral("取消")) ||
      normalized.contains(QStringLiteral("关闭")) ||
      normalized.contains(QStringLiteral("禁用")) ||
      normalized.contains(QStringLiteral("关掉"))) {
    if (ok) *ok = true;
    return false;
  }
  if (normalized.contains(QStringLiteral("勾选")) ||
      normalized.contains(QStringLiteral("选中")) ||
      normalized.contains(QStringLiteral("打开")) ||
      normalized.contains(QStringLiteral("开启")) ||
      normalized.contains(QStringLiteral("启用"))) {
    if (ok) *ok = true;
    return true;
  }
  if (ok) *ok = false;
  return false;
}

bool looksLikeToggleIntent(const QString& text) {
  bool ok = false;
  inferCheckedStateFromText(text, &ok);
  if (ok) return true;
  const QString normalized = normalizeUiLookupText(text);
  return normalized.contains(QStringLiteral("开"))
    || normalized.contains(QStringLiteral("关"))
    || normalized.contains(QStringLiteral("切换"));
}

bool looksLikeWaveformContext(const QString& text) {
  const QString normalized = normalizeUiLookupText(text);
  return normalized.contains(QStringLiteral("多通道"))
    || normalized.contains(QStringLiteral("波形"));
}

bool widgetMatchesSemanticKeyword(const QString& text, const QStringList& aliases) {
  const QString normalized = normalizeUiLookupText(text);
  for (const QString& alias : aliases) {
    const QString normalizedAlias = normalizeUiLookupText(alias);
    if (!normalizedAlias.isEmpty() && normalized.contains(normalizedAlias)) return true;
  }
  return false;
}

QString inferSendModeFromText(const QString& text) {
  const QString normalized = normalizeUiLookupText(text);
  if (normalized.contains(QStringLiteral("全部")) ||
      normalized.contains(QStringLiteral("都需要")) ||
      normalized.contains(QStringLiteral("都要")) ||
      normalized.contains(QStringLiteral("所有")) ||
      normalized.contains(QStringLiteral("群发")) ||
      normalized.contains(QStringLiteral("一起发")) ||
      normalized.contains(QStringLiteral("全发"))) {
    return QStringLiteral("all");
  }
  if (normalized.contains(QStringLiteral("单发")) ||
      normalized.contains(QStringLiteral("当前设备")) ||
      normalized.contains(QStringLiteral("这一台")) ||
      normalized.contains(QStringLiteral("这台")) ||
      normalized.contains(QStringLiteral("指定设备"))) {
    return QStringLiteral("single");
  }
  return QString();
}

QString widgetKindName(const QWidget* widget) {
  if (qobject_cast<const QCheckBox*>(widget)) return QStringLiteral("checkbox");
  if (qobject_cast<const QRadioButton*>(widget)) return QStringLiteral("radio");
  if (qobject_cast<const QComboBox*>(widget)) return QStringLiteral("combobox");
  if (qobject_cast<const QSpinBox*>(widget)) return QStringLiteral("spinbox");
  if (qobject_cast<const QDoubleSpinBox*>(widget)) return QStringLiteral("double_spinbox");
  if (qobject_cast<const QLineEdit*>(widget)) return QStringLiteral("lineedit");
  if (const auto* button = qobject_cast<const QAbstractButton*>(widget)) {
    return button->isCheckable() ? QStringLiteral("checkable_button") : QStringLiteral("button");
  }
  return QStringLiteral("widget");
}

QString widgetDisplayText(const QWidget* widget) {
  if (const auto* button = qobject_cast<const QAbstractButton*>(widget)) {
    return button->text().trimmed();
  }
  if (const auto* combo = qobject_cast<const QComboBox*>(widget)) {
    return combo->currentText().trimmed();
  }
  if (const auto* lineEdit = qobject_cast<const QLineEdit*>(widget)) {
    if (!lineEdit->placeholderText().trimmed().isEmpty()) return lineEdit->placeholderText().trimmed();
    return lineEdit->text().trimmed();
  }
  return QString();
}

QString widgetParentPath(const QWidget* widget) {
  QStringList parts;
  const QObject* cursor = widget->parent();
  int depth = 0;
  while (cursor && depth < 5) {
    const QString objectName = cursor->objectName().trimmed();
    if (!objectName.isEmpty()) parts.prepend(objectName);
    cursor = cursor->parent();
    ++depth;
  }
  return parts.join(QStringLiteral("/"));
}

QJsonObject describeUiWidget(const QWidget* widget) {
  QJsonObject object;
  object.insert(QStringLiteral("widgetObjectName"), widget->objectName());
  object.insert(QStringLiteral("controlType"), widgetKindName(widget));
  object.insert(QStringLiteral("text"), widgetDisplayText(widget));
  object.insert(QStringLiteral("toolTip"), widget->toolTip());
  object.insert(QStringLiteral("enabled"), widget->isEnabled());
  object.insert(QStringLiteral("visible"), widget->isVisible());
  object.insert(QStringLiteral("parentPath"), widgetParentPath(widget));

  if (const auto* button = qobject_cast<const QAbstractButton*>(widget)) {
    object.insert(QStringLiteral("checkable"), button->isCheckable());
    object.insert(QStringLiteral("checked"), button->isChecked());
  }
  if (const auto* combo = qobject_cast<const QComboBox*>(widget)) {
    object.insert(QStringLiteral("currentIndex"), combo->currentIndex());
    object.insert(QStringLiteral("currentText"), combo->currentText());
  }
  if (const auto* spin = qobject_cast<const QSpinBox*>(widget)) {
    object.insert(QStringLiteral("value"), spin->value());
  }
  if (const auto* doubleSpin = qobject_cast<const QDoubleSpinBox*>(widget)) {
    object.insert(QStringLiteral("value"), doubleSpin->value());
  }
  if (const auto* lineEdit = qobject_cast<const QLineEdit*>(widget)) {
    object.insert(QStringLiteral("value"), lineEdit->text());
    object.insert(QStringLiteral("placeholderText"), lineEdit->placeholderText());
  }

  return object;
}

int scoreUiWidgetMatch(const QWidget* widget, const QString& normalizedQuery, const QString& strippedQuery) {
  const QString normalizedObjectName = normalizeUiLookupText(widget->objectName());
  const QString normalizedText = normalizeUiLookupText(widgetDisplayText(widget));
  const QString normalizedToolTip = normalizeUiLookupText(widget->toolTip());
  const QString normalizedParentPath = normalizeUiLookupText(widgetParentPath(widget));

  if (normalizedQuery.isEmpty()) return 0;

  int score = 0;
  if (!normalizedText.isEmpty() && normalizedText.contains(normalizedQuery)) score += 120;
  if (!normalizedObjectName.isEmpty() && normalizedObjectName.contains(normalizedQuery)) score += 100;
  if (!normalizedToolTip.isEmpty() && normalizedToolTip.contains(normalizedQuery)) score += 60;
  if (!normalizedParentPath.isEmpty() && normalizedParentPath.contains(normalizedQuery)) score += 40;

  if (!strippedQuery.isEmpty()) {
    if (!normalizedText.isEmpty() && normalizedText.contains(strippedQuery)) score += 180;
    if (!normalizedObjectName.isEmpty() && normalizedObjectName.contains(strippedQuery)) score += 140;
    if (!normalizedToolTip.isEmpty() && normalizedToolTip.contains(strippedQuery)) score += 80;
    if (!normalizedParentPath.isEmpty() && normalizedParentPath.contains(strippedQuery)) score += 60;
  }

  const QStringList keywords = strippedQuery.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
  for (const QString& keyword : keywords) {
    if (keyword.size() < 2) continue;
    if (normalizedText.contains(keyword)) score += 40;
    if (normalizedObjectName.contains(keyword)) score += 28;
    if (normalizedToolTip.contains(keyword)) score += 16;
    if (normalizedParentPath.contains(keyword)) score += 12;
  }

  const bool toggleIntent = looksLikeToggleIntent(normalizedQuery);
  const bool waveformContext = looksLikeWaveformContext(normalizedQuery);
  const auto* abstractButton = qobject_cast<const QAbstractButton*>(widget);
  const bool isToggleWidget = qobject_cast<const QCheckBox*>(widget)
    || qobject_cast<const QRadioButton*>(widget)
    || (abstractButton && abstractButton->isCheckable());

  if (toggleIntent && isToggleWidget) score += 220;
  if (toggleIntent && !isToggleWidget && normalizedText.contains(QStringLiteral("设置"))) score -= 160;
  if (toggleIntent && !isToggleWidget && normalizedObjectName.contains(QStringLiteral("set"))) score -= 120;

  if (waveformContext && (normalizedParentPath.contains(QStringLiteral("tab_3")) || normalizedParentPath.contains(QStringLiteral("multi_channel_wave")))) {
    score += 140;
  }

  if (widgetMatchesSemanticKeyword(normalizedQuery, {QStringLiteral("采样平均"), QStringLiteral("平均")})
      && widgetMatchesSemanticKeyword(normalizedText + QStringLiteral(" ") + normalizedObjectName, {QStringLiteral("采样平均"), QStringLiteral("平均"), QStringLiteral("avg")})) {
    score += 180;
  }
  if (widgetMatchesSemanticKeyword(normalizedQuery, {QStringLiteral("24位数据"), QStringLiteral("24位")})
      && widgetMatchesSemanticKeyword(normalizedText + QStringLiteral(" ") + normalizedObjectName, {QStringLiteral("24位数据"), QStringLiteral("24位"), QStringLiteral("bit24")})) {
    score += 180;
  }
  if (widgetMatchesSemanticKeyword(normalizedQuery, {QStringLiteral("归一化")})
      && widgetMatchesSemanticKeyword(normalizedText + QStringLiteral(" ") + normalizedObjectName, {QStringLiteral("归一化"), QStringLiteral("normalize")})) {
    score += 180;
  }
  if (widgetMatchesSemanticKeyword(normalizedQuery, {QStringLiteral("数字平均")})
      && widgetMatchesSemanticKeyword(normalizedText + QStringLiteral(" ") + normalizedObjectName, {QStringLiteral("数字平均"), QStringLiteral("num_avg"), QStringLiteral("numavg")})) {
    score += 180;
  }

  return score;
}

int scoreCmdTemplateMatch(const CmdTemplate& cmdTemplate, const QString& normalizedQuery, const QString& strippedQuery) {
  const QString normalizedCategory = normalizeUiLookupText(QString::fromStdString(cmdTemplate.category));
  const QString normalizedName = normalizeUiLookupText(QString::fromStdString(cmdTemplate.name));
  const QString normalizedRaw = normalizeUiLookupText(QString::fromStdString(cmdTemplate.raw));
  const QString normalizedDesc = normalizeUiLookupText(QString::fromStdString(cmdTemplate.desc));

  if (normalizedQuery.isEmpty()) return 0;

  int score = 0;
  if (!normalizedCategory.isEmpty() && normalizedCategory.contains(normalizedQuery)) score += 100;
  if (!normalizedDesc.isEmpty() && normalizedDesc.contains(normalizedQuery)) score += 220;
  if (!normalizedRaw.isEmpty() && normalizedRaw.contains(normalizedQuery)) score += 160;
  if (!normalizedName.isEmpty() && normalizedName.contains(normalizedQuery)) score += 120;

  if (!strippedQuery.isEmpty()) {
    if (!normalizedCategory.isEmpty() && normalizedCategory.contains(strippedQuery)) score += 120;
    if (!normalizedDesc.isEmpty() && normalizedDesc.contains(strippedQuery)) score += 260;
    if (!normalizedRaw.isEmpty() && normalizedRaw.contains(strippedQuery)) score += 180;
    if (!normalizedName.isEmpty() && normalizedName.contains(strippedQuery)) score += 140;
  }

  const QStringList keywords = strippedQuery.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
  for (const QString& keyword : keywords) {
    if (keyword.size() < 2) continue;
    if (normalizedCategory.contains(keyword)) score += 20;
    if (normalizedDesc.contains(keyword)) score += 50;
    if (normalizedRaw.contains(keyword)) score += 35;
    if (normalizedName.contains(keyword)) score += 24;
  }

  return score;
}

QJsonObject describeCmdTemplate(const CmdTemplate& cmdTemplate) {
  const QString category = QString::fromStdString(cmdTemplate.category);
  const QString name = QString::fromStdString(cmdTemplate.name);
  const QString raw = QString::fromStdString(cmdTemplate.raw);
  const QString desc = QString::fromStdString(cmdTemplate.desc);

  QJsonObject object;
  object.insert(QStringLiteral("entryType"), QStringLiteral("at_template"));
  object.insert(QStringLiteral("category"), category);
  object.insert(QStringLiteral("templateName"), name);
  object.insert(QStringLiteral("rawTemplate"), raw);
  object.insert(QStringLiteral("description"), desc);
  object.insert(QStringLiteral("sourceButtonText"), QStringLiteral("请选择AT指令"));
  object.insert(QStringLiteral("sourceButtonObjectName"), QStringLiteral("pushButton_3"));
  object.insert(QStringLiteral("targetInputObjectName"), QStringLiteral("textEdit_3"));
  object.insert(QStringLiteral("sendButtonObjectName"), QStringLiteral("send_cmd_btn"));
  return object;
}

struct PopupLauncherDescriptor {
  QString widgetObjectName;
  QString buttonText;
  QString dialogTitle;
  QStringList keywords;
  QString summary;
  QString sourceType;
};

QVector<PopupLauncherDescriptor> popupLauncherDescriptors() {
  return {
    {QStringLiteral("pushButton_3"), QStringLiteral("请选择AT指令"), QStringLiteral("选择AT指令"), {QStringLiteral("AT指令"), QStringLiteral("模板"), QStringLiteral("SD卡数据上传")}, QStringLiteral("wifi 页 AT 指令模板选择器，数据源来自 cmd_templates，可搜索中文说明、英文指令名和原始模板。"), QStringLiteral("cmd_templates")},
    {QStringLiteral("ip_combo_2"), QStringLiteral("请选择设备"), QStringLiteral("选择设备"), {QStringLiteral("选择设备"), QStringLiteral("目标设备"), QStringLiteral("在线设备")}, QStringLiteral("wifi 页目标设备选择器，数据源来自当前在线设备列表。"), QStringLiteral("online_devices")},
    {QStringLiteral("poll_configuration"), QStringLiteral("轮询配置"), QStringLiteral("选择要轮询的设备"), {QStringLiteral("轮询"), QStringLiteral("选择要轮询的设备")}, QStringLiteral("轮询设备选择器，支持从在线设备中多选目标。"), QStringLiteral("online_devices")},
    {QStringLiteral("set_SampleRate"), QStringLiteral("设置采样率"), QStringLiteral("设置采样率"), {QStringLiteral("采样率"), QStringLiteral("采样"), QStringLiteral("SPS")}, QStringLiteral("采样率设置窗口，会弹出枚举项供选择，并可继续确认是否群发。"), QStringLiteral("input_dialog")},
    {QStringLiteral("set_gain"), QStringLiteral("设置增益"), QStringLiteral("设置增益"), {QStringLiteral("增益"), QStringLiteral("GAIN")}, QStringLiteral("增益设置窗口，先在本地弹窗选参数，再决定单发或群发。"), QStringLiteral("custom_dialog")},
    {QStringLiteral("set_sleep"), QStringLiteral("设置睡眠时间"), QStringLiteral("设置睡眠时间"), {QStringLiteral("睡眠"), QStringLiteral("休眠")}, QStringLiteral("睡眠时间设置窗口，先输入睡眠参数，再决定单发或群发。"), QStringLiteral("custom_dialog")},
    {QStringLiteral("set_offset"), QStringLiteral("设置偏移"), QStringLiteral("设置偏移"), {QStringLiteral("偏移"), QStringLiteral("offset")}, QStringLiteral("偏移设置窗口，会弹出整数输入框，再决定单发或群发。"), QStringLiteral("input_dialog")},
    {QStringLiteral("choose_uuid"), QStringLiteral("选择UUID"), QStringLiteral("选择 UWB 基站 UUID"), {QStringLiteral("基站UUID"), QStringLiteral("选择UUID"), QStringLiteral("UWB 基站")}, QStringLiteral("UWB 基站 UUID 选择窗口，用于挑选已知设备/基站。"), QStringLiteral("uwb_device_picker")},
    {QStringLiteral("select_all_para"), QStringLiteral("状态查看"), QStringLiteral("选择低功耗模式设备"), {QStringLiteral("低功耗模式设备"), QStringLiteral("低功耗")}, QStringLiteral("低功耗多设备选择窗口，用于限制多通道波形绘制目标。"), QStringLiteral("online_devices")},
    {QStringLiteral("adjustment_mode"), QStringLiteral("进入调节模式"), QStringLiteral("自动调节结果"), {QStringLiteral("调节模式"), QStringLiteral("自动调节")}, QStringLiteral("自动调节流程会在执行后弹出结果窗口显示每台设备结果。"), QStringLiteral("result_dialog")}
  };
}

int scorePopupLauncherMatch(const PopupLauncherDescriptor& descriptor, const QString& normalizedQuery, const QString& strippedQuery) {
  int score = 0;
  const QString buttonText = normalizeUiLookupText(descriptor.buttonText);
  const QString dialogTitle = normalizeUiLookupText(descriptor.dialogTitle);
  const QString objectName = normalizeUiLookupText(descriptor.widgetObjectName);
  const QString summary = normalizeUiLookupText(descriptor.summary);

  if (buttonText.contains(normalizedQuery)) score += 120;
  if (dialogTitle.contains(normalizedQuery)) score += 180;
  if (objectName.contains(normalizedQuery)) score += 100;
  if (summary.contains(normalizedQuery)) score += 70;

  if (!strippedQuery.isEmpty()) {
    if (buttonText.contains(strippedQuery)) score += 160;
    if (dialogTitle.contains(strippedQuery)) score += 220;
    if (objectName.contains(strippedQuery)) score += 120;
    if (summary.contains(strippedQuery)) score += 90;
  }

  for (const QString& keyword : descriptor.keywords) {
    const QString normalizedKeyword = normalizeUiLookupText(keyword);
    if (normalizedQuery.contains(normalizedKeyword) || normalizedKeyword.contains(normalizedQuery)) score += 55;
    if (!strippedQuery.isEmpty() && (strippedQuery.contains(normalizedKeyword) || normalizedKeyword.contains(strippedQuery))) score += 65;
  }

  const bool toggleIntent = looksLikeToggleIntent(normalizedQuery);
  const bool waveformContext = looksLikeWaveformContext(normalizedQuery);
  if (toggleIntent && (buttonText.contains(QStringLiteral("设置")) || dialogTitle.contains(QStringLiteral("设置")) || objectName.contains(QStringLiteral("set")))) {
    score -= 220;
  }
  if (waveformContext && !(objectName.contains(QStringLiteral("tab_3")) || summary.contains(QStringLiteral("多通道波形")))) {
    score -= 80;
  }

  return score;
}

QJsonObject describePopupLauncher(const PopupLauncherDescriptor& descriptor) {
  return QJsonObject{
    {QStringLiteral("entryType"), QStringLiteral("popup_launcher")},
    {QStringLiteral("widgetObjectName"), descriptor.widgetObjectName},
    {QStringLiteral("buttonText"), descriptor.buttonText},
    {QStringLiteral("dialogTitle"), descriptor.dialogTitle},
    {QStringLiteral("summary"), descriptor.summary},
    {QStringLiteral("sourceType"), descriptor.sourceType}
  };
}

QList<QWidget*> findSupportedUiWidgets(const QObject* root) {
  QList<QWidget*> widgets;
  const auto allWidgets = root->findChildren<QWidget*>();
  for (QWidget* widget : allWidgets) {
    if (!widget) continue;
    if (qobject_cast<QAbstractButton*>(widget) ||
        qobject_cast<QComboBox*>(widget) ||
        qobject_cast<QSpinBox*>(widget) ||
        qobject_cast<QDoubleSpinBox*>(widget) ||
        qobject_cast<QLineEdit*>(widget)) {
      widgets.push_back(widget);
    }
  }
  return widgets;
}

QByteArray buildAgentAtCommandPacket(const QString& raw) {
  if (raw.trimmed().isEmpty()) return {};

  const QStringList parts = raw.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
  QByteArray packet(19, 0);
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = 0;

  const QString cmd = (parts.size() > 0) ? parts[0].mid(3) : QString();
  for (int index = 0; index < cmd.size() && index < 4; ++index) {
    packet[4 + index] = cmd.at(index).toLatin1();
  }

  quint64 param = 0;
  if (parts.size() > 1) {
    bool ok = false;
    if (parts[1].startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
      param = parts[1].toULongLong(&ok, 16);
    } else {
      param = parts[1].toULongLong(&ok, 10);
    }
    if (!ok) return {};
  }

  for (int index = 0; index < 8; ++index) {
    packet[8 + index] = static_cast<char>((param >> (8 * index)) & 0xFF);
  }
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  return packet;
}

struct ParsedUiAtCommand {
  bool valid = false;
  QString templateName;
  QString paramToken;
  quint64 paramValue = 0;
  QString normalizedCommand;
  QString description;
};

QString normalizeUiAtTemplateName(QString text) {
  text = text.trimmed().toUpper();
  if (text.isEmpty()) return QString();
  if (!text.startsWith(QStringLiteral("AT+"))) {
    text.prepend(QStringLiteral("AT+"));
  }
  const QString body = text.mid(3);
  if (body.isEmpty() || body.size() > 4) return QString();
  for (const QChar ch : body) {
    if (!ch.isLetter()) return QString();
  }
  return QStringLiteral("AT+") + body;
}

bool parseUiAtParamToken(QString token, quint64* valueOut, QString* normalizedTokenOut = nullptr) {
  if (!valueOut) return false;
  token = token.trimmed();
  if (token.isEmpty()) return false;

  bool ok = false;
  quint64 value = 0;
  if (token.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
    value = token.toULongLong(&ok, 16);
    if (ok && normalizedTokenOut) {
      *normalizedTokenOut = QStringLiteral("0x%1").arg(value, 0, 16).toUpper();
    }
  } else {
    value = token.toULongLong(&ok, 10);
    if (ok && normalizedTokenOut) {
      *normalizedTokenOut = QString::number(value);
    }
  }
  if (!ok) return false;
  *valueOut = value;
  return true;
}

bool parseUiAtCommandText(const QString& raw, ParsedUiAtCommand* parsedOut) {
  if (!parsedOut) return false;
  const QStringList parts = raw.trimmed().split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
  if (parts.isEmpty()) return false;

  const QString templateName = normalizeUiAtTemplateName(parts.first());
  if (templateName.isEmpty()) return false;

  ParsedUiAtCommand parsed;
  parsed.valid = true;
  parsed.templateName = templateName;
  parsed.paramToken = QStringLiteral("0");
  parsed.paramValue = 0;
  if (parts.size() > 1) {
    if (!parseUiAtParamToken(parts.at(1), &parsed.paramValue, &parsed.paramToken)) return false;
  }
  if (parts.size() > 2) return false;
  parsed.normalizedCommand = QStringLiteral("%1 %2").arg(parsed.templateName, QString::number(parsed.paramValue));
  *parsedOut = parsed;
  return true;
}

QString describeUiAtCommand(const QString& templateName, quint64 paramValue) {
  for (const auto& cmdTemplate : cmd_templates) {
    ParsedUiAtCommand parsed;
    if (!parseUiAtCommandText(QString::fromStdString(cmdTemplate.raw), &parsed)) continue;
    if (parsed.templateName == templateName && parsed.paramValue == paramValue) {
      return QString::fromStdString(cmdTemplate.desc);
    }
  }
  const QString body = templateName.startsWith(QStringLiteral("AT+")) ? templateName.mid(3) : templateName;
  if (body == QStringLiteral("FILE") && paramValue == 0x1FFFu) return QStringLiteral("SD卡数据文件上传");
  if (body == QStringLiteral("UUID")) return QStringLiteral("获取设备UUID");
  if (body == QStringLiteral("CFG")) return QStringLiteral("设备配置 (CFG)");
  if (body == QStringLiteral("DATA")) return QStringLiteral("数据采样 (DATA)");
  if (body == QStringLiteral("WIFI")) return QStringLiteral("WiFi 管理 (WIFI)");
  if (body == QStringLiteral("TCP")) return QStringLiteral("TCP 控制 (TCP)");
  if (body == QStringLiteral("REC")) return QStringLiteral("记录控制 (REC)");
  if (body == QStringLiteral("GAIN")) return QStringLiteral("采样增益 (GAIN)");
  if (body == QStringLiteral("BAT")) return QStringLiteral("上传电池电压 (BAT)");
  if (body == QStringLiteral("NTP")) return QStringLiteral("NTP 时间同步");
  if (body == QStringLiteral("PPS")) return QStringLiteral("PPS 同步");
  if (body == QStringLiteral("LED")) return QStringLiteral("LED 闪灯");
  if (body == QStringLiteral("AVG")) return QStringLiteral("请求平均值");
  if (body == QStringLiteral("SLEP")) return QStringLiteral("休眠模式");
  if (body == QStringLiteral("CDRF")) return QStringLiteral("查询 CPU 漂移状态");
  if (body == QStringLiteral("TSRC")) return QStringLiteral("授时来源开关：NTP=1、RMT=2、UWB=4、GPS=8，允许来源相加（0～15）");
  if (!body.isEmpty()) return QStringLiteral("AT 指令 (%1)").arg(body);
  return QStringLiteral("自定义/未知指令");
}

bool parseUiAtPacket(const QByteArray& bytes, ParsedUiAtCommand* parsedOut) {
  if (!parsedOut || bytes.size() < 19) return false;
  if (!(bytes[0] == 'A' && bytes[1] == 'T' && bytes[2] == '+' && bytes[3] == 0x00
        && bytes[16] == 'E' && bytes[17] == 'A' && bytes[18] == 'T')) {
    return false;
  }

  QByteArray nameBytes;
  for (int index = 4; index < 8; ++index) {
    const char ch = bytes[index];
    if (ch == 0x00) break;
    if (!(ch >= 'A' && ch <= 'Z')) return false;
    nameBytes.push_back(ch);
  }
  if (nameBytes.isEmpty()) return false;

  // AT+FILE 0x1FFF uses the legacy SD-upload sentinel encoding rather than
  // the normal little-endian parameter representation:
  // FF FF FF FF FF FF FF 1F. Decode it back to 0x1FFF so repeated uploads
  // also reset the dialog-dismissed state and reopen the statistics window.
  bool isSdFileUpload = nameBytes == QByteArrayLiteral("FILE");
  if (isSdFileUpload) {
    for (int index = 0; index < 7; ++index) {
      if (static_cast<unsigned char>(bytes[8 + index]) != 0xFFu) {
        isSdFileUpload = false;
        break;
      }
    }
    if (static_cast<unsigned char>(bytes[15]) != 0x1Fu) isSdFileUpload = false;
  }

  quint64 paramValue = isSdFileUpload ? 0x1FFFu : 0u;
  if (!isSdFileUpload) {
    for (int index = 0; index < 8; ++index) {
      paramValue |= (static_cast<quint64>(static_cast<unsigned char>(bytes[8 + index])) << (8 * index));
    }
  }

  ParsedUiAtCommand parsed;
  parsed.valid = true;
  parsed.templateName = QStringLiteral("AT+") + QString::fromLatin1(nameBytes);
  parsed.paramValue = paramValue;
  parsed.paramToken = isSdFileUpload ? QStringLiteral("0x1FFF") : QString::number(paramValue);
  parsed.normalizedCommand = QStringLiteral("%1 %2").arg(parsed.templateName, parsed.paramToken);
  parsed.description = describeUiAtCommand(parsed.templateName, parsed.paramValue);
  *parsedOut = parsed;
  return true;
}

QString agentSensorActionLabel(const QString& action) {
  if (action == QStringLiteral("start_sampling")) return QStringLiteral("开始采样");
  if (action == QStringLiteral("stop_sampling")) return QStringLiteral("停止采样");
  if (action == QStringLiteral("start_realtime_upload")) return QStringLiteral("开始实时上传");
  if (action == QStringLiteral("stop_realtime_upload")) return QStringLiteral("停止实时上传");
  if (action == QStringLiteral("request_status")) return QStringLiteral("请求状态包");
  return action;
}

QString agentSensorActionCommand(const QString& action) {
  if (action == QStringLiteral("start_sampling")) return QStringLiteral("AT+DATA 1");
  if (action == QStringLiteral("stop_sampling")) return QStringLiteral("AT+DATA 0");
  if (action == QStringLiteral("start_realtime_upload")) return QStringLiteral("AT+DATA 3");
  if (action == QStringLiteral("stop_realtime_upload")) return QStringLiteral("AT+DATA 2");
  if (action == QStringLiteral("request_status")) return QStringLiteral("AT+STA 3 (STS3)");
  return QString();
}

bool looksLikeSensorCycleTestRequest(const QString& text) {
  const QString normalized = normalizeUiLookupText(text);
  const bool mentionsLoop = normalized.contains(QStringLiteral("循环"))
    || normalized.contains(QStringLiteral("轮"))
    || normalized.contains(QStringLiteral("测试"))
    || normalized.contains(QStringLiteral("多次"))
    || normalized.contains(QStringLiteral("反复"));
  const bool mentionsCollection = normalized.contains(QStringLiteral("采样"))
    || normalized.contains(QStringLiteral("采集"))
    || normalized.contains(QStringLiteral("传感器"))
    || normalized.contains(QStringLiteral("上传"))
    || normalized.contains(QStringLiteral("实时上传"));
  return mentionsLoop && mentionsCollection;
}

int extractRequestedRoundCount(const QString& text, int defaultValue = 5) {
  const QRegularExpression re(QStringLiteral("(\\d+)\\s*轮"));
  const QRegularExpressionMatch match = re.match(text);
  if (match.hasMatch()) {
    bool ok = false;
    const int value = match.captured(1).toInt(&ok);
    if (ok && value > 0) return value;
  }
  const QString normalized = normalizeUiLookupText(text);
  if (normalized.contains(QStringLiteral("多次"))
      || normalized.contains(QStringLiteral("反复"))
      || normalized.contains(QStringLiteral("持续测试"))
      || normalized.contains(QStringLiteral("连续测试"))) {
    return qMax(defaultValue, 10);
  }
  return defaultValue;
}

void waitAgentMs(int waitMs) {
  if (waitMs <= 0) return;
  QEventLoop loop;
  QTimer::singleShot(waitMs, &loop, &QEventLoop::quit);
  loop.exec();
}

}

QJsonObject AppWindow::agentGetOnlineDevices(bool refreshFirst) {
  if (refreshFirst) requestList();

  const auto formatConnectedAtDisplay = [](const QString& rawText) {
    if (rawText.trimmed().isEmpty()) return QStringLiteral("未记录");

    const QString normalized = rawText.trimmed();
    const QStringList formats = {
      QStringLiteral("yyyy-MM-dd HH:mm:ss"),
      QStringLiteral("yyyy/MM/dd HH:mm:ss"),
      QStringLiteral("yyyy-MM-ddTHH:mm:ss"),
      QStringLiteral("yyyy-MM-ddTHH:mm:ss.zzz")
    };
    for (const QString& format : formats) {
      const QDateTime parsed = QDateTime::fromString(normalized, format);
      if (parsed.isValid()) return parsed.toString(QStringLiteral("MM-dd HH:mm:ss"));
    }
    return normalized;
  };

  const auto normalizeIpText = [](QString text) {
    text = text.trimmed();
    if (text.startsWith(QStringLiteral("tcp://"), Qt::CaseInsensitive)) {
      text.remove(0, 6);
    }
    return text;
  };

  QJsonArray devices;
  int serial = 0;
  for (const QString& ip : lastSensors_) {
    ++serial;
    QString uuid6 = ip_uuid_suffix_.value(ip);
    QString connectedAtText;

    for (auto it = cachedDeviceStatsRows_.cbegin(); it != cachedDeviceStatsRows_.cend(); ++it) {
      const auto& row = it.value();
      if (!row.connected) continue;
      if (normalizeIpText(row.ip) == normalizeIpText(ip)) {
        if (uuid6.isEmpty()) uuid6 = row.uuid6;
        connectedAtText = row.connectedAtText;
        break;
      }
      if (!uuid6.isEmpty() && normalizeUuid6(row.uuid6) == normalizeUuid6(uuid6)) {
        connectedAtText = row.connectedAtText;
      }
    }

    QJsonObject device;
    device.insert(QStringLiteral("serial"), serial);
    device.insert(QStringLiteral("ip"), ip);
    device.insert(QStringLiteral("uuid6"), uuid6);
    device.insert(QStringLiteral("time"), formatConnectedAtDisplay(connectedAtText));
    device.insert(QStringLiteral("online"), true);
    devices.append(device);
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("refreshRequested"), refreshFirst},
    {QStringLiteral("count"), devices.size()},
    {QStringLiteral("devices"), devices}
  };
}

QJsonObject AppWindow::agentResolveUiWorkflow(const QJsonObject& args) const {
  const QString query = args.value(QStringLiteral("query")).toString().trimmed();
  const bool skipCompoundPlanning = args.value(QStringLiteral("skipCompoundPlanning")).toBool(false);
  const QString normalizedQuery = query.simplified();
  if (normalizedQuery.contains(QStringLiteral("测距")) || normalizedQuery.contains(QStringLiteral("uwb"))) {
    if (normalizedQuery.contains(QStringLiteral("状态"))
        || normalizedQuery.contains(QStringLiteral("进度"))
        || normalizedQuery.contains(QStringLiteral("结果"))
        || normalizedQuery.contains(QStringLiteral("到哪"))) {
      return QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("matched"), true},
        {QStringLiteral("query"), query},
        {QStringLiteral("nextAction"), QJsonObject{
          {QStringLiteral("toolName"), QStringLiteral("get_auto_uwb_session_state")},
          {QStringLiteral("arguments"), QJsonObject()}
        }},
        {QStringLiteral("reasoning"), QStringLiteral("已识别为自动测距状态查询，直接读取当前或最近一次自动测距会话状态。")}
      };
    }
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("nextAction"), QJsonObject{
        {QStringLiteral("toolName"), QStringLiteral("start_auto_uwb_measure")},
        {QStringLiteral("arguments"), QJsonObject{
          {QStringLiteral("measureChannel"), 4},
          {QStringLiteral("prioritizeKnownBaseStations"), normalizedQuery.contains(QStringLiteral("基站优先"))},
          {QStringLiteral("sendGroupsInParallel"), normalizedQuery.contains(QStringLiteral("并行")) || normalizedQuery.contains(QStringLiteral("分组"))}
        }}
      }},
      {QStringLiteral("reasoning"), QStringLiteral("已识别为自动测距请求，优先走真实自动测距工具；该动作默认要求确认后再执行。")}
    };
  }
  if (looksLikeSensorCycleTestRequest(query)) {
    const QString sendMode = inferSendModeFromText(query);
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("nextAction"), QJsonObject{
        {QStringLiteral("toolName"), QStringLiteral("run_sensor_collection_cycle_test")},
        {QStringLiteral("arguments"), QJsonObject{
          {QStringLiteral("rounds"), extractRequestedRoundCount(query, 5)},
          {QStringLiteral("applyToAll"), sendMode == QStringLiteral("all") || query.contains(QStringLiteral("都需要")) || query.contains(QStringLiteral("两台"))},
          {QStringLiteral("refreshFirst"), true}
        }}
      }},
      {QStringLiteral("reasoning"), QStringLiteral("已识别为采样/上传循环测试请求，优先走本地高阶循环测试工具，避免模型手动拆分每轮动作。")}
    };
  }

  if (!skipCompoundPlanning) {
    const QStringList clauses = splitCompoundUiClauses(query);
    if (clauses.size() > 1) {
      QJsonArray planSteps;
      QJsonArray clauseRelations;
      QStringList reasoningParts;
      QString previousClause;
      QJsonObject previousStep;
      bool allSupported = true;
      for (const QString& rawClause : clauses) {
        const QString clause = inheritClauseSubject(previousClause, rawClause.simplified());
        const QJsonObject clauseResult = agentResolveUiWorkflow(QJsonObject{
          {QStringLiteral("query"), clause},
          {QStringLiteral("skipCompoundPlanning"), true}
        });
        const QJsonObject nextAction = clauseResult.value(QStringLiteral("nextAction")).toObject();
        const QString toolName = nextAction.value(QStringLiteral("toolName")).toString().trimmed();
        if (!clauseResult.value(QStringLiteral("matched")).toBool(false)
            || nextAction.isEmpty()
            || !supportsCompoundPlanTool(toolName)) {
          allSupported = false;
          break;
        }

        QJsonObject plannedStep = nextAction;
        QJsonObject stepArgs = plannedStep.value(QStringLiteral("arguments")).toObject();
        stepArgs.insert(QStringLiteral("query"), clause);
        plannedStep.insert(QStringLiteral("arguments"), stepArgs);
        plannedStep.insert(QStringLiteral("clause"), clause);
        planSteps.append(plannedStep);
        reasoningParts << QStringLiteral("%1 -> %2").arg(clause, toolName);

        if (!previousStep.isEmpty()) {
          clauseRelations.append(analyzeCompoundRelation(previousClause, previousStep, clause, plannedStep));
        }
        previousClause = clause;
        previousStep = plannedStep;
      }

      if (allSupported && planSteps.size() > 1) {
        return QJsonObject{
          {QStringLiteral("ok"), true},
          {QStringLiteral("matched"), true},
          {QStringLiteral("query"), query},
          {QStringLiteral("compound"), true},
          {QStringLiteral("clauses"), QJsonArray::fromStringList(clauses)},
          {QStringLiteral("clauseRelations"), clauseRelations},
          {QStringLiteral("nextAction"), QJsonObject{
            {QStringLiteral("toolName"), QStringLiteral("execute_ui_action")},
            {QStringLiteral("arguments"), QJsonObject{
              {QStringLiteral("actionName"), QStringLiteral("execute_compound_plan")},
              {QStringLiteral("query"), query},
              {QStringLiteral("steps"), planSteps},
              {QStringLiteral("clauseRelations"), clauseRelations}
            }}
          }},
          {QStringLiteral("reasoning"), QStringLiteral("已拆分复合语句并完成关系分析：%1").arg(reasoningParts.join(QStringLiteral("；")))}
        };
      }
    }
  }

  const QJsonObject inspectResult = agentInspectUiAction(QJsonObject{{QStringLiteral("query"), query}});

  QJsonObject nextAction;
  QString reasoning;
  if (inspectResult.contains(QStringLiteral("bestTemplate"))) {
    const QJsonObject bestTemplate = inspectResult.value(QStringLiteral("bestTemplate")).toObject();
    const QString sendMode = inferSendModeFromText(query);
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("send_at_template")},
      {QStringLiteral("arguments"), QJsonObject{
        {QStringLiteral("query"), query},
        {QStringLiteral("rawTemplate"), bestTemplate.value(QStringLiteral("rawTemplate")).toString()},
        {QStringLiteral("sendMode"), sendMode},
        {QStringLiteral("applyToAll"), sendMode == QStringLiteral("all")}
      }}
    };
    reasoning = QStringLiteral("已匹配到 AT 指令模板，必须优先走专用模板发送工具，禁止再点开 AT 选择弹窗或继续拆分 UI 步骤。");
  } else if (inspectResult.contains(QStringLiteral("bestPopupLauncher"))) {
    const QJsonObject bestPopup = inspectResult.value(QStringLiteral("bestPopupLauncher")).toObject();
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("execute_ui_action")},
      {QStringLiteral("arguments"), QJsonObject{
        {QStringLiteral("widgetObjectName"), bestPopup.value(QStringLiteral("widgetObjectName")).toString()},
        {QStringLiteral("operation"), QStringLiteral("click")},
        {QStringLiteral("query"), query}
      }}
    };
    reasoning = QStringLiteral("已匹配到弹窗入口，下一步应先打开对应窗口，再继续解析窗口内控件。");
  } else if (inspectResult.contains(QStringLiteral("bestMatch"))) {
    const QJsonObject bestMatch = inspectResult.value(QStringLiteral("bestMatch")).toObject();
    const QJsonObject suggested = bestMatch.value(QStringLiteral("suggestedExecution")).toObject();
    QJsonObject execArgs = suggested;
    execArgs.insert(QStringLiteral("query"), query);
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("execute_ui_action")},
      {QStringLiteral("arguments"), execArgs}
    };
    reasoning = QStringLiteral("已匹配到主窗口控件，可直接执行建议动作。");
  } else if (inspectResult.value(QStringLiteral("actionName")).toString() == QStringLiteral("query_sensor_battery")) {
    const QString sendMode = inferSendModeFromText(query);
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("query_sensor_battery")},
      {QStringLiteral("arguments"), QJsonObject{
        {QStringLiteral("applyToAll"), sendMode != QStringLiteral("single")},
        {QStringLiteral("waitMs"), 1800}
      }}
    };
    reasoning = QStringLiteral("已匹配到专用设备电压查询工具，直接下发 AT+BAT 0 并把反馈汇总回 Agent 对话。");
  } else if (inspectResult.value(QStringLiteral("actionName")).toString() == QStringLiteral("get_online_devices")) {
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("get_online_devices")},
      {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("refreshFirst"), false}}}
    };
    reasoning = QStringLiteral("已匹配到在线设备查询工具，直接读取当前在线设备列表。");
  } else if (inspectResult.value(QStringLiteral("actionName")).toString() == QStringLiteral("get_recent_logs")) {
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("get_recent_logs")},
      {QStringLiteral("arguments"), inspectResult.value(QStringLiteral("suggestedArguments")).toObject()}
    };
    reasoning = QStringLiteral("已匹配到最近日志查询工具，直接读取日志摘要。");
  } else if (inspectResult.value(QStringLiteral("actionName")).toString() == QStringLiteral("get_known_base_stations")) {
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("get_known_base_stations")},
      {QStringLiteral("arguments"), QJsonObject()}
    };
    reasoning = QStringLiteral("已匹配到已知基站查询工具，直接读取已知基站配置。");
  } else if (inspectResult.value(QStringLiteral("actionName")).toString() == QStringLiteral("get_auto_uwb_session_state")) {
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("get_auto_uwb_session_state")},
      {QStringLiteral("arguments"), QJsonObject()}
    };
    reasoning = QStringLiteral("已匹配到自动测距状态查询工具，直接读取最近一次自动测距会话状态。");
  } else if (inspectResult.value(QStringLiteral("actionName")).toString() == QStringLiteral("get_sensor_collection_status")) {
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("get_sensor_collection_status")},
      {QStringLiteral("arguments"), inspectResult.value(QStringLiteral("suggestedArguments")).toObject()}
    };
    reasoning = QStringLiteral("已匹配到传感器采样/上传状态查询工具，直接读取当前状态。");
  } else if (inspectResult.value(QStringLiteral("actionName")).toString() == QStringLiteral("control_sensor_collection")) {
    QJsonObject controlArgs = inspectResult.value(QStringLiteral("suggestedArguments")).toObject();
    if (!controlArgs.contains(QStringLiteral("applyToAll"))) {
      controlArgs.insert(QStringLiteral("applyToAll"), inferSendModeFromText(query) != QStringLiteral("single"));
    }
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("control_sensor_collection")},
      {QStringLiteral("arguments"), controlArgs}
    };
    reasoning = QStringLiteral("已匹配到传感器采样/上传控制工具，默认未指定目标时按群发执行。");
  } else if (!inspectResult.value(QStringLiteral("actionName")).toString().trimmed().isEmpty()) {
    const QString actionName = inspectResult.value(QStringLiteral("actionName")).toString().trimmed();
    QJsonObject actionArguments = inspectResult.value(QStringLiteral("suggestedArguments")).toObject();
    actionArguments.insert(QStringLiteral("actionName"), actionName);
    actionArguments.insert(QStringLiteral("query"), query);
    nextAction = QJsonObject{
      {QStringLiteral("toolName"), QStringLiteral("execute_ui_action")},
      {QStringLiteral("arguments"), actionArguments}
    };
    reasoning = QStringLiteral("已识别到现有 UI/业务 actionName，按通用 UI 动作工具执行。actionName=%1").arg(actionName);
  }

  return QJsonObject{
    {QStringLiteral("ok"), inspectResult.value(QStringLiteral("ok")).toBool(false)},
    {QStringLiteral("matched"), inspectResult.value(QStringLiteral("matched")).toBool(false)},
    {QStringLiteral("query"), query},
    {QStringLiteral("inspectResult"), inspectResult},
    {QStringLiteral("nextAction"), nextAction},
    {QStringLiteral("reasoning"), reasoning}
  };
}

QJsonObject AppWindow::agentInspectUiAction(const QJsonObject& args) const {
  QString query = args.value(QStringLiteral("query")).toString().trimmed();
  query.replace(QStringLiteral("底通"), QStringLiteral("低通"));
  query.replace(QStringLiteral("高同"), QStringLiteral("高通"));
  const QString normalized = normalizeUiLookupText(query);
  const QString strippedQuery = stripUiActionWords(query);
  bool inferredCheckedOk = false;
  const bool inferredChecked = inferCheckedStateFromText(query, &inferredCheckedOk);

  if (query.contains(QStringLiteral("UDP广播")) || normalized.contains(QStringLiteral("udp"))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("actionName"), QStringLiteral("udp_broadcast")},
      {QStringLiteral("buttonText"), QStringLiteral("UDP广播")},
      {QStringLiteral("buttonObjectName"), QStringLiteral("udp_brod")},
      {QStringLiteral("handler"), QStringLiteral("AppWindow::onUdpBrod")},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("logicSummary"), QStringLiteral("该按钮会向 backend 发送 request: { id=ui-udp-brod, action=udp_brod }，并在主日志追加“已请求后端执行 UDP 广播 TCPCONNECT (12345，严格10字节)” 。")}
    };
  }

  if (normalized.contains(QStringLiteral("ota"))
      || query.contains(QStringLiteral("固件"))
      || query.contains(QStringLiteral("升级"))) {
    const bool flashOnly = query.contains(QStringLiteral("烧录"))
      || normalized.contains(QStringLiteral("flash"))
      || query.contains(QStringLiteral("触发"));
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("actionName"), flashOnly ? QStringLiteral("ota_flash") : QStringLiteral("ota_upload")},
      {QStringLiteral("buttonText"), flashOnly ? QStringLiteral("OTA烧录") : QStringLiteral("OTA固件上传")},
      {QStringLiteral("buttonObjectName"), flashOnly ? QStringLiteral("ota_flash") : QStringLiteral("send_ota")},
      {QStringLiteral("handler"), flashOnly ? QStringLiteral("AppWindow::onOtaFlashClicked") : QStringLiteral("AppWindow::onSendOtaClicked")},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("logicSummary"), flashOnly
        ? QStringLiteral("该动作复用现有 OTA SD 槽位烧录触发流程，会弹出槽位和群发确认，并向 backend 下发 ota_sd_flash/ota_sd_flash_broadcast。")
        : QStringLiteral("该动作复用现有 OTA 固件上传流程，会选择 bin 文件、槽位、包长和发送目标，并向 backend 下发 ota_start。")}
    };
  }

  const bool asksWhereResult = normalized.contains(QStringLiteral("哪里"))
    || normalized.contains(QStringLiteral("在哪"))
    || normalized.contains(QStringLiteral("结果"));

  if ((query.contains(QStringLiteral("在线")) || query.contains(QStringLiteral("设备列表")))
      && !asksWhereResult) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), QStringLiteral("get_online_devices")},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为在线设备列表查询，优先读取当前在线设备信息。")}
    };
  }

  if (normalized.contains(QStringLiteral("最近日志"))
      || normalized.contains(QStringLiteral("日志"))
      || normalized.contains(QStringLiteral("失败原因"))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), QStringLiteral("get_recent_logs")},
      {QStringLiteral("suggestedArguments"), QJsonObject{{QStringLiteral("maxLines"), 40}}},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为最近日志/失败原因查询，优先读取本地日志汇总。")}
    };
  }

  if (normalized.contains(QStringLiteral("已知基站"))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), QStringLiteral("get_known_base_stations")},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为已知基站查询，优先读取已缓存基站配置。")}
    };
  }

  if ((normalized.contains(QStringLiteral("测距")) || normalized.contains(QStringLiteral("uwb")))
      && (normalized.contains(QStringLiteral("状态"))
          || normalized.contains(QStringLiteral("进度"))
          || normalized.contains(QStringLiteral("结果"))
          || normalized.contains(QStringLiteral("到哪")))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), QStringLiteral("get_auto_uwb_session_state")},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为自动测距状态查询，优先读取最近一次自动测距会话状态。")}
    };
  }

  if ((normalized.contains(QStringLiteral("采集")) || normalized.contains(QStringLiteral("采样")) || normalized.contains(QStringLiteral("上传")))
      && normalized.contains(QStringLiteral("状态"))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), QStringLiteral("get_sensor_collection_status")},
      {QStringLiteral("suggestedArguments"), QJsonObject{{QStringLiteral("refreshFirst"), false}}},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为采样/上传状态查询，优先读取当前传感器采集状态。")}
    };
  }

  const bool applyToAll = inferSendModeFromText(query) != QStringLiteral("single");
  if (normalized.contains(QStringLiteral("开始采样")) || normalized.contains(QStringLiteral("开启采样"))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), QStringLiteral("control_sensor_collection")},
      {QStringLiteral("suggestedArguments"), QJsonObject{{QStringLiteral("action"), QStringLiteral("start_sampling")}, {QStringLiteral("applyToAll"), applyToAll}}},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为开始采样请求，默认未指定目标时按群发处理。")}
    };
  }

  if (normalized.contains(QStringLiteral("停止采样")) || normalized.contains(QStringLiteral("关闭采样"))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), QStringLiteral("control_sensor_collection")},
      {QStringLiteral("suggestedArguments"), QJsonObject{{QStringLiteral("action"), QStringLiteral("stop_sampling")}, {QStringLiteral("applyToAll"), applyToAll}}},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为停止采样请求，默认未指定目标时按群发处理。")}
    };
  }

  if (normalized.contains(QStringLiteral("停止上传")) || normalized.contains(QStringLiteral("关闭上传")) || normalized.contains(QStringLiteral("停止实时上传")) || normalized.contains(QStringLiteral("关闭实时上传"))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), QStringLiteral("control_sensor_collection")},
      {QStringLiteral("suggestedArguments"), QJsonObject{{QStringLiteral("action"), QStringLiteral("stop_realtime_upload")}, {QStringLiteral("applyToAll"), applyToAll}}},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为停止实时上传请求，默认未指定目标时按群发处理。")}
    };
  }

  if (normalized.contains(QStringLiteral("开始上传")) || normalized.contains(QStringLiteral("开启上传")) || normalized.contains(QStringLiteral("开始实时上传")) || normalized.contains(QStringLiteral("开启实时上传"))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), QStringLiteral("control_sensor_collection")},
      {QStringLiteral("suggestedArguments"), QJsonObject{{QStringLiteral("action"), QStringLiteral("start_realtime_upload")}, {QStringLiteral("applyToAll"), applyToAll}}},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为开始实时上传请求，默认未指定目标时按群发处理。")}
    };
  }

  const bool asksEnableFilter = query.contains(QStringLiteral("打开"))
    || query.contains(QStringLiteral("开启"))
    || query.contains(QStringLiteral("启用"))
    || query.contains(QStringLiteral("勾选"));
  const bool asksDisableFilter = query.contains(QStringLiteral("关闭"))
    || query.contains(QStringLiteral("禁用"))
    || query.contains(QStringLiteral("取消"));
  const bool mentionsLowpass = query.contains(QStringLiteral("低通"));
  const bool mentionsHighpass = query.contains(QStringLiteral("高通"));
  if (query.contains(QStringLiteral("滤波")) && mentionsLowpass && mentionsHighpass) {
    QJsonObject suggestedArguments;
    if ((query.contains(QStringLiteral("关闭低通")) || query.contains(QStringLiteral("禁用低通")) || query.contains(QStringLiteral("取消低通")))) {
      suggestedArguments.insert(QStringLiteral("lowpassEnabled"), false);
    } else if (query.contains(QStringLiteral("打开低通")) || query.contains(QStringLiteral("开启低通")) || query.contains(QStringLiteral("启用低通"))) {
      suggestedArguments.insert(QStringLiteral("lowpassEnabled"), true);
    }
    if ((query.contains(QStringLiteral("关闭高通")) || query.contains(QStringLiteral("禁用高通")) || query.contains(QStringLiteral("取消高通")))) {
      suggestedArguments.insert(QStringLiteral("highpassEnabled"), false);
    } else if (query.contains(QStringLiteral("打开高通")) || query.contains(QStringLiteral("开启高通")) || query.contains(QStringLiteral("启用高通"))) {
      suggestedArguments.insert(QStringLiteral("highpassEnabled"), true);
    }

    const QRegularExpression lowpassValuePattern(QStringLiteral("低通[^\\d-]*(-?\\d+(?:\\.\\d+)?)\\s*(?:hz|HZ|Hz|赫兹)?"));
    const QRegularExpression highpassValuePattern(QStringLiteral("高通[^\\d-]*(-?\\d+(?:\\.\\d+)?)\\s*(?:hz|HZ|Hz|赫兹)?"));
    const QRegularExpressionMatch lowpassValueMatch = lowpassValuePattern.match(query);
    const QRegularExpressionMatch highpassValueMatch = highpassValuePattern.match(query);
    if (lowpassValueMatch.hasMatch()) suggestedArguments.insert(QStringLiteral("lowpassValueText"), lowpassValueMatch.captured(1));
    if (highpassValueMatch.hasMatch()) suggestedArguments.insert(QStringLiteral("highpassValueText"), highpassValueMatch.captured(1));

    if (!suggestedArguments.isEmpty()) {
      return QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("matched"), true},
        {QStringLiteral("query"), query},
        {QStringLiteral("canExecute"), true},
        {QStringLiteral("actionName"), QStringLiteral("configure_filter_modes")},
        {QStringLiteral("suggestedArguments"), suggestedArguments},
        {QStringLiteral("logicSummary"), QStringLiteral("已识别为复合滤波模式设置请求，可同时切换低通/高通并设置各自截止频率。")}
      };
    }
  }
  if ((mentionsLowpass || mentionsHighpass)
      && query.contains(QStringLiteral("滤波"))
      && (asksEnableFilter || asksDisableFilter)
      && !query.contains(QRegularExpression(QStringLiteral("\\d")))) {
    const bool lowpass = mentionsLowpass;
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("actionName"), asksDisableFilter
        ? (lowpass ? QStringLiteral("disable_lowpass_filter") : QStringLiteral("disable_highpass_filter"))
        : (lowpass ? QStringLiteral("enable_lowpass_filter") : QStringLiteral("enable_highpass_filter"))},
      {QStringLiteral("logicSummary"), asksDisableFilter
        ? (lowpass
          ? QStringLiteral("已识别为关闭低通滤波请求，优先直接取消勾选低通滤波复选框。")
          : QStringLiteral("已识别为关闭高通滤波请求，优先直接取消勾选高通滤波复选框。"))
        : (lowpass
          ? QStringLiteral("已识别为打开低通滤波请求，优先直接勾选低通滤波复选框。")
          : QStringLiteral("已识别为打开高通滤波请求，优先直接勾选高通滤波复选框。"))}
    };
  }

  const QRegularExpression numericValuePattern(QStringLiteral("(-?\\d+(?:\\.\\d+)?)\\s*(?:hz|HZ|Hz|赫兹)?"));
  const QRegularExpressionMatch numericValueMatch = numericValuePattern.match(query);
  if (numericValueMatch.hasMatch()
      && (mentionsLowpass || mentionsHighpass)
      && (query.contains(QStringLiteral("参数"))
          || query.contains(QStringLiteral("频率"))
          || query.contains(QStringLiteral("填"))
          || query.contains(QStringLiteral("设"))
          || normalized.contains(QStringLiteral("hz")))) {
    const bool lowpass = mentionsLowpass && !mentionsHighpass;
    const QString valueText = numericValueMatch.captured(1);
    if (asksEnableFilter && (mentionsLowpass ^ mentionsHighpass)) {
      return QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("matched"), true},
        {QStringLiteral("query"), query},
        {QStringLiteral("canExecute"), true},
        {QStringLiteral("actionName"), lowpass ? QStringLiteral("configure_lowpass_filter") : QStringLiteral("configure_highpass_filter")},
        {QStringLiteral("suggestedArguments"), QJsonObject{
          {QStringLiteral("enabled"), true},
          {QStringLiteral("valueText"), valueText}
        }},
        {QStringLiteral("logicSummary"), lowpass
          ? QStringLiteral("已识别为复合低通滤波指令：需要同时勾选低通滤波并填写低通截止频率。")
          : QStringLiteral("已识别为复合高通滤波指令：需要同时勾选高通滤波并填写高通截止频率。")}
      };
    }
    const QString widgetObjectName = lowpass ? QStringLiteral("lowcutEdit") : QStringLiteral("highcutEdit");
    const QString label = lowpass ? QStringLiteral("低通滤波参数") : QStringLiteral("高通滤波参数");
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("bestMatch"), QJsonObject{
        {QStringLiteral("text"), label},
        {QStringLiteral("widgetObjectName"), widgetObjectName},
        {QStringLiteral("controlType"), QStringLiteral("lineEdit")},
        {QStringLiteral("score"), 1000},
        {QStringLiteral("suggestedExecution"), QJsonObject{
          {QStringLiteral("widgetObjectName"), widgetObjectName},
          {QStringLiteral("controlType"), QStringLiteral("lineEdit")},
          {QStringLiteral("operation"), QStringLiteral("set_text")},
          {QStringLiteral("text"), valueText}
        }}
      }},
      {QStringLiteral("logicSummary"), QStringLiteral("已识别为滤波参数输入框设置请求，优先设置参数输入框，不改变滤波启用复选框。")}
    };
  }

  struct TemplateCandidate {
    const CmdTemplate* cmdTemplate = nullptr;
    int score = 0;
  };
  QVector<TemplateCandidate> templateCandidates;
  templateCandidates.reserve(static_cast<int>(cmd_templates.size()));
  for (const auto& cmdTemplate : cmd_templates) {
    const int score = scoreCmdTemplateMatch(cmdTemplate, normalized, strippedQuery);
    if (score <= 0) continue;
    templateCandidates.push_back({&cmdTemplate, score});
  }
  std::sort(templateCandidates.begin(), templateCandidates.end(), [](const TemplateCandidate& left, const TemplateCandidate& right) {
    if (left.score != right.score) return left.score > right.score;
    return QString::fromStdString(left.cmdTemplate->raw) < QString::fromStdString(right.cmdTemplate->raw);
  });

  if (!templateCandidates.isEmpty()) {
    QJsonArray templateMatches;
    const int templateLimit = std::min(static_cast<int>(templateCandidates.size()), 8);
    for (int index = 0; index < templateLimit; ++index) {
      QJsonObject item = describeCmdTemplate(*templateCandidates.at(index).cmdTemplate);
      item.insert(QStringLiteral("score"), templateCandidates.at(index).score);
      item.insert(QStringLiteral("suggestedExecution"), QJsonObject{
        {QStringLiteral("actionName"), QStringLiteral("apply_at_template")},
        {QStringLiteral("rawTemplate"), item.value(QStringLiteral("rawTemplate")).toString()},
        {QStringLiteral("triggerSend"), false},
        {QStringLiteral("sendMode"), inferSendModeFromText(query)}
      });
      templateMatches.append(item);
    }

    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("bestTemplate"), templateMatches.first().toObject()},
      {QStringLiteral("templateMatches"), templateMatches},
      {QStringLiteral("logicSummary"), QStringLiteral("已在 wifi 页的 AT 指令模板列表中找到匹配项，可按现有 pushButton_3 -> textEdit_3 -> send_cmd_btn 流程执行。")}
    };
  }

  QVector<QJsonObject> popupMatchesSorted;
  for (const auto& descriptor : popupLauncherDescriptors()) {
    const int score = scorePopupLauncherMatch(descriptor, normalized, strippedQuery);
    if (score <= 0) continue;
    QJsonObject item = describePopupLauncher(descriptor);
    item.insert(QStringLiteral("score"), score);
    item.insert(QStringLiteral("suggestedExecution"), QJsonObject{
      {QStringLiteral("widgetObjectName"), descriptor.widgetObjectName},
      {QStringLiteral("operation"), QStringLiteral("click")}
    });
    popupMatchesSorted.push_back(item);
  }
  std::sort(popupMatchesSorted.begin(), popupMatchesSorted.end(), [](const QJsonObject& left, const QJsonObject& right) {
    return left.value(QStringLiteral("score")).toInt() > right.value(QStringLiteral("score")).toInt();
  });
  QJsonArray matches;
  struct Candidate {
    QWidget* widget = nullptr;
    int score = 0;
  };
  QVector<Candidate> candidates;

  const QList<QWidget*> widgets = findSupportedUiWidgets(this);
  for (QWidget* widget : widgets) {
    const int score = scoreUiWidgetMatch(widget, normalized, strippedQuery);
    if (score <= 0) continue;
    candidates.push_back({widget, score});
  }

  std::sort(candidates.begin(), candidates.end(), [](const Candidate& left, const Candidate& right) {
    if (left.score != right.score) return left.score > right.score;
    return left.widget->objectName() < right.widget->objectName();
  });

  const int limit = std::min(static_cast<int>(candidates.size()), 8);
  for (int index = 0; index < limit; ++index) {
    QJsonObject item = describeUiWidget(candidates.at(index).widget);
    item.insert(QStringLiteral("score"), candidates.at(index).score);

    QJsonObject suggestedExecution;
    suggestedExecution.insert(QStringLiteral("widgetObjectName"), item.value(QStringLiteral("widgetObjectName")).toString());
    suggestedExecution.insert(QStringLiteral("controlType"), item.value(QStringLiteral("controlType")).toString());
    if (item.value(QStringLiteral("controlType")).toString() == QStringLiteral("checkbox") ||
        item.value(QStringLiteral("controlType")).toString() == QStringLiteral("radio") ||
        item.value(QStringLiteral("controlType")).toString() == QStringLiteral("checkable_button")) {
      suggestedExecution.insert(QStringLiteral("operation"), QStringLiteral("set_checked"));
      if (inferredCheckedOk) suggestedExecution.insert(QStringLiteral("checked"), inferredChecked);
    } else {
      suggestedExecution.insert(QStringLiteral("operation"), QStringLiteral("click"));
    }
    item.insert(QStringLiteral("suggestedExecution"), suggestedExecution);
    matches.append(item);
  }

  if (query.contains(QStringLiteral("电压")) || normalized.contains(QStringLiteral("battery"))) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("actionName"), QStringLiteral("query_sensor_battery")},
      {QStringLiteral("buttonText"), QStringLiteral("请选择设备 / 查看设备电压相关指令")},
      {QStringLiteral("buttonObjectName"), QStringLiteral("textEdit_3 + send_all/send_one")},
      {QStringLiteral("handler"), QStringLiteral("AppWindow::onSendAll / AppWindow::onSendOne")},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("logicSummary"), QStringLiteral("现有 UI 电压查询是通过构造并下发 AT+BAT 0 原始 19 字节命令包实现，agent 已接入专用 BAT 查询工具。")}
    };
  }

  if (!matches.isEmpty()) {
    const int bestWidgetScore = matches.first().toObject().value(QStringLiteral("score")).toInt();
    const int bestPopupScore = popupMatchesSorted.isEmpty()
      ? std::numeric_limits<int>::min()
      : popupMatchesSorted.first().value(QStringLiteral("score")).toInt();

    if (bestWidgetScore >= bestPopupScore) {
      QJsonObject best = matches.first().toObject();
      return QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("matched"), true},
        {QStringLiteral("query"), query},
        {QStringLiteral("canExecute"), true},
        {QStringLiteral("bestMatch"), best},
        {QStringLiteral("matches"), matches},
        {QStringLiteral("logicSummary"), QStringLiteral("已根据控件类型、页面上下文和语义相似度选中最接近的本地控件，可直接执行。")}
      };
    }
  }

  if (!popupMatchesSorted.isEmpty()) {
    QJsonArray popupMatches;
    const int popupLimit = std::min(static_cast<int>(popupMatchesSorted.size()), 8);
    for (int index = 0; index < popupLimit; ++index) popupMatches.append(popupMatchesSorted.at(index));
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("matched"), true},
      {QStringLiteral("query"), query},
      {QStringLiteral("canExecute"), true},
      {QStringLiteral("bestPopupLauncher"), popupMatches.first().toObject()},
      {QStringLiteral("popupLaunchers"), popupMatches},
      {QStringLiteral("logicSummary"), QStringLiteral("已根据页面上下文和语义相似度选中最接近的弹窗入口控件，可先打开窗口再继续执行。")}
    };
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("matched"), false},
    {QStringLiteral("query"), query},
    {QStringLiteral("canExecute"), false},
    {QStringLiteral("error"), QStringLiteral("当前未找到与该请求直接对应的已桥接 UI 按钮/逻辑，请先在 UI 中确认具体按钮名称或操作路径。")}
  };
}

QJsonObject AppWindow::agentExecuteUiAction(const QJsonObject& args) {
  const QString actionName = args.value(QStringLiteral("actionName")).toString().trimmed();
  const QString widgetObjectName = args.value(QStringLiteral("widgetObjectName")).toString().trimmed();
  const QString operation = args.value(QStringLiteral("operation")).toString().trimmed();
  const QString query = args.value(QStringLiteral("query")).toString().trimmed();

  if (widgetObjectName == QStringLiteral("pushButton_3")) {
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("blocked"), true},
      {QStringLiteral("summary"), QStringLiteral("已阻止打开 AT 指令选择弹窗。这个入口背后是结构化模板库，agent 应直接使用 send_at_template 自动匹配并发送，不应再点击 pushButton_3。")}
    };
  }

  if (actionName == QStringLiteral("apply_at_template")) {
    const QString rawTemplate = args.value(QStringLiteral("rawTemplate")).toString().trimmed();
    if (rawTemplate.isEmpty()) {
      return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("缺少 rawTemplate，无法套用 AT 指令模板")}};
    }
    applyRawTemplateToTextEdit(rawTemplate);

    const bool triggerSend = args.value(QStringLiteral("triggerSend")).toBool(false);
    QString sendMode = args.value(QStringLiteral("sendMode")).toString().trimmed().toLower();
    if (sendMode.isEmpty()) {
      sendMode = inferSendModeFromText(query);
    }
    QString summary = QStringLiteral("已按 wifi 页现有流程把模板 %1 填入发送框。")
      .arg(rawTemplate);
    if (triggerSend) {
      if (sendMode == QStringLiteral("all")) {
        onSendAll();
        summary += QStringLiteral(" 已继续按群发按钮发送。") ;
      } else {
        onSendOne();
        summary += QStringLiteral(" 已继续按单发按钮发送。");
      }
    }

    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("summary"), summary},
      {QStringLiteral("actionName"), actionName},
      {QStringLiteral("rawTemplate"), rawTemplate},
      {QStringLiteral("triggerSend"), triggerSend},
      {QStringLiteral("sendMode"), sendMode.isEmpty() ? QStringLiteral("single") : sendMode},
      {QStringLiteral("targetInputObjectName"), QStringLiteral("textEdit_3")},
      {QStringLiteral("sendButtonObjectName"), (sendMode == QStringLiteral("all")) ? QStringLiteral("send_all_btn") : QStringLiteral("send_cmd_btn")}
    };
  }

  if (actionName == QStringLiteral("udp_broadcast")) {
    if (!(sock_ && sock_->state() == QAbstractSocket::ConnectedState)) {
      return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("backend 未连接，无法执行 UDP 广播")}};
    }
    onUdpBrod();
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("actionName"), actionName},
      {QStringLiteral("summary"), QStringLiteral("已按现有 UI 的 UDP广播 按钮逻辑请求后端执行 UDP 广播。")}
    };
  }

  if (actionName == QStringLiteral("ota_upload")) {
    onSendOtaClicked();
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("actionName"), actionName},
      {QStringLiteral("summary"), QStringLiteral("已按现有 UI 的 OTA 固件上传按钮逻辑进入固件选择/槽位/目标选择流程；若用户取消对话框，则不会下发 OTA。")}
    };
  }

  if (actionName == QStringLiteral("ota_flash")) {
    onOtaFlashClicked();
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("actionName"), actionName},
      {QStringLiteral("summary"), QStringLiteral("已按现有 UI 的 OTA 烧录按钮逻辑进入 SD 槽位烧录触发流程；若用户取消对话框，则不会下发烧录指令。")}
    };
  }

  if (actionName == QStringLiteral("execute_compound_plan")) {
    const QJsonArray steps = args.value(QStringLiteral("steps")).toArray();
    if (steps.isEmpty()) {
      return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("复合计划为空，无法执行")}};
    }

    QJsonArray results;
    QStringList summaries;
    for (int index = 0; index < steps.size(); ++index) {
      const QJsonObject step = steps.at(index).toObject();
      const QString toolName = step.value(QStringLiteral("toolName")).toString().trimmed();
      const QString clause = step.value(QStringLiteral("clause")).toString().trimmed();
      const QJsonObject stepArgs = step.value(QStringLiteral("arguments")).toObject();

      QJsonObject stepResult;
      if (toolName == QStringLiteral("execute_ui_action")) {
        if (stepArgs.value(QStringLiteral("actionName")).toString().trimmed() == QStringLiteral("execute_compound_plan")) {
          stepResult = QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("不支持嵌套复合计划")}};
        } else {
          stepResult = agentExecuteUiAction(stepArgs);
        }
      } else if (toolName == QStringLiteral("send_at_template")) {
        stepResult = agentSendAtTemplate(stepArgs);
      } else if (toolName == QStringLiteral("query_sensor_battery")) {
        stepResult = agentQuerySensorBattery(stepArgs);
      } else if (toolName == QStringLiteral("control_sensor_collection")) {
        stepResult = agentControlSensorCollection(stepArgs);
      } else if (toolName == QStringLiteral("get_sensor_collection_status")) {
        stepResult = agentGetSensorCollectionStatus(stepArgs.value(QStringLiteral("refreshFirst")).toBool(false));
      } else if (toolName == QStringLiteral("get_online_devices")) {
        stepResult = agentGetOnlineDevices(stepArgs.value(QStringLiteral("refreshFirst")).toBool(false));
      } else if (toolName == QStringLiteral("get_recent_logs")) {
        stepResult = agentGetRecentLogs(stepArgs.value(QStringLiteral("maxLines")).toInt(40));
      } else if (toolName == QStringLiteral("get_known_base_stations")) {
        stepResult = agentGetKnownBaseStationsTool();
      } else if (toolName == QStringLiteral("start_auto_uwb_measure")) {
        stepResult = agentStartAutoUwbMeasure(stepArgs);
      } else if (toolName == QStringLiteral("get_auto_uwb_session_state")) {
        stepResult = agentGetAutoUwbSessionState();
      } else {
        stepResult = QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("当前复合计划暂不支持该工具")}};
      }

      results.append(QJsonObject{
        {QStringLiteral("index"), index},
        {QStringLiteral("clause"), clause},
        {QStringLiteral("toolName"), toolName},
        {QStringLiteral("result"), stepResult}
      });
      if (!stepResult.value(QStringLiteral("ok")).toBool(false)) {
        return QJsonObject{
          {QStringLiteral("ok"), false},
          {QStringLiteral("actionName"), actionName},
          {QStringLiteral("error"), QStringLiteral("复合计划在第 %1 步失败：%2")
            .arg(index + 1)
            .arg(stepResult.value(QStringLiteral("error")).toString().trimmed().isEmpty()
              ? QStringLiteral("执行失败")
              : stepResult.value(QStringLiteral("error")).toString().trimmed())},
          {QStringLiteral("results"), results}
        };
      }

      const QString summary = stepResult.value(QStringLiteral("summary")).toString().trimmed();
      summaries << (summary.isEmpty() ? QStringLiteral("第 %1 步已完成").arg(index + 1) : summary);
    }

    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("actionName"), actionName},
      {QStringLiteral("summary"), QStringLiteral("已按复合语句顺序执行：%1").arg(summaries.join(QStringLiteral("；")))},
      {QStringLiteral("results"), results},
      {QStringLiteral("clauseRelations"), args.value(QStringLiteral("clauseRelations")).toArray()}
    };
  }

  if (actionName == QStringLiteral("enable_lowpass_filter")
      || actionName == QStringLiteral("enable_highpass_filter")
      || actionName == QStringLiteral("disable_lowpass_filter")
      || actionName == QStringLiteral("disable_highpass_filter")) {
    const bool lowpass = actionName == QStringLiteral("enable_lowpass_filter")
      || actionName == QStringLiteral("disable_lowpass_filter");
    const bool enabled = actionName == QStringLiteral("enable_lowpass_filter")
      || actionName == QStringLiteral("enable_highpass_filter");
    auto* filterCheck = findChild<QCheckBox*>(lowpass ? QStringLiteral("filterCheck") : QStringLiteral("highpassCheck"));
    if (!filterCheck) {
      return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("未找到滤波复选框，无法执行滤波启用动作")}};
    }
    filterCheck->setChecked(enabled);
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("actionName"), actionName},
      {QStringLiteral("summary"), lowpass
        ? (enabled ? QStringLiteral("已打开低通滤波。") : QStringLiteral("已关闭低通滤波。"))
        : (enabled ? QStringLiteral("已打开高通滤波。") : QStringLiteral("已关闭高通滤波。"))},
      {QStringLiteral("after"), QJsonObject{{QStringLiteral("checked"), filterCheck->isChecked()}}}
    };
  }

  if (actionName == QStringLiteral("configure_lowpass_filter") || actionName == QStringLiteral("configure_highpass_filter")) {
    const bool lowpass = actionName == QStringLiteral("configure_lowpass_filter");
    auto* filterCheck = findChild<QCheckBox*>(lowpass ? QStringLiteral("filterCheck") : QStringLiteral("highpassCheck"));
    auto* valueEdit = findChild<QLineEdit*>(lowpass ? QStringLiteral("lowcutEdit") : QStringLiteral("highcutEdit"));
    if (!filterCheck || !valueEdit) {
      return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("未找到滤波控件，无法执行复合滤波设置")}};
    }
    const QString valueText = args.value(QStringLiteral("valueText")).toString().trimmed();
    filterCheck->setChecked(args.value(QStringLiteral("enabled")).toBool(true));
    if (!valueText.isEmpty()) valueEdit->setText(valueText);
    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("actionName"), actionName},
      {QStringLiteral("summary"), lowpass ? QStringLiteral("已打开低通滤波，并设置低通截止频率。") : QStringLiteral("已打开高通滤波，并设置高通截止频率。")},
      {QStringLiteral("after"), QJsonObject{
        {QStringLiteral("checked"), filterCheck->isChecked()},
        {QStringLiteral("currentText"), valueEdit->text()}
      }}
    };
  }

  if (actionName == QStringLiteral("configure_filter_modes")) {
    auto* lowpassCheck = findChild<QCheckBox*>(QStringLiteral("filterCheck"));
    auto* highpassCheck = findChild<QCheckBox*>(QStringLiteral("highpassCheck"));
    auto* lowpassEdit = findChild<QLineEdit*>(QStringLiteral("lowcutEdit"));
    auto* highpassEdit = findChild<QLineEdit*>(QStringLiteral("highcutEdit"));
    if (!lowpassCheck || !highpassCheck || !lowpassEdit || !highpassEdit) {
      return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("未找到完整滤波控件，无法执行复合滤波设置")}};
    }

    if (args.contains(QStringLiteral("lowpassEnabled"))) lowpassCheck->setChecked(args.value(QStringLiteral("lowpassEnabled")).toBool());
    if (args.contains(QStringLiteral("highpassEnabled"))) highpassCheck->setChecked(args.value(QStringLiteral("highpassEnabled")).toBool());
    if (args.contains(QStringLiteral("lowpassValueText"))) lowpassEdit->setText(args.value(QStringLiteral("lowpassValueText")).toString());
    if (args.contains(QStringLiteral("highpassValueText"))) highpassEdit->setText(args.value(QStringLiteral("highpassValueText")).toString());

    QStringList changes;
    if (args.contains(QStringLiteral("lowpassEnabled"))) changes << QStringLiteral("低通=%1").arg(lowpassCheck->isChecked() ? QStringLiteral("开") : QStringLiteral("关"));
    if (args.contains(QStringLiteral("highpassEnabled"))) changes << QStringLiteral("高通=%1").arg(highpassCheck->isChecked() ? QStringLiteral("开") : QStringLiteral("关"));
    if (args.contains(QStringLiteral("lowpassValueText"))) changes << QStringLiteral("低通截止=%1").arg(lowpassEdit->text());
    if (args.contains(QStringLiteral("highpassValueText"))) changes << QStringLiteral("高通截止=%1").arg(highpassEdit->text());

    return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("actionName"), actionName},
      {QStringLiteral("summary"), QStringLiteral("已按请求更新滤波模式：%1。").arg(changes.join(QStringLiteral("，")))},
      {QStringLiteral("after"), QJsonObject{
        {QStringLiteral("lowpassChecked"), lowpassCheck->isChecked()},
        {QStringLiteral("highpassChecked"), highpassCheck->isChecked()},
        {QStringLiteral("lowpassValue"), lowpassEdit->text()},
        {QStringLiteral("highpassValue"), highpassEdit->text()}
      }}
    };
  }

  QWidget* widget = nullptr;
  if (!widgetObjectName.isEmpty()) {
    widget = findChild<QWidget*>(widgetObjectName);
  }

  if (!widget && !query.isEmpty()) {
    const QJsonObject inspectResult = agentInspectUiAction(QJsonObject{{QStringLiteral("query"), query}});
    if (inspectResult.value(QStringLiteral("matched")).toBool(false)) {
      const QJsonObject bestMatch = inspectResult.value(QStringLiteral("bestMatch")).toObject();
      const QString matchedObjectName = bestMatch.value(QStringLiteral("widgetObjectName")).toString();
      if (!matchedObjectName.isEmpty()) {
        widget = findChild<QWidget*>(matchedObjectName);
      }
    }
  }

  if (!widget) {
    return QJsonObject{
      {QStringLiteral("ok"), false},
      {QStringLiteral("error"), QStringLiteral("未找到可执行的 UI 控件：%1").arg(widgetObjectName.isEmpty() ? query : widgetObjectName)}
    };
  }

  const QString controlType = widgetKindName(widget);
  const QJsonObject before = describeUiWidget(widget);
  QString summary;

  if (auto* button = qobject_cast<QAbstractButton*>(widget)) {
    if (button->isCheckable() || controlType == QStringLiteral("checkbox") || controlType == QStringLiteral("radio")) {
      bool hasChecked = args.contains(QStringLiteral("checked"));
      bool checked = args.value(QStringLiteral("checked")).toBool();
      if (!hasChecked) {
        bool inferredOk = false;
        checked = inferCheckedStateFromText(query, &inferredOk);
        hasChecked = inferredOk;
      }
      if (!hasChecked && operation == QStringLiteral("toggle")) {
        checked = !button->isChecked();
        hasChecked = true;
      }
      if (hasChecked) {
        button->setChecked(checked);
        summary = QStringLiteral("已将 %1 %2。")
          .arg(widgetDisplayText(widget).isEmpty() ? widget->objectName() : widgetDisplayText(widget))
          .arg(checked ? QStringLiteral("设为勾选") : QStringLiteral("设为未勾选"));
      } else {
        button->click();
        summary = QStringLiteral("已点击可勾选控件 %1。")
          .arg(widgetDisplayText(widget).isEmpty() ? widget->objectName() : widgetDisplayText(widget));
      }
    } else {
      button->click();
      summary = QStringLiteral("已点击按钮 %1。")
        .arg(widgetDisplayText(widget).isEmpty() ? widget->objectName() : widgetDisplayText(widget));
    }
  } else if (auto* combo = qobject_cast<QComboBox*>(widget)) {
    if (args.contains(QStringLiteral("index"))) {
      combo->setCurrentIndex(args.value(QStringLiteral("index")).toInt(combo->currentIndex()));
    } else if (args.contains(QStringLiteral("text"))) {
      combo->setCurrentText(args.value(QStringLiteral("text")).toString());
    } else {
      return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("combobox 需要提供 index 或 text")}};
    }
    summary = QStringLiteral("已设置下拉框 %1。")
      .arg(widget->objectName());
  } else if (auto* spin = qobject_cast<QSpinBox*>(widget)) {
    spin->setValue(args.value(QStringLiteral("value")).toInt(spin->value()));
    summary = QStringLiteral("已设置数值控件 %1=%2。")
      .arg(widget->objectName())
      .arg(spin->value());
  } else if (auto* doubleSpin = qobject_cast<QDoubleSpinBox*>(widget)) {
    doubleSpin->setValue(args.value(QStringLiteral("value")).toDouble(doubleSpin->value()));
    summary = QStringLiteral("已设置数值控件 %1=%2。")
      .arg(widget->objectName())
      .arg(QString::number(doubleSpin->value(), 'f', 3));
  } else if (auto* lineEdit = qobject_cast<QLineEdit*>(widget)) {
    lineEdit->setText(args.value(QStringLiteral("text")).toString(lineEdit->text()));
    summary = QStringLiteral("已设置输入框 %1。")
      .arg(widget->objectName());
  } else {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("当前不支持执行该控件类型：%1").arg(controlType)}};
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("summary"), summary},
    {QStringLiteral("widgetObjectName"), widget->objectName()},
    {QStringLiteral("controlType"), controlType},
    {QStringLiteral("before"), before},
    {QStringLiteral("after"), describeUiWidget(widget)}
  };

  return QJsonObject{
    {QStringLiteral("ok"), false},
    {QStringLiteral("error"), QStringLiteral("当前未接入可执行的 UI 动作：%1").arg(actionName)}
  };
}

QJsonObject AppWindow::agentSendAtTemplate(const QJsonObject& args) {
  const QString query = args.value(QStringLiteral("query")).toString().trimmed();
  QString rawTemplate = args.value(QStringLiteral("rawTemplate")).toString().trimmed();
  QString sendMode = args.value(QStringLiteral("sendMode")).toString().trimmed().toLower();
  const auto normalizeIpText = [](QString text) {
    text = text.trimmed();
    if (text.startsWith(QStringLiteral("tcp://"), Qt::CaseInsensitive)) {
      text.remove(0, 6);
    }
    return text;
  };
  if (sendMode.isEmpty() && args.value(QStringLiteral("applyToAll")).toBool(false)) {
    sendMode = QStringLiteral("all");
  }
  if (sendMode.isEmpty()) {
    sendMode = inferSendModeFromText(query);
  }
  if (sendMode.isEmpty()) {
    sendMode = QStringLiteral("single");
  }

  const auto resolveTemplate = [&](const QString& searchText) -> const CmdTemplate* {
    if (searchText.trimmed().isEmpty()) return nullptr;
    const QString normalized = normalizeUiLookupText(searchText);
    const QString stripped = stripUiActionWords(searchText);
    const CmdTemplate* bestTemplate = nullptr;
    int bestScore = 0;
    for (const auto& cmdTemplate : cmd_templates) {
      const int score = scoreCmdTemplateMatch(cmdTemplate, normalized, stripped);
      if (score > bestScore) {
        bestScore = score;
        bestTemplate = &cmdTemplate;
      }
    }
    return bestTemplate;
  };

  const CmdTemplate* resolvedTemplate = nullptr;
  if (rawTemplate.isEmpty()) {
    resolvedTemplate = resolveTemplate(query);
    if (resolvedTemplate) {
      rawTemplate = QString::fromStdString(resolvedTemplate->raw);
    }
  } else {
    resolvedTemplate = resolveTemplate(rawTemplate);
  }

  if (rawTemplate.isEmpty()) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("未找到匹配的 AT 指令模板")}};
  }

  if (sendMode == QStringLiteral("single")) {
    QStringList targets;
    const QJsonArray targetArray = args.value(QStringLiteral("targets")).toArray();
    for (const QJsonValue& value : targetArray) {
      const QString text = value.toString().trimmed();
      if (!text.isEmpty()) targets.push_back(text);
    }
    const QString target = args.value(QStringLiteral("target")).toString().trimmed();
    if (!target.isEmpty()) targets.push_back(target);

    QStringList resolvedIps;
    for (const QString& item : targets) {
      const QString normalizedIp = normalizeIpText(item);
      if (lastSensors_.contains(normalizedIp)) {
        if (!resolvedIps.contains(normalizedIp)) resolvedIps.push_back(normalizedIp);
        continue;
      }
      const QString uuid6 = normalizeUuid6(item);
      if (uuid6.size() == 6) {
        for (const QString& ip : lastSensors_) {
          if (normalizeUuid6(ip_uuid_suffix_.value(ip)) == uuid6 && !resolvedIps.contains(ip)) {
            resolvedIps.push_back(ip);
          }
        }
      }
    }
    if (!resolvedIps.isEmpty()) {
      setSelectedIps2(resolvedIps);
    }
  }

  if (!(sock_ && sock_->state() == QAbstractSocket::ConnectedState)) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("backend 未连接，无法下发 AT 指令")}};
  }

  ParsedUiAtCommand parsed;
  if (!parseUiAtCommandText(rawTemplate, &parsed)) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("AT 模板格式无效：%1").arg(rawTemplate)}};
  }

  QJsonObject params;
  if (parsed.templateName.compare(QStringLiteral("AT+FILE"), Qt::CaseInsensitive) == 0
      && parsed.paramValue == 0x1FFFu) {
    prepareSdUploadDialogForNewUpload(90);
  }
  params.insert(QStringLiteral("templateName"), parsed.templateName);
  params.insert(QStringLiteral("paramValue"), parsed.paramToken);
  if (sendMode == QStringLiteral("all")) {
    params.insert(QStringLiteral("applyToAll"), true);
  } else {
    QJsonArray targets;
    for (const QString& ip : selected_ips2_) {
      if (!ip.trimmed().isEmpty()) targets.append(ip.trimmed());
    }
    if (targets.isEmpty() && !selected_ip2_.trimmed().isEmpty()) {
      targets.append(selected_ip2_.trimmed());
    }
    if (targets.isEmpty()) {
      return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("未匹配到任何目标设备")}};
    }
    params.insert(QStringLiteral("targets"), targets);
  }
  QJsonObject request;
  request.insert(QStringLiteral("kind"), QStringLiteral("request"));
  request.insert(QStringLiteral("id"), QStringLiteral("agent-send-at-template"));
  request.insert(QStringLiteral("action"), QStringLiteral("send_sensor_at_command"));
  request.insert(QStringLiteral("params"), params);
  sendJson(request);

  appendLog(QStringLiteral("[AGENT] 已请求 backend 执行传感器 AT 指令：%1").arg(parsed.normalizedCommand));

  const QString description = resolvedTemplate ? QString::fromStdString(resolvedTemplate->desc) : QString();
  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("query"), query},
    {QStringLiteral("rawTemplate"), rawTemplate},
    {QStringLiteral("templateName"), parsed.templateName},
    {QStringLiteral("paramValue"), parsed.paramToken},
    {QStringLiteral("description"), description},
    {QStringLiteral("sendMode"), sendMode},
    {QStringLiteral("summary"), QStringLiteral("已通过 backend control action 下发 %1，发送方式=%2。此步骤已经真正下发指令，后续不要再调用 inspect_ui_action、resolve_ui_workflow、execute_ui_action 去继续试探 AT 模板弹窗或发送框。")
      .arg(description.isEmpty() ? parsed.normalizedCommand : description)
      .arg(sendMode == QStringLiteral("all") ? QStringLiteral("群发") : QStringLiteral("单发"))}
  };
}

QJsonObject AppWindow::agentRunSensorCollectionCycleTest(const QJsonObject& args) {
  const int rounds = qBound(1, args.value(QStringLiteral("rounds")).toInt(5), 100);
  const int samplingWarmupMs = qBound(300, args.value(QStringLiteral("samplingWarmupMs")).toInt(1200), 10000);
  const int uploadObserveMs = qBound(300, args.value(QStringLiteral("uploadObserveMs")).toInt(1500), 10000);
  const int settleMs = qBound(200, args.value(QStringLiteral("settleMs")).toInt(800), 10000);
  const bool refreshFirst = args.value(QStringLiteral("refreshFirst")).toBool(true);
  const bool applyToAll = args.value(QStringLiteral("applyToAll")).toBool(true);

  if (refreshFirst) {
    requestList();
    waitAgentMs(350);
  }

  if (!(sock_ && sock_->state() == QAbstractSocket::ConnectedState)) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("backend 未连接，无法执行循环测试")}};
  }
  if (lastSensors_.isEmpty()) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("当前没有在线传感器设备")}};
  }

  QStringList requestedTargets;
  const QJsonArray targetArray = args.value(QStringLiteral("targets")).toArray();
  for (const QJsonValue& value : targetArray) {
    const QString token = value.toString().trimmed();
    if (!token.isEmpty()) requestedTargets << token;
  }
  const QString singleTarget = args.value(QStringLiteral("target")).toString().trimmed();
  if (!singleTarget.isEmpty()) requestedTargets << singleTarget;

  QStringList resolvedTargets;
  auto appendResolvedIp = [this, &resolvedTargets](const QString& token) {
    const QString normalizedToken = token.trimmed();
    if (normalizedToken.isEmpty()) return;
    if (lastSensors_.contains(normalizedToken)) {
      if (!resolvedTargets.contains(normalizedToken)) resolvedTargets << normalizedToken;
      return;
    }
    const QString normalizedUuid = normalizeUuid6(normalizedToken);
    if (normalizedUuid.size() == 6) {
      for (const QString& ip : lastSensors_) {
        if (normalizeUuid6(ip_uuid_suffix_.value(ip)) == normalizedUuid) {
          if (!resolvedTargets.contains(ip)) resolvedTargets << ip;
          return;
        }
      }
    }
  };
  for (const QString& token : requestedTargets) appendResolvedIp(token);
  const QStringList effectiveTargets = (applyToAll || resolvedTargets.isEmpty()) ? lastSensors_ : resolvedTargets;
  if (effectiveTargets.isEmpty()) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("未匹配到任何在线目标设备")}};
  }

  auto buildControlArgs = [&effectiveTargets, applyToAll](const QString& action) {
    QJsonObject controlArgs;
    controlArgs.insert(QStringLiteral("action"), action);
    controlArgs.insert(QStringLiteral("applyToAll"), applyToAll);
    if (!applyToAll) {
      QJsonArray targets;
      for (const QString& ip : effectiveTargets) targets.append(ip);
      controlArgs.insert(QStringLiteral("targets"), targets);
    }
    return controlArgs;
  };

  auto requestAndReadStatus = [this, &effectiveTargets, applyToAll, settleMs]() {
    QJsonObject requestArgs;
    requestArgs.insert(QStringLiteral("action"), QStringLiteral("request_status"));
    requestArgs.insert(QStringLiteral("applyToAll"), applyToAll);
    if (!applyToAll) {
      QJsonArray targets;
      for (const QString& ip : effectiveTargets) targets.append(ip);
      requestArgs.insert(QStringLiteral("targets"), targets);
    }
    agentControlSensorCollection(requestArgs);
    waitAgentMs(settleMs);
    return agentGetSensorCollectionStatus(false);
  };

  auto countSamplingMatches = [&effectiveTargets](const QJsonObject& statusResult, bool expectedSampling) {
    int matched = 0;
    const QJsonArray devices = statusResult.value(QStringLiteral("devices")).toArray();
    for (const QJsonValue& value : devices) {
      const QJsonObject device = value.toObject();
      const QString ip = device.value(QStringLiteral("ip")).toString();
      if (!effectiveTargets.contains(ip)) continue;
      if (device.value(QStringLiteral("samplingKnown")).toBool(false) && device.value(QStringLiteral("isSampling")).toBool(false) == expectedSampling) {
        ++matched;
      }
    }
    return matched;
  };

  const qint64 startedAt = QDateTime::currentMSecsSinceEpoch();
  QJsonArray roundsArray;
  int completedRounds = 0;
  bool stoppedEarly = false;
  QString failureReason;

  for (int round = 1; round <= rounds; ++round) {
    QJsonObject roundResult;
    roundResult.insert(QStringLiteral("round"), round);

    const QJsonObject startSamplingResult = agentControlSensorCollection(buildControlArgs(QStringLiteral("start_sampling")));
    waitAgentMs(samplingWarmupMs);
    const QJsonObject statusAfterStart = requestAndReadStatus();
    const int samplingOkCount = countSamplingMatches(statusAfterStart, true);

    const QJsonObject startUploadResult = agentControlSensorCollection(buildControlArgs(QStringLiteral("start_realtime_upload")));
    waitAgentMs(uploadObserveMs);

    const QJsonObject stopUploadResult = agentControlSensorCollection(buildControlArgs(QStringLiteral("stop_realtime_upload")));
    waitAgentMs(settleMs);

    const QJsonObject stopSamplingResult = agentControlSensorCollection(buildControlArgs(QStringLiteral("stop_sampling")));
    waitAgentMs(settleMs);
    const QJsonObject statusAfterStop = requestAndReadStatus();
    const int stopOkCount = countSamplingMatches(statusAfterStop, false);

    const bool roundOk = startSamplingResult.value(QStringLiteral("ok")).toBool(false)
      && startUploadResult.value(QStringLiteral("ok")).toBool(false)
      && stopUploadResult.value(QStringLiteral("ok")).toBool(false)
      && stopSamplingResult.value(QStringLiteral("ok")).toBool(false)
      && samplingOkCount == effectiveTargets.size()
      && stopOkCount == effectiveTargets.size();

    roundResult.insert(QStringLiteral("ok"), roundOk);
    roundResult.insert(QStringLiteral("startSamplingOk"), startSamplingResult.value(QStringLiteral("ok")).toBool(false));
    roundResult.insert(QStringLiteral("startUploadOk"), startUploadResult.value(QStringLiteral("ok")).toBool(false));
    roundResult.insert(QStringLiteral("stopUploadOk"), stopUploadResult.value(QStringLiteral("ok")).toBool(false));
    roundResult.insert(QStringLiteral("stopSamplingOk"), stopSamplingResult.value(QStringLiteral("ok")).toBool(false));
    roundResult.insert(QStringLiteral("samplingStatusVerifiedCount"), samplingOkCount);
    roundResult.insert(QStringLiteral("stopStatusVerifiedCount"), stopOkCount);
    roundResult.insert(QStringLiteral("targetCount"), effectiveTargets.size());
    roundResult.insert(QStringLiteral("uploadValidation"), QStringLiteral("当前 UI 抑制 sensor_rx 逐包日志，工具仅验证命令执行与采样状态切换，无法仅凭日志自动证明上传数据量"));
    roundsArray.append(roundResult);

    if (!roundOk) {
      stoppedEarly = true;
      failureReason = QStringLiteral("第 %1 轮校验失败：采样启动校验=%2/%3，停止校验=%4/%5")
        .arg(round)
        .arg(samplingOkCount)
        .arg(effectiveTargets.size())
        .arg(stopOkCount)
        .arg(effectiveTargets.size());
      agentControlSensorCollection(buildControlArgs(QStringLiteral("stop_realtime_upload")));
      waitAgentMs(settleMs);
      agentControlSensorCollection(buildControlArgs(QStringLiteral("stop_sampling")));
      break;
    }

    completedRounds = round;
  }

  const qint64 finishedAt = QDateTime::currentMSecsSinceEpoch();
  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("roundsPlanned"), rounds},
    {QStringLiteral("roundsCompleted"), completedRounds},
    {QStringLiteral("stoppedEarly"), stoppedEarly},
    {QStringLiteral("targetCount"), effectiveTargets.size()},
    {QStringLiteral("broadcast"), applyToAll || resolvedTargets.isEmpty()},
    {QStringLiteral("targets"), QJsonArray::fromStringList(effectiveTargets)},
    {QStringLiteral("startedAt"), QDateTime::fromMSecsSinceEpoch(startedAt).toString(QStringLiteral("MM-dd HH:mm:ss"))},
    {QStringLiteral("finishedAt"), QDateTime::fromMSecsSinceEpoch(finishedAt).toString(QStringLiteral("MM-dd HH:mm:ss"))},
    {QStringLiteral("failureReason"), failureReason},
    {QStringLiteral("rounds"), roundsArray},
    {QStringLiteral("limitations"), QStringLiteral("本工具已加入等待与采样状态校验；但由于当前 UI 抑制 sensor_rx 逐包日志，它不能把“已开始上传”自动等价为“数据链路已完整通过”。")},
    {QStringLiteral("summary"), stoppedEarly
      ? QStringLiteral("循环测试提前停止：计划 %1 轮，实际完成 %2 轮。%3").arg(rounds).arg(completedRounds).arg(failureReason)
      : QStringLiteral("循环测试已完成：实际执行 %1/%2 轮，所有已执行轮次都通过采样状态校验。").arg(completedRounds).arg(rounds)}
  };
}

QJsonObject AppWindow::agentGetSensorCollectionStatus(bool refreshFirst) const {
  if (refreshFirst) {
    const_cast<AppWindow*>(this)->requestList();
  }

  QJsonArray devices;
  int samplingCount = 0;
  int knownStatusCount = 0;
  int uploadCount = 0;

  for (int index = 0; index < lastSensors_.size(); ++index) {
    const QString& ip = lastSensors_.at(index);
    const QString uuid6 = normalizeUuid6(ip_uuid_suffix_.value(ip));
    const auto statusIt = latestPositionStatusByUuid_.constFind(uuid6);
    const bool hasStatus = !uuid6.isEmpty() && statusIt != latestPositionStatusByUuid_.cend();

    QString timeText = QStringLiteral("未记录");
    QString connectedAtText;
    for (auto it = cachedDeviceStatsRows_.cbegin(); it != cachedDeviceStatsRows_.cend(); ++it) {
      const auto& row = it.value();
      if (!row.connected) continue;
      if (row.ip.trimmed() == ip.trimmed() || (!uuid6.isEmpty() && normalizeUuid6(row.uuid6) == uuid6)) {
        connectedAtText = row.connectedAtText;
        break;
      }
    }
    if (hasStatus && !statusIt.value().timeText.trimmed().isEmpty()) {
      timeText = statusIt.value().timeText.trimmed();
    } else if (!connectedAtText.trimmed().isEmpty()) {
      timeText = connectedAtText.trimmed();
    }

    int isSampling = -1;
    int gain = -1;
    qint64 batteryMv = latestBatteryMvByIp_.value(ip, -1);
    if (hasStatus) {
      ++knownStatusCount;
      const PositionStatusSnapshot& snapshot = statusIt.value();
      isSampling = snapshot.isSampling;
      gain = snapshot.gain;
      if (snapshot.batteryMv >= 0) batteryMv = snapshot.batteryMv;
      if (snapshot.isSampling > 0) ++samplingCount;
    }

    QJsonObject device;
    device.insert(QStringLiteral("serial"), index + 1);
    device.insert(QStringLiteral("ip"), ip);
    device.insert(QStringLiteral("uuid6"), uuid6);
    device.insert(QStringLiteral("time"), timeText);
    device.insert(QStringLiteral("hasStatus"), hasStatus);
    device.insert(QStringLiteral("isSampling"), isSampling > 0);
    device.insert(QStringLiteral("samplingKnown"), isSampling >= 0);
    device.insert(QStringLiteral("gain"), gain);
    device.insert(QStringLiteral("batteryMv"), static_cast<double>(batteryMv));
    if (batteryMv >= 0) {
      const double batteryVolts = static_cast<double>(batteryMv) / 1000.0;
      device.insert(QStringLiteral("batteryVoltage"), formatBatteryVoltageWithPercent(batteryVolts));
      device.insert(QStringLiteral("batteryPercent"), batteryPercentFromVoltage(batteryVolts));
    } else {
      device.insert(QStringLiteral("batteryVoltage"), QStringLiteral("未知"));
      device.insert(QStringLiteral("batteryPercent"), -1);
    }
    device.insert(QStringLiteral("uploadingKnown"), false);
    device.insert(QStringLiteral("isUploading"), false);
    devices.append(device);
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("refreshRequested"), refreshFirst},
    {QStringLiteral("count"), devices.size()},
    {QStringLiteral("knownStatusCount"), knownStatusCount},
    {QStringLiteral("samplingCount"), samplingCount},
    {QStringLiteral("uploadingCount"), uploadCount},
    {QStringLiteral("devices"), devices}
  };
}

QJsonObject AppWindow::agentQuerySensorBattery(const QJsonObject& args) {
  const bool refreshFirst = args.value(QStringLiteral("refreshFirst")).toBool(false);
  if (refreshFirst) requestList();

  const bool backendConnected = sock_ && sock_->state() == QAbstractSocket::ConnectedState;
  if (!backendConnected) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("backend 未连接，无法查询设备电压")}};
  }
  if (lastSensors_.isEmpty()) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("当前没有在线传感器设备")}};
  }

  QStringList requestedTargets;
  const QJsonArray targetArray = args.value(QStringLiteral("targets")).toArray();
  for (const QJsonValue& value : targetArray) {
    const QString token = value.toString().trimmed();
    if (!token.isEmpty()) requestedTargets << token;
  }
  const QString singleTarget = args.value(QStringLiteral("target")).toString().trimmed();
  if (!singleTarget.isEmpty()) requestedTargets << singleTarget;

  QStringList resolvedTargets;
  auto appendResolvedIp = [this, &resolvedTargets](const QString& token) {
    const QString normalizedToken = token.trimmed();
    if (normalizedToken.isEmpty()) return;
    if (lastSensors_.contains(normalizedToken)) {
      if (!resolvedTargets.contains(normalizedToken)) resolvedTargets << normalizedToken;
      return;
    }
    const QString normalizedUuid = normalizeUuid6(normalizedToken);
    if (normalizedUuid.size() == 6) {
      for (const QString& ip : lastSensors_) {
        if (normalizeUuid6(ip_uuid_suffix_.value(ip)) == normalizedUuid) {
          if (!resolvedTargets.contains(ip)) resolvedTargets << ip;
          return;
        }
      }
    }
  };
  for (const QString& token : requestedTargets) appendResolvedIp(token);

  const bool useBroadcast = resolvedTargets.isEmpty() || args.value(QStringLiteral("applyToAll")).toBool(false);
  const QStringList effectiveTargets = useBroadcast ? lastSensors_ : resolvedTargets;
  if (effectiveTargets.isEmpty()) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("未匹配到任何在线目标设备")}};
  }

  const qint64 startMs = QDateTime::currentMSecsSinceEpoch();
  QJsonObject params;
  if (useBroadcast) {
    params.insert(QStringLiteral("applyToAll"), true);
    appendLog(QStringLiteral("[AGENT] 已请求对所有在线传感器设备执行：查看设备电压 (AT+BAT 0)"));
  } else {
    params.insert(QStringLiteral("targets"), QJsonArray::fromStringList(effectiveTargets));
    appendLog(QStringLiteral("[AGENT] 已请求对 %1 台传感器设备执行：查看设备电压 (AT+BAT 0)").arg(effectiveTargets.size()));
  }
  QJsonObject request;
  request.insert(QStringLiteral("kind"), QStringLiteral("request"));
  request.insert(QStringLiteral("id"), QStringLiteral("agent-query-sensor-battery"));
  request.insert(QStringLiteral("action"), QStringLiteral("query_sensor_battery"));
  request.insert(QStringLiteral("params"), params);
  sendJson(request);

  const int waitMs = qBound(300, args.value(QStringLiteral("waitMs")).toInt(1800), 5000);
  QEventLoop loop;
  QTimer::singleShot(waitMs, &loop, &QEventLoop::quit);
  loop.exec();

  QJsonArray devices;
  int freshCount = 0;
  for (int index = 0; index < effectiveTargets.size(); ++index) {
    const QString& ip = effectiveTargets.at(index);
    const qint64 batteryMv = latestBatteryMvByIp_.value(ip, -1);
    const qint64 updatedMs = latestBatteryUpdatedMsByIp_.value(ip, -1);
    const bool fresh = updatedMs >= startMs;
    if (fresh) ++freshCount;

    QJsonObject item;
    item.insert(QStringLiteral("serial"), index + 1);
    item.insert(QStringLiteral("ip"), ip);
    item.insert(QStringLiteral("uuid6"), normalizeUuid6(ip_uuid_suffix_.value(ip)));
    item.insert(QStringLiteral("batteryMv"), static_cast<double>(batteryMv));
    if (batteryMv >= 0) {
      const double batteryVolts = static_cast<double>(batteryMv) / 1000.0;
      item.insert(QStringLiteral("batteryVoltage"), formatBatteryVoltageWithPercent(batteryVolts));
      item.insert(QStringLiteral("batteryPercent"), batteryPercentFromVoltage(batteryVolts));
    } else {
      item.insert(QStringLiteral("batteryVoltage"), QStringLiteral("未知"));
      item.insert(QStringLiteral("batteryPercent"), -1);
    }
    item.insert(QStringLiteral("fresh"), fresh);
    item.insert(QStringLiteral("updatedAt"), updatedMs > 0
      ? QDateTime::fromMSecsSinceEpoch(updatedMs).toString(QStringLiteral("MM-dd HH:mm:ss"))
      : QStringLiteral("未记录"));
    devices.append(item);
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("command"), QStringLiteral("AT+BAT 0")},
    {QStringLiteral("broadcast"), useBroadcast},
    {QStringLiteral("targetCount"), effectiveTargets.size()},
    {QStringLiteral("freshCount"), freshCount},
    {QStringLiteral("devices"), devices},
    {QStringLiteral("summary"), QStringLiteral("已通过 backend control action 下发 AT+BAT 0，并等待设备反馈。")}
  };
}

QJsonObject AppWindow::agentControlSensorCollection(const QJsonObject& args) {
  const QString action = args.value(QStringLiteral("action")).toString().trimmed();
  const QString rawCommand = agentSensorActionCommand(action);
  if (rawCommand.isEmpty()) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("不支持的传感器采集动作：%1").arg(action)}};
  }

  const QByteArray payload = buildAgentAtCommandPacket(rawCommand);
  if (payload.isEmpty()) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("无法构造控制指令：%1").arg(rawCommand)}};
  }

  const bool backendConnected = sock_ && sock_->state() == QAbstractSocket::ConnectedState;
  if (!backendConnected) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("backend 未连接，无法下发采集控制指令")}};
  }
  if (lastSensors_.isEmpty()) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("当前没有在线传感器设备")}};
  }

  QStringList requestedTargets;
  const QJsonArray targetArray = args.value(QStringLiteral("targets")).toArray();
  for (const QJsonValue& value : targetArray) {
    const QString token = value.toString().trimmed();
    if (!token.isEmpty()) requestedTargets << token;
  }
  const QString singleTarget = args.value(QStringLiteral("target")).toString().trimmed();
  if (!singleTarget.isEmpty()) requestedTargets << singleTarget;

  QStringList resolvedTargets;
  auto appendResolvedIp = [this, &resolvedTargets](const QString& token) {
    const QString normalizedToken = token.trimmed();
    if (normalizedToken.isEmpty()) return;
    if (lastSensors_.contains(normalizedToken)) {
      if (!resolvedTargets.contains(normalizedToken)) resolvedTargets << normalizedToken;
      return;
    }
    const QString normalizedUuid = normalizeUuid6(normalizedToken);
    if (normalizedUuid.size() == 6) {
      for (const QString& ip : lastSensors_) {
        if (normalizeUuid6(ip_uuid_suffix_.value(ip)) == normalizedUuid) {
          if (!resolvedTargets.contains(ip)) resolvedTargets << ip;
          return;
        }
      }
    }
  };

  for (const QString& token : requestedTargets) appendResolvedIp(token);
  const bool useBroadcast = resolvedTargets.isEmpty() || args.value(QStringLiteral("applyToAll")).toBool(false);
  if (!useBroadcast && resolvedTargets.isEmpty()) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("未匹配到任何在线目标设备")}};
  }

  const QString actionLabel = agentSensorActionLabel(action);
  const QString payloadBase64 = QString::fromLatin1(payload.toBase64());
  if (useBroadcast) {
    QJsonObject params;
    params.insert(QStringLiteral("channel"), QStringLiteral("sensors"));
    params.insert(QStringLiteral("payload"), payloadBase64);
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("request"));
    request.insert(QStringLiteral("id"), QStringLiteral("agent-sensor-broadcast-%1").arg(action));
    request.insert(QStringLiteral("action"), QStringLiteral("broadcast_raw"));
    request.insert(QStringLiteral("params"), params);
    sendJson(request);
    appendLog(QStringLiteral("[AGENT] 已请求对所有在线传感器设备执行：%1 (%2)").arg(actionLabel, rawCommand));
  } else {
    for (const QString& ip : resolvedTargets) {
      QJsonObject params;
      params.insert(QStringLiteral("channel"), QStringLiteral("sensors"));
      params.insert(QStringLiteral("ip"), ip);
      params.insert(QStringLiteral("payload"), payloadBase64);
      QJsonObject request;
      request.insert(QStringLiteral("kind"), QStringLiteral("request"));
      request.insert(QStringLiteral("id"), QStringLiteral("agent-sensor-send-%1").arg(action));
      request.insert(QStringLiteral("action"), QStringLiteral("send_raw"));
      request.insert(QStringLiteral("params"), params);
      sendJson(request);
    }
    appendLog(QStringLiteral("[AGENT] 已请求对 %1 台传感器设备执行：%2 (%3)").arg(resolvedTargets.size()).arg(actionLabel, rawCommand));
  }

  QJsonArray targetsJson;
  const QStringList effectiveTargets = useBroadcast ? lastSensors_ : resolvedTargets;
  for (const QString& ip : effectiveTargets) {
    QJsonObject item;
    item.insert(QStringLiteral("ip"), ip);
    item.insert(QStringLiteral("uuid6"), normalizeUuid6(ip_uuid_suffix_.value(ip)));
    targetsJson.append(item);
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("action"), action},
    {QStringLiteral("actionLabel"), actionLabel},
    {QStringLiteral("command"), rawCommand},
    {QStringLiteral("broadcast"), useBroadcast},
    {QStringLiteral("targetCount"), effectiveTargets.size()},
    {QStringLiteral("targets"), targetsJson},
    {QStringLiteral("summary"), useBroadcast
      ? QStringLiteral("已请求对所有在线传感器设备执行：%1。" ).arg(actionLabel)
      : QStringLiteral("已请求对 %1 台传感器设备执行：%2。" ).arg(effectiveTargets.size()).arg(actionLabel)}
  };
}

QJsonObject AppWindow::agentGetKnownBaseStationsTool() const {
  const QVector<UwbBaseStationConfig> stations = effectiveKnownBaseStations();
  QString source = QStringLiteral("none");
  if (!uwbBaseStationUuids_.isEmpty()) {
    source = QStringLiteral("session_override");
  }

  QJsonArray stationArray;
  for (const auto& station : stations) {
    QJsonObject item;
    item.insert(QStringLiteral("uuid6"), station.uuid6);
    item.insert(QStringLiteral("x"), station.x);
    item.insert(QStringLiteral("y"), station.y);
    stationArray.append(item);
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("source"), source},
    {QStringLiteral("stations"), stationArray}
  };
}

QJsonObject AppWindow::agentGetRecentLogs(int maxLines) const {
  QStringList lines;
  auto appendFromTextEdit = [&lines](const QTextBrowser* edit) {
    if (!edit) return;
    const QStringList parts = edit->toPlainText().split(QChar('\n'), Qt::SkipEmptyParts);
    lines.append(parts);
  };
  appendFromTextEdit(ui_.sys_status_texts_3);
  appendFromTextEdit(ui_.sys_status_texts_6);

  if (maxLines > 0 && lines.size() > maxLines) {
    lines = lines.mid(lines.size() - maxLines);
  }

  QJsonArray logArray;
  for (const QString& line : lines) {
    logArray.append(line.trimmed());
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("count"), logArray.size()},
    {QStringLiteral("logs"), logArray}
  };
}

QJsonObject AppWindow::agentPreviewAutoUwbMeasure(const QJsonObject& args) const {
  const int measureChannel = args.value(QStringLiteral("measureChannel")).toInt(1);
  const bool prioritizeKnownBaseStations = args.value(QStringLiteral("prioritizeKnownBaseStations")).toBool(false);
  const bool backendConnected = sock_ && sock_->state() == QAbstractSocket::ConnectedState;
  const int onlineDeviceCount = lastSensors_.size();
  const int knownBaseStationCount = effectiveKnownBaseStationUuids().size();

  QString summary = QStringLiteral("当前为 agent 框架预览模式：暂不直接替你发起测距。在线设备 %1 台，已知基站 %2 台，建议通道 %3，%4。")
    .arg(onlineDeviceCount)
    .arg(knownBaseStationCount)
    .arg(measureChannel)
    .arg(prioritizeKnownBaseStations ? QStringLiteral("计划按已知基站优先") : QStringLiteral("计划按默认测距顺序"));
  if (!backendConnected) {
    summary += QStringLiteral(" 当前 backend 未连接，因此这一版只做预览，不执行实际动作。");
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("previewOnly"), true},
    {QStringLiteral("backendConnected"), backendConnected},
    {QStringLiteral("onlineDeviceCount"), onlineDeviceCount},
    {QStringLiteral("knownBaseStationCount"), knownBaseStationCount},
    {QStringLiteral("summary"), summary}
  };
}

QJsonObject AppWindow::agentStartAutoUwbMeasure(const QJsonObject& args) {
  if (!(sock_ && sock_->state() == QAbstractSocket::ConnectedState)) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("backend 未连接，无法执行自动测距")}};
  }
  if (uwbAutoSessionActive_) {
    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("当前已有自动测距会话正在执行")}};
  }

  const bool refreshed = waitForUwbUuidRefresh();
  const QVector<UwbDeviceEntry> devices = collectUwbDevices();
  if (devices.size() < 2) {
    return QJsonObject{
      {QStringLiteral("ok"), false},
      {QStringLiteral("error"), refreshed
        ? QStringLiteral("已刷新在线设备，但当前可用于自动测距的设备不足 2 台")
        : QStringLiteral("当前可用于自动测距的设备不足 2 台")}
    };
  }

  const quint8 measureChannel = static_cast<quint8>(qBound(0, args.value(QStringLiteral("measureChannel")).toInt(4), 255));
  const bool sendGroupsInParallel = args.value(QStringLiteral("sendGroupsInParallel")).toBool(false);
  const bool skipResetBefore = args.value(QStringLiteral("skipResetBefore")).toBool(false);
  const bool skipResetAfter = args.value(QStringLiteral("skipResetAfter")).toBool(false);
  const bool prioritizeKnownBaseStations = args.value(QStringLiteral("prioritizeKnownBaseStations")).toBool(false);

  QStringList notes;
  if (prioritizeKnownBaseStations) {
    notes << QStringLiteral("当前 agent 工具先复用标准自动测距入口；已知基站优先的完整筛选调度仍保留在原 UWB 面板流程中。此轮先按标准自动测距执行。");
  }

  lastUwbAutoRequestArgs_ = args;
  lastUwbAutoStateUpdatedMs_ = QDateTime::currentMSecsSinceEpoch();
  lastUwbAutoRunReport_ = UwbAutoRunReport();
  hasLastUwbAutoRunReport_ = false;

  UwbAutoRunReport report;
  runAutoUwbRanging(devices,
                    4,
                    prioritizeKnownBaseStations ? false : sendGroupsInParallel,
                    skipResetBefore,
                    skipResetAfter,
                    {},
                    prioritizeKnownBaseStations ? QStringLiteral("agent 自动测距（暂按标准流程执行）") : QStringLiteral("agent 自动测距"),
                    measureChannel,
                    &report);

  lastUwbAutoRequestArgs_ = args;
  lastUwbAutoStateUpdatedMs_ = QDateTime::currentMSecsSinceEpoch();
  lastUwbAutoRunReport_ = report;
  hasLastUwbAutoRunReport_ = report.started || report.selectedDeviceCount > 0;

  QString summary;
  if (!report.started) {
    summary = report.note.trimmed().isEmpty() ? QStringLiteral("自动测距未能启动。") : report.note.trimmed();
  } else if (report.cancelled) {
    summary = QStringLiteral("自动测距已取消：成功 %1 组，失败 %2 组。")
      .arg(report.successCount)
      .arg(report.failedCount);
  } else if (report.completed) {
    summary = QStringLiteral("自动测距已完成：设备 %1 台，成功 %2 组，失败 %3 组，用时 %4 ms。")
      .arg(report.sessionDeviceCount > 0 ? report.sessionDeviceCount : report.selectedDeviceCount)
      .arg(report.successCount)
      .arg(report.failedCount)
      .arg(report.elapsedMs);
  } else {
    summary = QStringLiteral("自动测距已启动，当前会话仍在运行中。");
  }

  if (!report.note.trimmed().isEmpty()) {
    notes << report.note.trimmed();
  }

  return QJsonObject{
    {QStringLiteral("ok"), report.started},
    {QStringLiteral("active"), uwbAutoSessionActive_},
    {QStringLiteral("completed"), report.completed},
    {QStringLiteral("cancelled"), report.cancelled},
    {QStringLiteral("measureChannel"), static_cast<int>(measureChannel)},
    {QStringLiteral("selectedDeviceCount"), report.selectedDeviceCount},
    {QStringLiteral("sessionDeviceCount"), report.sessionDeviceCount},
    {QStringLiteral("successCount"), report.successCount},
    {QStringLiteral("failedCount"), report.failedCount},
    {QStringLiteral("totalTaskCount"), report.totalTaskCount},
    {QStringLiteral("totalRoundCount"), report.totalRoundCount},
    {QStringLiteral("elapsedMs"), static_cast<double>(report.elapsedMs)},
    {QStringLiteral("sendGroupsInParallel"), prioritizeKnownBaseStations ? false : sendGroupsInParallel},
    {QStringLiteral("prioritizeKnownBaseStations"), prioritizeKnownBaseStations},
    {QStringLiteral("scheduleDescription"), report.scheduleDescription},
    {QStringLiteral("notes"), QJsonArray::fromStringList(notes)},
    {QStringLiteral("summary"), summary}
  };
}

QJsonObject AppWindow::agentGetAutoUwbSessionState() const {
  QString phase = uwbAutoSessionActive_ ? QStringLiteral("running") : QStringLiteral("idle");
  if (!uwbAutoSessionActive_ && hasLastUwbAutoRunReport_) {
    phase = lastUwbAutoRunReport_.cancelled ? QStringLiteral("cancelled")
      : (lastUwbAutoRunReport_.completed ? QStringLiteral("completed") : QStringLiteral("idle"));
  }

  QString progressText;
  if (uwbAutoProgressTextLabel_) progressText = uwbAutoProgressTextLabel_->text().trimmed();
  QString feedbackLabel;
  if (uwbAutoFeedbackLabel_) feedbackLabel = uwbAutoFeedbackLabel_->text().trimmed();

  QJsonObject reportObject;
  if (hasLastUwbAutoRunReport_) {
    reportObject = QJsonObject{
      {QStringLiteral("started"), lastUwbAutoRunReport_.started},
      {QStringLiteral("completed"), lastUwbAutoRunReport_.completed},
      {QStringLiteral("cancelled"), lastUwbAutoRunReport_.cancelled},
      {QStringLiteral("sendGroupsInParallel"), lastUwbAutoRunReport_.sendGroupsInParallel},
      {QStringLiteral("usedCustomSchedule"), lastUwbAutoRunReport_.usedCustomSchedule},
      {QStringLiteral("selectedDeviceCount"), lastUwbAutoRunReport_.selectedDeviceCount},
      {QStringLiteral("sessionDeviceCount"), lastUwbAutoRunReport_.sessionDeviceCount},
      {QStringLiteral("totalTaskCount"), lastUwbAutoRunReport_.totalTaskCount},
      {QStringLiteral("totalRoundCount"), lastUwbAutoRunReport_.totalRoundCount},
      {QStringLiteral("successCount"), lastUwbAutoRunReport_.successCount},
      {QStringLiteral("failedCount"), lastUwbAutoRunReport_.failedCount},
      {QStringLiteral("measureChannel"), static_cast<int>(lastUwbAutoRunReport_.measureChannel)},
      {QStringLiteral("elapsedMs"), static_cast<double>(lastUwbAutoRunReport_.elapsedMs)},
      {QStringLiteral("scheduleDescription"), lastUwbAutoRunReport_.scheduleDescription},
      {QStringLiteral("note"), lastUwbAutoRunReport_.note}
    };
  }

  QString summary;
  if (uwbAutoSessionActive_) {
    summary = progressText.isEmpty() ? QStringLiteral("自动测距会话正在执行中。") : progressText;
  } else if (hasLastUwbAutoRunReport_) {
    summary = lastUwbAutoRunReport_.completed
      ? QStringLiteral("最近一次自动测距已结束：成功 %1 组，失败 %2 组。")
          .arg(lastUwbAutoRunReport_.successCount)
          .arg(lastUwbAutoRunReport_.failedCount)
      : QStringLiteral("最近一次自动测距未完成：%1")
          .arg(lastUwbAutoRunReport_.note.trimmed().isEmpty() ? QStringLiteral("未记录详细说明") : lastUwbAutoRunReport_.note.trimmed());
  } else {
    summary = QStringLiteral("当前还没有自动测距会话记录。");
  }

  return QJsonObject{
    {QStringLiteral("ok"), true},
    {QStringLiteral("active"), uwbAutoSessionActive_},
    {QStringLiteral("paused"), uwbAutoPaused_},
    {QStringLiteral("cancelled"), uwbAutoCancelled_},
    {QStringLiteral("phase"), phase},
    {QStringLiteral("progressText"), progressText},
    {QStringLiteral("feedbackLabel"), feedbackLabel},
    {QStringLiteral("requestArgs"), lastUwbAutoRequestArgs_},
    {QStringLiteral("hasLastReport"), hasLastUwbAutoRunReport_},
    {QStringLiteral("lastReport"), reportObject},
    {QStringLiteral("updatedAt"), lastUwbAutoStateUpdatedMs_ > 0
      ? QDateTime::fromMSecsSinceEpoch(lastUwbAutoStateUpdatedMs_).toString(QStringLiteral("MM-dd HH:mm:ss"))
      : QStringLiteral("未记录")},
    {QStringLiteral("summary"), summary}
  };
}

void AppWindow::initializeAgentPanel() {
  if (agentDockWidget_) return;

  agentClient_ = new AgentClient(this);
  agentToolExecutor_ = new AgentToolExecutor(this, this);

  QSettings settings(QStringLiteral("dss"), QStringLiteral("uwb_station_lite"));
  AgentClient::ServiceConfig agentConfig = agentClient_->serviceConfig();
  const QString savedEndpoint = settings.value(QStringLiteral("agent/endpoint")).toString().trimmed();
  const QString savedApiKey = settings.value(QStringLiteral("agent/api_key")).toString().trimmed();
  const QString savedModel = settings.value(QStringLiteral("agent/model")).toString().trimmed();
  const QString savedLocalEndpoint = settings.value(QStringLiteral("agent/local_endpoint")).toString().trimmed();
  const QString savedLocalApiKey = settings.value(QStringLiteral("agent/local_api_key")).toString().trimmed();
  const QString savedLocalModel = settings.value(QStringLiteral("agent/local_model")).toString().trimmed();
  const bool savedAutoFallbackToLocal = settings.value(QStringLiteral("agent/auto_fallback_to_local"), agentConfig.autoFallbackToLocal).toBool();
  const int savedTimeoutMs = settings.value(QStringLiteral("agent/timeout_ms"), agentConfig.timeoutMs).toInt();
  const int savedModeValue = settings.value(QStringLiteral("agent/mode"), static_cast<int>(agentClient_->mode())).toInt();
  if (!savedEndpoint.isEmpty()) agentConfig.endpoint = QUrl(savedEndpoint);
  if (!savedApiKey.isEmpty()) agentConfig.apiKey = savedApiKey;
  if (!savedModel.isEmpty()) agentConfig.model = savedModel;
  if (!savedLocalEndpoint.isEmpty()) agentConfig.localEndpoint = QUrl(savedLocalEndpoint);
  if (!savedLocalApiKey.isEmpty()) agentConfig.localApiKey = savedLocalApiKey;
  if (!savedLocalModel.isEmpty()) agentConfig.localModel = savedLocalModel;
  agentConfig.autoFallbackToLocal = savedAutoFallbackToLocal;
  if (savedTimeoutMs > 0) agentConfig.timeoutMs = savedTimeoutMs;
  settings.remove(QStringLiteral("agent/system_prompt"));
  agentClient_->setServiceConfig(agentConfig);
  agentClient_->setMode(static_cast<AgentClient::Mode>(savedModeValue));

  QWidget* agentHost = ui_.tab_4;
  if (!agentHost) return;

  if (!agentHost->layout()) {
    auto* layout = new QVBoxLayout(agentHost);
    layout->setContentsMargins(14, 14, 14, 14);
    layout->setSpacing(10);
  }

  auto* existingLayout = qobject_cast<QVBoxLayout*>(agentHost->layout());
  if (!existingLayout) {
    delete agentHost->layout();
    existingLayout = new QVBoxLayout(agentHost);
    existingLayout->setContentsMargins(14, 14, 14, 14);
    existingLayout->setSpacing(10);
  }

  while (QLayoutItem* item = existingLayout->takeAt(0)) {
    if (QWidget* widget = item->widget()) {
      widget->deleteLater();
    }
    delete item;
  }

  auto* pageWidget = new AgentDockWidget(agentHost);
  pageWidget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
  existingLayout->addWidget(pageWidget);
  agentDockWidget_ = pageWidget;
  pageWidget->setServiceConfig(agentClient_->serviceConfig());
  pageWidget->setModeSelection(agentClient_->mode());

  auto connectAgentFeedbackMirror = [this](auto* editor) {
    if (!editor) return;
    connect(editor->document(), &QTextDocument::contentsChanged, this, [this, editor]() {
      if (!agentDockWidget_) return;
      if (QDateTime::currentMSecsSinceEpoch() > agentFeedbackMirrorUntilMs_) return;
      const QStringList lines = editor->toPlainText().split(QChar('\n'), Qt::SkipEmptyParts);
      if (lines.isEmpty()) return;
      mirrorAgentFeedbackLine(lines.last());
    });
  };
  connectAgentFeedbackMirror(ui_.sys_status_texts);
  connectAgentFeedbackMirror(ui_.sys_status_texts_3);
  connectAgentFeedbackMirror(ui_.sys_status_texts_6);

  connect(pageWidget, &AgentDockWidget::userMessageSubmitted, this, [this](const QString& text) {
    if (agentDockWidget_) agentDockWidget_->appendUserMessage(text);
    if (agentClient_) agentClient_->sendUserMessage(text);
  });
  connect(pageWidget, &AgentDockWidget::serviceConfigSubmitted, this, [this](AgentClient::Mode mode, const AgentClient::ServiceConfig& config) {
    if (!agentClient_) return;
    agentClient_->setMode(mode);
    agentClient_->setServiceConfig(config);

    QSettings settings(QStringLiteral("dss"), QStringLiteral("uwb_station_lite"));
    settings.setValue(QStringLiteral("agent/mode"), static_cast<int>(mode));
    settings.setValue(QStringLiteral("agent/endpoint"), config.endpoint.toString());
    settings.setValue(QStringLiteral("agent/api_key"), config.apiKey);
    settings.setValue(QStringLiteral("agent/model"), config.model);
    settings.setValue(QStringLiteral("agent/local_endpoint"), config.localEndpoint.toString());
    settings.setValue(QStringLiteral("agent/local_api_key"), config.localApiKey);
    settings.setValue(QStringLiteral("agent/local_model"), config.localModel);
    settings.setValue(QStringLiteral("agent/auto_fallback_to_local"), config.autoFallbackToLocal);
    settings.setValue(QStringLiteral("agent/timeout_ms"), config.timeoutMs);
    settings.remove(QStringLiteral("agent/system_prompt"));
    settings.sync();

    if (agentDockWidget_) {
      const QString modeText = (mode == AgentClient::Mode::Mock)
        ? QStringLiteral("仅 Mock")
        : (mode == AgentClient::Mode::OpenAiCompatible ? QStringLiteral("真实服务") : QStringLiteral("自动"));
      agentDockWidget_->appendToolMessage(QStringLiteral("模型服务配置已应用：模式=%1，云端=%2，云端模型=%3，本地回退=%4，本地模型=%5")
        .arg(modeText,
             config.endpoint.toString(),
             config.model,
             config.autoFallbackToLocal ? config.localEndpoint.toString() : QStringLiteral("关闭"),
             config.localModel));
    }
  });
  connect(agentClient_, &AgentClient::assistantMessageReady, this, [this](const QString& text) {
    if (agentDockWidget_) agentDockWidget_->appendAssistantMessage(text);
  });
  connect(agentClient_, &AgentClient::toolMessageReady, this, [this](const QString& text) {
    if (agentDockWidget_) agentDockWidget_->appendToolMessage(text);
  });
  connect(agentClient_, &AgentClient::busyStateChanged, this, [this](bool busy, const QString& statusText) {
    if (agentDockWidget_) agentDockWidget_->setBusy(busy, statusText);
  });
  connect(agentClient_, &AgentClient::toolCallRequested, this, &AppWindow::onAgentToolCallRequested);
}

void AppWindow::onAgentToolCallRequested(const QString& callId, const QString& toolName, const QJsonObject& args) {
  if (!agentToolExecutor_ || !agentClient_) return;

  extendAgentFeedbackMirrorWindow();

  if (agentDockWidget_) {
    agentDockWidget_->appendToolMessage(QStringLiteral("执行工具 %1，参数：%2")
      .arg(toolName, QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact))));
  }

  const QJsonObject result = agentToolExecutor_->execute(toolName, args);
  agentClient_->submitToolResult(callId, toolName, result);
}
#include "SdUploadDialog.h"
#include "SetCsvDialog.h"

static QByteArray packFrame(const QJsonObject& obj){
  QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact);
  quint32 n = payload.size();
  QByteArray out; out.resize(4);
  out[0]=char((n>>24)&0xFF); out[1]=char((n>>16)&0xFF); out[2]=char((n>>8)&0xFF); out[3]=char(n&0xFF);
  out += payload; return out;
}

static QString commandLineOptionValue(const QStringList& args, const QString& name, const QString& fallback = QString()){
  const int index = args.indexOf(name);
  if (index < 0 || index + 1 >= args.size()) return fallback;
  return args.at(index + 1).trimmed();
}

static bool commandLineHasFlag(const QStringList& args, const QString& name){
  return args.contains(name);
}

static QString normalizeDeviceKey(const QString& key){
  const int colon = key.indexOf(':');
  if (colon > 0) return key.left(colon);
  return key;
}

static bool parseUuidAddr24(QString uuid6, quint32* addrOut){
  uuid6 = extractUuidDisplaySuffix(uuid6).trimmed().toUpper();
  if (uuid6.size() != 6) return false;
  bool ok = false;
  const quint32 value = uuid6.toUInt(&ok, 16);
  if (!ok || value > 0xFFFFFFu) return false;
  if (addrOut) *addrOut = value;
  return true;
}

static bool isAcceptableUwbDistance(double distance, QString* reasonOut = nullptr){
  if (!std::isfinite(distance)) {
    if (reasonOut) *reasonOut = QStringLiteral("收到非有限距离，视为错误数据");
    return false;
  }
  if (std::abs(distance) < 1e-6) {
    if (reasonOut) *reasonOut = QStringLiteral("收到距离=0，视为错误数据");
    return false;
  }
  if (std::abs(distance + 100.0) < 1e-6) {
    if (reasonOut) *reasonOut = QStringLiteral("收到距离=-100");
    return false;
  }
  if (distance < 0.0 || distance > 1000.0) {
    if (reasonOut) *reasonOut = QStringLiteral("收到异常距离=%1m，视为错误数据").arg(QString::number(distance, 'f', 6));
    return false;
  }
  return true;
}

static QString normalizeHexCompact(QString text) {
  text = text.trimmed().toUpper();
  text.remove(QRegularExpression(QStringLiteral("[^0-9A-F]")));
  return text;
}

static QString stableWaveDeviceKey(const QString& rawIp,
                                   const QString& uuidSuffix,
                                   const QHash<QString, QString>& knownUuidByIp)
{
  const QString normalizedIp = normalizeDeviceKey(rawIp).trimmed();
  QString stableUuid = uuidSuffix.trimmed().toUpper();
  if (stableUuid.isEmpty() && !normalizedIp.isEmpty()) stableUuid = knownUuidByIp.value(normalizedIp).trimmed().toUpper();
  if (!stableUuid.isEmpty()) return QStringLiteral("uuid:%1").arg(stableUuid);
  return normalizedIp;
}

static QString csvEscapeCell(QString value){
  value.replace('"', QStringLiteral("\"\""));
  if (value.contains(',') || value.contains('"') || value.contains('\n') || value.contains('\r')) {
    return QStringLiteral("\"") + value + QStringLiteral("\"");
  }
  return value;
}

static int batteryPercentFromVoltage(double volts){
  const double percent = (volts - 7.0) * 100.0 / (8.4 - 7.0);
  return qBound(0, static_cast<int>(std::lround(percent)), 100);
}

static QString formatBatteryVoltageWithPercent(double volts){
  return QStringLiteral("%1V (%2%)")
    .arg(QString::number(volts, 'f', 3))
    .arg(batteryPercentFromVoltage(volts));
}

static QString formatBatteryVoltageFromStatusRaw(qint64 rawBatteryValue){
  if (rawBatteryValue < 0) return QStringLiteral("未知");
  const double volts = static_cast<double>(rawBatteryValue) / 1000.0;
  return QString::number(volts, 'f', 3) + QStringLiteral("V");
}

static QString formatBatteryLogLineWithPercent(const QString& line)
{
  if (!line.contains(QStringLiteral("[BAT]")) || line.contains(QStringLiteral("(%"))) return line;
  QRegularExpression re(QStringLiteral("(电压:\\s*[0-9]+(?:\\.[0-9]+)?\\s*mV)"));
  const QRegularExpressionMatch match = re.match(line);
  if (!match.hasMatch()) return line;
  const QString voltageText = match.captured(0);
  QRegularExpression numberRe(QStringLiteral("[0-9]+(?:\\.[0-9]+)?"));
  const double millivolts = numberRe.match(voltageText).captured(0).toDouble();
  const double volts = millivolts / 1000.0;
  return line.left(match.capturedEnd())
    + QStringLiteral(" (%1%)").arg(batteryPercentFromVoltage(volts))
    + line.mid(match.capturedEnd());
}

static QString formatSdcardFreeKb(const QString& bytesText){
  bool ok = false;
  const double bytesValue = bytesText.toDouble(&ok);
  if (!ok) return bytesText;
  return QString::number(bytesValue / 1024.0, 'f', 1) + QStringLiteral("KB");
}

static QString formatStartupBeijingTime(const QString& startupUsText){
  bool ok = false;
  const qint64 startupUs = startupUsText.toLongLong(&ok);
  if (!ok || startupUs <= 0) return startupUsText;
  const QDateTime bootTimeBeijing = QDateTime::currentDateTimeUtc().addMSecs(-(startupUs / 1000)).addSecs(8 * 3600);
  return bootTimeBeijing.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

static QString powerShellSingleQuoted(const QString& value){
  QString escaped = value;
  escaped.replace('\'', QStringLiteral("''"));
  return QStringLiteral("'") + escaped + QStringLiteral("'");
}

static bool exportCsvToAutofitXlsxViaExcel(const QString& csvPath, const QString& xlsxPath, QString* errorText = nullptr){
#ifdef Q_OS_WIN
  const QString script = QStringLiteral(
    "$ErrorActionPreference='Stop';"
    "$csvPath=%1;"
    "$xlsxPath=%2;"
    "$excel=$null;"
    "$workbook=$null;"
    "try {"
    "  if (Test-Path $xlsxPath) { Remove-Item -LiteralPath $xlsxPath -Force; }"
    "  $excel = New-Object -ComObject Excel.Application;"
    "  $excel.Visible = $false;"
    "  $excel.DisplayAlerts = $false;"
    "  $workbook = $excel.Workbooks.Open($csvPath);"
    "  $sheet = $workbook.Worksheets.Item(1);"
    "  $sheet.UsedRange.EntireColumn.AutoFit() | Out-Null;"
    "  $workbook.SaveAs($xlsxPath, 51);"
    "} finally {"
    "  if ($workbook -ne $null) { $workbook.Close($false) | Out-Null; [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($workbook); }"
    "  if ($excel -ne $null) { $excel.Quit(); [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($excel); }"
    "  [GC]::Collect(); [GC]::WaitForPendingFinalizers();"
    "}"
  ).arg(powerShellSingleQuoted(QDir::toNativeSeparators(csvPath)), powerShellSingleQuoted(QDir::toNativeSeparators(xlsxPath)));

  QByteArray utf16le;
  utf16le.resize(script.size() * 2);
  memcpy(utf16le.data(), script.utf16(), utf16le.size());
  const QByteArray encoded = utf16le.toBase64();
  QProcess process;
  process.start(QStringLiteral("powershell.exe"), {
    QStringLiteral("-NoProfile"),
    QStringLiteral("-NonInteractive"),
    QStringLiteral("-ExecutionPolicy"),
    QStringLiteral("Bypass"),
    QStringLiteral("-EncodedCommand"),
    QString::fromLatin1(encoded)
  });
  if (!process.waitForFinished(20000)) {
    process.kill();
    if (errorText) *errorText = QStringLiteral("导出 xlsx 超时");
    return false;
  }
  if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
    if (errorText) {
      const QString stderrText = QString::fromLocal8Bit(process.readAllStandardError()).trimmed();
      const QString stdoutText = QString::fromLocal8Bit(process.readAllStandardOutput()).trimmed();
      *errorText = !stderrText.isEmpty() ? stderrText : stdoutText;
    }
    return false;
  }
  return true;
#else
  Q_UNUSED(csvPath);
  Q_UNUSED(xlsxPath);
  if (errorText) *errorText = QStringLiteral("当前平台不支持自动导出 xlsx");
  return false;
#endif
}

static QByteArray buildUiRuntimeCacheFrame(const QString& uuid6,
                                           quint64 timestampUs,
                                           int bitDepth,
                                           const QByteArray& rawPayload,
                                           quint32 packetTimeMs,
                                           quint32 samplesEffective)
{
  QByteArray frame;
  frame.reserve(56 + rawPayload.size() + 3);
  frame.append("DAT", 3);

  QByteArray uuidBytes(32, '\0');
  const QString normalizedUuid = uuid6.trimmed().toUpper();
  if (normalizedUuid.size() >= 6) {
    bool ok = false;
    const int b0 = normalizedUuid.mid(normalizedUuid.size() - 6, 2).toInt(&ok, 16);
    if (ok) uuidBytes[29] = static_cast<char>(b0);
    const int b1 = normalizedUuid.mid(normalizedUuid.size() - 4, 2).toInt(&ok, 16);
    if (ok) uuidBytes[30] = static_cast<char>(b1);
    const int b2 = normalizedUuid.mid(normalizedUuid.size() - 2, 2).toInt(&ok, 16);
    if (ok) uuidBytes[31] = static_cast<char>(b2);
  }
  frame.append(uuidBytes);

  frame.append(QByteArray(4, '\0'));
  for (int index = 0; index < 8; ++index) frame.append(static_cast<char>((timestampUs >> (8 * index)) & 0xFF));
  for (int index = 0; index < 4; ++index) frame.append(static_cast<char>((packetTimeMs >> (8 * index)) & 0xFF));
  for (int index = 0; index < 4; ++index) frame.append(static_cast<char>((samplesEffective >> (8 * index)) & 0xFF));
  frame.append(static_cast<char>(bitDepth == 24 ? 0x18 : 0x10));
  frame.append(rawPayload);
  frame.append("EOF", 3);
  return frame;
}

struct FilteredRuntimeDatFrame {
  QByteArray header;
  QByteArray payload;
  QString uuid6;
  quint64 timestampUs{0};
  quint32 packetTimeMs{0};
  quint32 samplesEffective{0};
};

static quint32 readLe32(const QByteArray& data, int offset)
{
  if (offset < 0 || offset + 4 > data.size()) return 0;
  return static_cast<quint32>(static_cast<unsigned char>(data.at(offset)))
      | (static_cast<quint32>(static_cast<unsigned char>(data.at(offset + 1))) << 8)
      | (static_cast<quint32>(static_cast<unsigned char>(data.at(offset + 2))) << 16)
      | (static_cast<quint32>(static_cast<unsigned char>(data.at(offset + 3))) << 24);
}

static quint64 readLe64(const QByteArray& data, int offset)
{
  quint64 value = 0;
  if (offset < 0 || offset + 8 > data.size()) return value;
  for (int index = 0; index < 8; ++index) {
    value |= static_cast<quint64>(static_cast<unsigned char>(data.at(offset + index))) << (8 * index);
  }
  return value;
}

static int32_t readSigned24(const QByteArray& data, int offset)
{
  const int32_t value = (static_cast<int32_t>(static_cast<unsigned char>(data.at(offset))) << 16)
      | (static_cast<int32_t>(static_cast<unsigned char>(data.at(offset + 1))) << 8)
      | static_cast<int32_t>(static_cast<unsigned char>(data.at(offset + 2)));
  return (value & 0x800000) ? value - 0x1000000 : value;
}

static void appendSigned24(QByteArray* data, int32_t value)
{
  if (!data) return;
  value = std::max<int32_t>(-8388608, std::min<int32_t>(8388607, value));
  data->append(static_cast<char>((value >> 16) & 0xFF));
  data->append(static_cast<char>((value >> 8) & 0xFF));
  data->append(static_cast<char>(value & 0xFF));
}

static void appendLe32(QByteArray* data, quint32 value)
{
  if (!data) return;
  for (int index = 0; index < 4; ++index) data->append(static_cast<char>((value >> (8 * index)) & 0xFF));
}

static void appendLe64(QByteArray* data, quint64 value)
{
  if (!data) return;
  for (int index = 0; index < 8; ++index) data->append(static_cast<char>((value >> (8 * index)) & 0xFF));
}

static QByteArray buildFilteredDat2Flag2Frame(const FilteredRuntimeDatFrame& source,
                                              const QByteArray& filteredPayload)
{
  QByteArray frame;
  frame.reserve(80 + filteredPayload.size() + 3);
  frame.append("DAT", 3);
  frame.append(static_cast<char>(0)); // DAT2 flag2 tag/reserved byte
  frame.append(source.header.mid(3, 32)); // UUID field
  appendLe32(&frame, static_cast<quint32>(77 + filteredPayload.size() + 3));
  appendLe64(&frame, source.timestampUs);
  appendLe64(&frame, 0); // no PPS timestamp in the UI runtime cache
  appendLe32(&frame, 0); // no PPS flag in the UI runtime cache
  double cpuDriftPpm = 0.0;
  QByteArray cpuDriftBytes(reinterpret_cast<const char*>(&cpuDriftPpm), sizeof(cpuDriftPpm));
  frame.append(cpuDriftBytes); // DAT2 stores this field as ESP32 little-endian double
  appendLe32(&frame, source.packetTimeMs);
  appendLe32(&frame, source.samplesEffective);
  frame.append(static_cast<char>(0x18));
  frame.append(filteredPayload);
  frame.append("EOF", 3);
  return frame;
}

static QVector<double> lowpassForExport(const QVector<double>& input, double cutoff, double sampleRate)
{
  if (input.isEmpty() || cutoff <= 0.0 || sampleRate <= 0.0 || cutoff >= sampleRate / 2.0) return input;
  QVector<double> output(input.size());
  const double dt = 1.0 / sampleRate;
  const double rc = 1.0 / (2.0 * 3.14159265358979323846 * cutoff);
  const double alpha = dt / (rc + dt);
  output[0] = input[0];
  for (int index = 1; index < input.size(); ++index) {
    output[index] = output[index - 1] + alpha * (input[index] - output[index - 1]);
  }
  return output;
}

static bool parseRuntimeDatFrames(const QByteArray& bytes, QVector<FilteredRuntimeDatFrame>* frames)
{
  if (!frames) return false;
  frames->clear();
  int position = 0;
  while (position + 59 <= bytes.size()) {
    const int start = bytes.indexOf("DAT", position);
    if (start < 0 || start + 59 > bytes.size()) break;
    const int endMarker = bytes.indexOf("EOF", start + 56);
    if (endMarker < 0) break;
    const int payloadSize = endMarker - (start + 56);
    if (payloadSize <= 0 || payloadSize % 3 != 0) {
      position = endMarker + 3;
      continue;
    }
    const QByteArray frameBytes = bytes.mid(start, endMarker + 3 - start);
    if (static_cast<unsigned char>(frameBytes.at(55)) != 0x18) {
      position = endMarker + 3;
      continue;
    }
    FilteredRuntimeDatFrame frame;
    frame.header = frameBytes.left(56);
    frame.payload = frameBytes.mid(56, payloadSize);
    frame.timestampUs = readLe64(frameBytes, 39);
    frame.packetTimeMs = readLe32(frameBytes, 47);
    frame.samplesEffective = readLe32(frameBytes, 51);
    const QByteArray uuidBytes = frameBytes.mid(3, 32);
    frame.uuid6 = QStringLiteral("%1%2%3")
        .arg(static_cast<unsigned char>(uuidBytes.at(29)), 2, 16, QLatin1Char('0'))
        .arg(static_cast<unsigned char>(uuidBytes.at(30)), 2, 16, QLatin1Char('0'))
        .arg(static_cast<unsigned char>(uuidBytes.at(31)), 2, 16, QLatin1Char('0')).toUpper();
    frames->push_back(std::move(frame));
    position = endMarker + 3;
  }
  return !frames->isEmpty();
}

static QString buildPresentationStyleSheet(){
  return QString::fromLatin1(R"(
QMainWindow, QWidget#centralwidget {
  background: #F3F6FA;
  color: #1F2A37;
  font-family: "Microsoft YaHei UI", "Segoe UI";
}

QWidget {
  color: #1F2A37;
}

QTabWidget::pane {
  border: 1px solid #D4DEE8;
  border-radius: 18px;
  background: #FBFDFF;
  top: -1px;
}

QTabBar::tab {
  background: #DCE6F0;
  color: #536273;
  padding: 11px 22px;
  margin-right: 8px;
  border-top-left-radius: 12px;
  border-top-right-radius: 12px;
  min-width: 116px;
  font-weight: 600;
}

QTabBar::tab:selected {
  background: #0F4C81;
  color: #FFFFFF;
}

QTabBar::tab:hover:!selected {
  background: #CFDDEA;
  color: #203246;
}

QTextBrowser,
QTextEdit,
QPlainTextEdit,
QLineEdit,
QComboBox,
QListWidget,
QTableWidget {
  background: #FFFFFF;
  border: 1px solid #D9E2EC;
  border-radius: 12px;
  padding: 8px 10px;
  selection-background-color: #0F4C81;
  selection-color: #FFFFFF;
}

QTextBrowser,
QTextEdit,
QPlainTextEdit {
  padding: 12px;
}

QLineEdit,
QComboBox,
QPushButton {
  min-height: 36px;
}

QPushButton {
  background: #FFFFFF;
  color: #16324A;
  border: 1px solid #C7D4E2;
  border-radius: 10px;
  padding: 10px 16px;
  font-weight: 600;
}

QPushButton:hover {
  background: #F0F6FC;
  border-color: #86ACD1;
}

QPushButton:pressed {
  background: #DCEAF7;
}

QPushButton#sync_devs,
QPushButton#refresh_status,
QPushButton#send_cmd_btn,
QPushButton#send_all_btn,
QPushButton#send_config,
QPushButton#save_data_btn {
  background: #0F4C81;
  color: #FFFFFF;
  border: 1px solid #0F4C81;
}

QPushButton#sync_devs:hover,
QPushButton#refresh_status:hover,
QPushButton#send_cmd_btn:hover,
QPushButton#send_all_btn:hover,
QPushButton#send_config:hover,
QPushButton#save_data_btn:hover {
  background: #16629F;
  border-color: #16629F;
}

QPushButton#sync_devs:pressed,
QPushButton#refresh_status:pressed,
QPushButton#send_cmd_btn:pressed,
QPushButton#send_all_btn:pressed,
QPushButton#send_config:pressed,
QPushButton#save_data_btn:pressed {
  background: #0B3B64;
  border-color: #0B3B64;
}

QCheckBox {
  spacing: 8px;
  color: #33485C;
}

QCheckBox::indicator {
  width: 18px;
  height: 18px;
  border-radius: 5px;
  border: 1px solid #90A7BF;
  background: #FFFFFF;
}

QCheckBox::indicator:checked {
  background: #0F4C81;
  border-color: #0F4C81;
}

QLCDNumber {
  color: #0F4C81;
  background: #EEF4FB;
  border: 1px solid #D1DEEC;
  border-radius: 14px;
}

QLabel {
  color: #4C5E70;
  font-weight: 600;
}

QLabel#listen_status_badge {
  min-height: 36px;
  padding: 8px 12px;
  border-radius: 10px;
  border: 1px solid #D6DEE8;
  font-weight: 700;
  background: #F8FAFC;
}

QLabel#listen_status_badge[state="listening"] {
  background: #DCFCE7;
  color: #166534;
  border-color: #86EFAC;
}

QLabel#listen_status_badge[state="disconnected"] {
  background: #FEE2E2;
  color: #B91C1C;
  border-color: #FECACA;
}

QLabel#listen_status_badge[state="failed"] {
  background: #FEF3C7;
  color: #A16207;
  border-color: #FCD34D;
}

QWidget#config_root_panel,
QWidget#config_side_panel,
QWidget#config_stat_card,
QWidget#config_log_card,
QWidget#config_footer_bar {
  background: #FFFFFF;
  border: 1px solid #D9E2EC;
  border-radius: 18px;
}

QWidget#config_root_panel,
QWidget#config_side_panel {
  background: qlineargradient(x1:0, y1:0, x2:1, y2:1,
    stop:0 #F8FBFF,
    stop:1 #EEF4FB);
}

QLabel#config_page_title {
  color: #0F2F50;
  font-size: 19px;
  font-weight: 800;
}

QLabel#config_page_caption,
QLabel#config_side_text,
QLabel#config_footer_label {
  color: #61788F;
  font-weight: 600;
}

QLabel#config_side_badge {
  min-height: 34px;
  min-width: 128px;
  padding: 6px 14px;
  border-radius: 10px;
  background: #E8F1FB;
  color: #0F4C81;
  border: 1px solid #C5D8EC;
  font-weight: 700;
}

QLabel#config_stat_title {
  color: #5B7186;
  font-weight: 700;
}

QLabel#config_stat_value {
  color: #123A63;
  font-size: 28px;
  font-weight: 800;
}

QLabel#config_stat_hint {
  color: #6F8397;
  font-weight: 600;
}

QWidget#config_stat_card[accent="mint"] {
  border-color: #9FE3C7;
  background: #F3FFFA;
}

QWidget#config_stat_card[accent="blue"] {
  border-color: #B3D5FF;
  background: #F6FAFF;
}

QWidget#config_stat_card[accent="gold"] {
  border-color: #F4C97B;
  background: #FFF9EF;
}

QWidget#config_stat_card[accent="violet"] {
  border-color: #D8C2FF;
  background: #FBF8FF;
}

QTextBrowser#config_status_log {
  background: #FFFFFF;
  border: 1px solid #D9E2EC;
  border-radius: 14px;
  padding: 0px;
}

QTableWidget#device_stats_table {
  background: #FFFFFF;
  border: 1px solid #D9E2EC;
  border-radius: 16px;
  gridline-color: #D6E1EC;
  padding: 0px;
}

QTableWidget#device_stats_table QHeaderView::section {
  background: #EAF2FB;
  color: #23496B;
  border: 1px solid #D6E1EC;
  border-top: none;
  border-left: none;
  padding: 12px 8px;
  font-size: 13px;
  font-weight: 800;
}

QTableWidget#device_stats_table QTableCornerButton::section {
  background: #EAF2FB;
  border: 1px solid #D6E1EC;
  border-top: none;
  border-left: none;
}
)");
}

static void applyBadgeState(QLabel* label, const QString& text, const QString& state){
  if (!label) return;
  label->setText(text);
  label->setAlignment(Qt::AlignCenter);
  label->setProperty("state", state);
  label->style()->unpolish(label);
  label->style()->polish(label);
  label->update();
}

AppWindow::AppWindow(QWidget* parent): QMainWindow(parent){
  ui_.setupUi(this);
  autoBatteryAfterUuid_ = (qEnvironmentVariable("UI_AUTO_BATTERY_AFTER_UUID") == QStringLiteral("1"));
  const qint64 startupMs = QDateTime::currentMSecsSinceEpoch();
  uwbCloudSessionId_ = QStringLiteral("ui-uwb-%1").arg(startupMs);
  uwbCloudSolveSessionId_ = QStringLiteral("%1-solve-0").arg(uwbCloudSessionId_);
  uwbCloudMeasureSessionId_ = QStringLiteral("%1-measure-0").arg(uwbCloudSessionId_);
  configureCloudGatewayModeFromArguments();
  // Base-station choices are intentionally session-only. Remove legacy values
  // so an older installation cannot silently reuse or prefill stale stations.
  {
    QSettings settings(QStringLiteral("dss"), QStringLiteral("uwb_station_lite"));
    settings.remove(QStringLiteral("uwb/persisted_base_stations"));
    settings.remove(QStringLiteral("calibration/persisted_stations"));
    settings.sync();
  }
  clearUiRuntimeWaveCache(true);
  waveCacheFlushTimer_ = new QTimer(this);
  waveCacheFlushTimer_->setInterval(750);
  connect(waveCacheFlushTimer_, &QTimer::timeout, this, &AppWindow::flushPendingWaveCacheWrites);
  waveCacheFlushTimer_->start();
  mainLogFlushTimer_ = new QTimer(this);
  mainLogFlushTimer_->setSingleShot(true);
  mainLogFlushTimer_->setInterval(120);
  connect(mainLogFlushTimer_, &QTimer::timeout, this, &AppWindow::flushPendingMainLog);
  statusLineUiFlushTimer_ = new QTimer(this);
  statusLineUiFlushTimer_->setSingleShot(true);
  statusLineUiFlushTimer_->setInterval(80);
  connect(statusLineUiFlushTimer_, &QTimer::timeout, this, &AppWindow::flushStatusLinesForUi);
  autoBatteryRequestTimer_ = new QTimer(this);
  autoBatteryRequestTimer_->setInterval(40);
  connect(autoBatteryRequestTimer_, &QTimer::timeout, this, [this]() {
    if (autoBatteryRequestQueue_.isEmpty()) {
      autoBatteryRequestTimer_->stop();
      return;
    }
    const QString ip = autoBatteryRequestQueue_.dequeue();
    autoBatteryQueuedIps_.remove(ip);
    const bool forced = autoBatteryForcedIps_.contains(ip);
    autoBatteryForcedIps_.remove(ip);
    if ((!autoBatteryAfterUuid_ && !forced) || ip.isEmpty() || !lastSensors_.contains(ip) ||
        autoBatteryRequestedIps_.contains(ip) || !sock_ ||
        sock_->state() != QAbstractSocket::ConnectedState) return;
    appendLog(QStringLiteral("[BAT] 自动查询电压：向 %1 发送 AT+BAT 0").arg(ip));
    if (sendStructuredSensorAtCommandRequest(QStringLiteral("AT+BAT"), QStringLiteral("0"),
                                             QStringList{ip}, false,
                                             QStringLiteral("ui-auto-battery-%1").arg(ip))) {
      autoBatteryRequestedIps_.insert(ip);
    }
  });
  deviceEventLogFlushTimer_ = new QTimer(this);
  deviceEventLogFlushTimer_->setSingleShot(true);
  deviceEventLogFlushTimer_->setInterval(500);
  connect(deviceEventLogFlushTimer_, &QTimer::timeout, this, &AppWindow::flushDeviceEventLogs);
  if (ui_.sys_status_texts && ui_.sys_status_texts->document()) {
    ui_.sys_status_texts->document()->setMaximumBlockCount(2000);
  }
  for (QPlainTextEdit* logEdit : findChildren<QPlainTextEdit*>()) {
    if (logEdit && logEdit->document()) {
      logEdit->document()->setMaximumBlockCount(1500);
    }
  }
  deviceStatsUiRefreshTimer_ = new QTimer(this);
  deviceStatsUiRefreshTimer_->setSingleShot(true);
  deviceStatsUiRefreshTimer_->setInterval(500);
  connect(deviceStatsUiRefreshTimer_, &QTimer::timeout, this, [this]() {
    // The list_devices response is also authoritative for currently online sensors.
    // Keep the settings page populated even when the next device_stats event has not arrived yet.
    for (const QString& sensorIp : lastSensors_) {
      const QString ip = normalizeDeviceKey(sensorIp);
      if (ip.isEmpty()) continue;
      const QString uuid6 = ip_uuid_suffix_.value(ip);
      auto& cached = upsertCachedDeviceStatsRow(ip, uuid6);
      cached.ip = ip;
      if (!uuid6.isEmpty()) cached.uuid6 = uuid6;
      cached.connected = true;
      if (cached.connectedAtText.isEmpty()) {
        cached.connectedAtText = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
      }
      if (latestBatteryMvByIp_.contains(ip)) cached.batteryMv = latestBatteryMvByIp_.value(ip);
    }

    int onlineCount = 0;
    int registeredUuidCount = 0;
    qint64 packetCount = 0;
    qint64 rxBytes = 0;
    for (auto it = cachedDeviceStatsRows_.cbegin(); it != cachedDeviceStatsRows_.cend(); ++it) {
      if (it->connected) ++onlineCount;
      if (!it->uuid6.isEmpty()) ++registeredUuidCount;
      packetCount += it->datPackets;
      rxBytes += it->rxBytes;
    }
    renderDeviceStatsDetail();
    updateDeviceStatsOverview(cachedDeviceStatsRows_.size(), onlineCount, registeredUuidCount, packetCount, rxBytes);
    schedulePositionXyPlotRefresh();
  });
  deviceStatsLiveDurationTimer_ = new QTimer(this);
  deviceStatsLiveDurationTimer_->setInterval(1000);
  connect(deviceStatsLiveDurationTimer_, &QTimer::timeout, this, &AppWindow::refreshDeviceStatsLiveDuration);
  deviceStatsLiveDurationTimer_->start();
  xyPositionRefreshTimer_ = new QTimer(this);
  xyPositionRefreshTimer_->setSingleShot(true);
  xyPositionRefreshTimer_->setInterval(180);
  connect(xyPositionRefreshTimer_, &QTimer::timeout, this, [this]() {
    refreshPositionXyPlot(false);
  });
  xyPositionHoverTimer_ = new QTimer(this);
  xyPositionHoverTimer_->setSingleShot(true);
  xyPositionHoverTimer_->setInterval(60);
  connect(xyPositionHoverTimer_, &QTimer::timeout, this, &AppWindow::processPositionXyHoverUpdate);
  sensorStatusCsvFlushTimer_ = new QTimer(this);
  sensorStatusCsvFlushTimer_->setSingleShot(true);
  sensorStatusCsvFlushTimer_->setInterval(250);
  connect(sensorStatusCsvFlushTimer_, &QTimer::timeout, this, &AppWindow::flushPendingSensorStatusCsvRows);
  sensorStatusXlsxExportTimer_ = new QTimer(this);
  sensorStatusXlsxExportTimer_->setSingleShot(true);
  sensorStatusXlsxExportTimer_->setInterval(2500);
  connect(sensorStatusXlsxExportTimer_, &QTimer::timeout, this, &AppWindow::exportPendingSensorStatusXlsx);
  alarmUiRefreshTimer_ = new QTimer(this);
  alarmUiRefreshTimer_->setSingleShot(true);
  alarmUiRefreshTimer_->setInterval(80);
  connect(alarmUiRefreshTimer_, &QTimer::timeout, this, [this]() {
    renderAlarmDetail();
    updateAlarmOverview();
  });
  uwbViewRangeFlushTimer_ = new QTimer(this);
  uwbViewRangeFlushTimer_->setSingleShot(false);
  uwbViewRangeFlushTimer_->setInterval(50);
  connect(uwbViewRangeFlushTimer_, &QTimer::timeout, this, &AppWindow::flushUwbViewRangeQueue);
  uwbViewRangeFlushTimer_->start();
  uwbCloudRetryTimer_ = new QTimer(this);
  uwbCloudRetryTimer_->setSingleShot(false);
  uwbCloudRetryTimer_->setInterval(500);
  connect(uwbCloudRetryTimer_, &QTimer::timeout, this, &AppWindow::flushPendingUwbCloudMessages);
  uwbCloudRetryTimer_->start();
  connect(qApp, &QCoreApplication::aboutToQuit, this, &AppWindow::handleAppAboutToQuit, Qt::UniqueConnection);
  setWindowTitle(QStringLiteral("分布式震动勘探传感系统控制台"));
  resize(1440, 900);
  setMinimumSize(1280, 820);
  setFont(QFont(QStringLiteral("Microsoft YaHei UI"), 10));
  setStyleSheet(buildPresentationStyleSheet());
  installEventFilter(this);
  if (ui_.tabWidget) {
    ui_.tabWidget->setDocumentMode(true);
    connect(ui_.tabWidget, &QTabWidget::currentChanged, this, [this](int) {
      hidePositionStatusTooltip();
      positionStatusPopupDismissedUuid_.clear();
    });
    if (ui_.tab_4) {
      const int agentTabIndex = ui_.tabWidget->indexOf(ui_.tab_4);
      if (agentTabIndex >= 0) {
        ui_.tabWidget->removeTab(agentTabIndex);
      }
      ui_.tab_4->hide();
    }
    if (ui_.tab_2) {
      const int positionInfoTabIndex = ui_.tabWidget->indexOf(ui_.tab_2);
      if (positionInfoTabIndex >= 0) {
        ui_.tabWidget->removeTab(positionInfoTabIndex);
      }
      ui_.tab_2->hide();
    }
  }
  if (ui_.listen_status_badge) {
    ui_.listen_status_badge->setAlignment(Qt::AlignCenter);
  }
  if (ui_.lowcutEdit) ui_.lowcutEdit->setPlaceholderText(QStringLiteral("低通截止频率"));
  if (ui_.highcutEdit) ui_.highcutEdit->setPlaceholderText(QStringLiteral("高通截止频率"));
  if (ui_.orderEdit) ui_.orderEdit->setPlaceholderText(QStringLiteral("滤波阶数"));
  if (ui_.wienerStrengthEdit) ui_.wienerStrengthEdit->setPlaceholderText(QStringLiteral("维纳强度"));
  if (ui_.wienerWindowEdit) ui_.wienerWindowEdit->setPlaceholderText(QStringLiteral("维纳窗口"));

  if (ui_.showSignalParametersCheck) ui_.showSignalParametersCheck->setText(QStringLiteral("显示信号参数"));
  if (ui_.englishWaveformCheck) ui_.englishWaveformCheck->setText(QStringLiteral("English Mode"));
  if (ui_.tab_3 && ui_.amplitudeLayout && ui_.horizontalLayoutWidget_3
      && !findChild<QCheckBox*>(QStringLiteral("waveAutoScaleCheck"))) {
    // Keep the scale control in the same toolbar as the waveform switches,
    // immediately after English Mode.  The clean-mode switch is moved to its
    // own row below, so it does not squeeze this control or paint over its
    // label.
    // Keep the scale controls out of the generated fixed-width amplitude
    // overlay.  They are attached to the clean-mode row below, where the
    // controls can use the remaining width without squeezing their label.
    auto* waveScaleBar = new QWidget(ui_.tab_3);
    waveScaleBar->setObjectName(QStringLiteral("waveAutoScaleBar"));
    waveScaleBar->setMaximumHeight(34);
    auto* waveScaleLayout = new QHBoxLayout(waveScaleBar);
    waveScaleLayout->setContentsMargins(12, 0, 12, 0);
    waveScaleLayout->setSpacing(8);

    auto* waveAutoScaleCheck = new QCheckBox(QStringLiteral("每道自动纵向放大"), waveScaleBar);
    waveAutoScaleCheck->setObjectName(QStringLiteral("waveAutoScaleCheck"));
    waveAutoScaleCheck->setChecked(false);
    waveAutoScaleCheck->setMinimumWidth(waveAutoScaleCheck->sizeHint().width() + 8);
    waveAutoScaleCheck->setToolTip(QStringLiteral("每道先按实际波动范围自动适配，再按右侧倍数二次放大；只改变显示，不改变原始采样数据。"));
    auto* waveAutoScaleLabel = new QLabel(QStringLiteral("放大倍数"), waveScaleBar);
    auto* waveAutoScaleFactorSpin = new QDoubleSpinBox(waveScaleBar);
    waveAutoScaleFactorSpin->setObjectName(QStringLiteral("waveAutoScaleFactorSpin"));
    waveAutoScaleFactorSpin->setRange(0.1, 5.0);
    waveAutoScaleFactorSpin->setSingleStep(0.1);
    waveAutoScaleFactorSpin->setDecimals(1);
    waveAutoScaleFactorSpin->setValue(1.0);
    waveAutoScaleFactorSpin->setEnabled(false);
    waveAutoScaleFactorSpin->setSuffix(QStringLiteral(" ×"));
    waveAutoScaleLabel->setMinimumWidth(waveAutoScaleLabel->sizeHint().width());
    waveAutoScaleFactorSpin->setMinimumWidth(78);
    waveAutoScaleFactorSpin->setToolTip(QStringLiteral("1.0×为自动适配高度；数值越大波形越大，过大时相邻通道可能重叠。"));
    waveScaleLayout->addWidget(waveAutoScaleCheck);
    waveScaleLayout->addWidget(waveAutoScaleLabel);
    waveScaleLayout->addWidget(waveAutoScaleFactorSpin);
    waveScaleLayout->addStretch(1);
    waveScaleBar->setMinimumWidth(waveScaleLayout->sizeHint().width());
    connect(waveAutoScaleCheck, &QCheckBox::toggled, this, [this, waveAutoScaleFactorSpin](bool enabled) {
      waveAutoScaleFactorSpin->setEnabled(enabled);
      scheduleWavePlotRefresh(true);
    });
    connect(waveAutoScaleFactorSpin, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
            [this](double) { scheduleWavePlotRefresh(true); });
  }
  if (ui_.cleanWaveformCheck) {
    ui_.cleanWaveformCheck->setText(QStringLiteral("纯净模式"));
    // Keep the clean-mode switch outside the plot instead of overlaying it on the waveform.
    if (ui_.amplitudeLayout) ui_.amplitudeLayout->removeWidget(ui_.cleanWaveformCheck);
    auto* cleanModeBar = new QWidget(ui_.tab_3);
    cleanModeBar->setObjectName(QStringLiteral("cleanModeBar"));
    cleanModeBar->setMaximumHeight(34);
    auto* cleanModeLayout = new QHBoxLayout(cleanModeBar);
    cleanModeLayout->setContentsMargins(12, 0, 12, 0);
    cleanModeLayout->addWidget(ui_.cleanWaveformCheck);
    if (auto* waveScaleBar = findChild<QWidget*>(QStringLiteral("waveAutoScaleBar"))) {
      cleanModeLayout->addWidget(waveScaleBar, 1);
    }
    cleanModeLayout->addStretch(1);
    if (ui_.verticalLayout_multi_channel_wave) {
      ui_.verticalLayout_multi_channel_wave->insertWidget(0, cleanModeBar);
    }
    connect(ui_.cleanWaveformCheck, &QCheckBox::toggled, this, [this](bool enabled) {
      if (ui_.horizontalLayoutWidget) ui_.horizontalLayoutWidget->setVisible(!enabled);
      if (ui_.horizontalLayoutWidget_2) ui_.horizontalLayoutWidget_2->setVisible(!enabled);
      if (ui_.showAmplitudeCheck) ui_.showAmplitudeCheck->setVisible(!enabled);
      if (ui_.showSignalParametersCheck) ui_.showSignalParametersCheck->setVisible(!enabled);
      if (ui_.englishWaveformCheck) ui_.englishWaveformCheck->setVisible(!enabled);
      if (ui_.horizontalLayoutWidget_3) ui_.horizontalLayoutWidget_3->setVisible(!enabled);
      if (auto* waveScaleBar = findChild<QWidget*>(QStringLiteral("waveAutoScaleBar"))) {
        waveScaleBar->setVisible(!enabled);
      }
      if (ui_.cleanWaveformCheck) ui_.cleanWaveformCheck->setVisible(true);
    });
  }
  const int compactLineEditHeight = [&]() {
    if (ui_.normalizeCheck) return std::max(24, ui_.normalizeCheck->sizeHint().height());
    if (ui_.avgCheck) return std::max(24, ui_.avgCheck->sizeHint().height());
    return 24;
  }();
  const auto applyCompactLineEditStyle = [compactLineEditHeight](QLineEdit* edit) {
    if (!edit) return;
    edit->setFixedHeight(compactLineEditHeight);
    edit->setStyleSheet(QStringLiteral(
      "QLineEdit {"
      " min-height: 0px;"
      " max-height: %1px;"
      " padding: 0 8px;"
      " border-radius: 10px;"
      "}"
    ).arg(compactLineEditHeight));
  };
  applyCompactLineEditStyle(ui_.lowcutEdit);
  applyCompactLineEditStyle(ui_.highcutEdit);
  applyCompactLineEditStyle(ui_.orderEdit);
  applyCompactLineEditStyle(ui_.wienerStrengthEdit);
  applyCompactLineEditStyle(ui_.wienerWindowEdit);

  const auto applyCompactWaveButtonStyle = [compactLineEditHeight](QPushButton* button, int minWidth) {
    if (!button) return;
    button->setFixedHeight(compactLineEditHeight + 2);
    button->setMinimumWidth(minWidth);
    button->setStyleSheet(QStringLiteral(
      "QPushButton {"
      " min-height: 0px;"
      " max-height: %1px;"
      " padding: 0 14px;"
      " border-radius: 10px;"
      "}"
    ).arg(compactLineEditHeight + 2));
  };
  applyCompactWaveButtonStyle(ui_.pauseBtn, 72);
  applyCompactWaveButtonStyle(ui_.refreshBtn, 72);
  applyCompactWaveButtonStyle(ui_.adjustment_mode, 168);

  if (ui_.gridLayout) {
    const QList<QWidget*> wifiCompactWidgets = {
      ui_.pushButton_3,
      ui_.ip_combo_2,
      ui_.send_cmd_btn,
      ui_.send_all_btn,
      ui_.change_ssid,
      ui_.data_imcoming,
      ui_.set_gain,
      ui_.set_sleep,
      ui_.set_SampleRate,
      ui_.save_data_btn,
      ui_.uuid_request,
      ui_.send_ota,
      ui_.set_uuid,
      ui_.ota_flash,
      ui_.pushButton_6,
      ui_.set_csv,
      ui_.hammer_mode
    };
    for (QWidget* widget : wifiCompactWidgets) {
      if (!widget) continue;
      widget->setMinimumWidth(180);
      widget->setMaximumWidth(260);
      ui_.gridLayout->setAlignment(widget, Qt::AlignHCenter);
    }
    if (ui_.textEdit_3) {
      ui_.textEdit_3->setMinimumWidth(360);
      ui_.textEdit_3->setMaximumWidth(532);
      ui_.gridLayout->setAlignment(ui_.textEdit_3, Qt::AlignHCenter);
    }
  }

  if (ui_.gridLayout_4) {
    ui_.gridLayout_4->setColumnStretch(0, 1);
    ui_.gridLayout_4->setColumnStretch(1, 1);

    const QList<QPushButton*> uwbGridButtons = {
      ui_.choose_uuid,
      ui_.Calibration_mode,
      ui_.send_uwb,
      ui_.hammer_mode
    };
    for (QPushButton* button : uwbGridButtons) {
      if (!button) continue;
      button->setMinimumWidth(0);
      button->setMaximumWidth(QWIDGETSIZE_MAX);
      button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    }
  }

  appendLog(QStringLiteral("[UI] 当前可执行文件：%1").arg(QCoreApplication::applicationFilePath()));
  appendUwbLog(QStringLiteral("[UWB] 新日志格式已启用：使用“命令下发设备/主机/从机”字段辅助排查。"), false);

  if (ui_.horizontalLayout_3 && ui_.sys_status_texts_2) {
    ui_.sys_status_texts_2->setObjectName(QStringLiteral("config_status_log"));

    auto* overviewPanel = new QWidget(ui_.sys_config);
    overviewPanel->setObjectName(QStringLiteral("config_root_panel"));
    auto* overviewLayout = new QVBoxLayout(overviewPanel);
    overviewLayout->setContentsMargins(18, 18, 18, 18);
    overviewLayout->setSpacing(16);

    auto* headerRow = new QHBoxLayout();
    headerRow->setSpacing(16);
    auto* headerTextLayout = new QVBoxLayout();
    headerTextLayout->setSpacing(8);
    auto* headerTitle = new QLabel(QStringLiteral("设备配置总览"), overviewPanel);
    headerTitle->setObjectName(QStringLiteral("config_page_title"));
    auto* headerCaption = new QLabel(QStringLiteral("保留原始设备统计明细，同时在上方汇总在线数、UUID登记、采样包和接收流量，方便在设备设置页直接查看当前状态。"), overviewPanel);
    headerCaption->setObjectName(QStringLiteral("config_page_caption"));
    headerCaption->setWordWrap(true);
    headerTextLayout->addWidget(headerTitle);
    headerTextLayout->addWidget(headerCaption);

    configOverviewBadge_ = new QLabel(QStringLiteral("等待设备活跃"), overviewPanel);
    configOverviewBadge_->setObjectName(QStringLiteral("config_side_badge"));
    configOverviewBadge_->setAlignment(Qt::AlignCenter);

    headerRow->addLayout(headerTextLayout, 1);
    headerRow->addStretch();
    headerRow->addWidget(configOverviewBadge_, 0, Qt::AlignTop);
    overviewLayout->addLayout(headerRow);

    auto* statsLayout = new QHBoxLayout();
    statsLayout->setSpacing(14);

    const auto createStatCard = [this, overviewPanel, statsLayout](const QString& accent,
                                                                   const QString& title,
                                                                   const QString& hint,
                                                                   QLabel** valueLabel) {
      auto* card = new QWidget(overviewPanel);
      card->setObjectName(QStringLiteral("config_stat_card"));
      card->setProperty("accent", accent);
      auto* cardLayout = new QVBoxLayout(card);
      cardLayout->setContentsMargins(18, 16, 18, 16);
      cardLayout->setSpacing(8);

      auto* titleLabel = new QLabel(title, card);
      titleLabel->setObjectName(QStringLiteral("config_stat_title"));
      auto* metricValue = new QLabel(QStringLiteral("0"), card);
      metricValue->setObjectName(QStringLiteral("config_stat_value"));
      auto* hintLabel = new QLabel(hint, card);
      hintLabel->setObjectName(QStringLiteral("config_stat_hint"));
      hintLabel->setWordWrap(true);

      cardLayout->addWidget(titleLabel);
      cardLayout->addWidget(metricValue);
      cardLayout->addWidget(hintLabel);
      statsLayout->addWidget(card, 1);
      if (valueLabel) *valueLabel = metricValue;
    };

    createStatCard(QStringLiteral("mint"), QStringLiteral("在线设备"), QStringLiteral("当前仍保持连接并持续上报的设备数量"), &configDeviceCountValue_);
    createStatCard(QStringLiteral("blue"), QStringLiteral("已登记 UUID"), QStringLiteral("已识别出 UUID 并进入状态统计的设备数量"), &configUuidCountValue_);
    createStatCard(QStringLiteral("gold"), QStringLiteral("累计采样包"), QStringLiteral("本轮统计中所有设备上报的数据包总数"), &configPacketCountValue_);
    createStatCard(QStringLiteral("violet"), QStringLiteral("累计接收流量"), QStringLiteral("设备设置页当前汇总到的采样字节流量"), &configBytesCountValue_);
    overviewLayout->addLayout(statsLayout);

    auto* footerBar = new QWidget(overviewPanel);
    footerBar->setObjectName(QStringLiteral("config_footer_bar"));
    auto* footerLayout = new QHBoxLayout(footerBar);
    footerLayout->setContentsMargins(18, 12, 18, 12);
    footerLayout->setSpacing(10);
    configOverviewFooter_ = new QLabel(QStringLiteral("当前尚未收到 device_stats 事件。"), footerBar);
    configOverviewFooter_->setObjectName(QStringLiteral("config_footer_label"));
    configOverviewFooter_->setWordWrap(true);
    footerLayout->addWidget(configOverviewFooter_);
    overviewLayout->addWidget(footerBar);

    auto* logCard = new QWidget(overviewPanel);
    logCard->setObjectName(QStringLiteral("config_log_card"));
    logCard->setMinimumHeight(0);
    logCard->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Ignored);
    auto* logLayout = new QVBoxLayout(logCard);
    logLayout->setContentsMargins(16, 16, 16, 16);
    logLayout->setSpacing(10);
    auto* logTitle = new QLabel(QStringLiteral("设备统计明细"), logCard);
    logTitle->setObjectName(QStringLiteral("config_stat_title"));

    const auto setupDeviceStatsTable = [](QTableWidget* table) {
      if (!table) return;
      table->setObjectName(QStringLiteral("device_stats_table"));
      table->setColumnCount(8);
      table->setHorizontalHeaderLabels({
        QStringLiteral("序号"),
        QStringLiteral("状态"),
        QStringLiteral("UUID"),
        QStringLiteral("设备IP"),
        QStringLiteral("上次连接"),
        QStringLiteral("在线时长"),
        QStringLiteral("电量"),
        QStringLiteral("采样统计")
      });
      table->setEditTriggers(QAbstractItemView::NoEditTriggers);
      table->setSelectionMode(QAbstractItemView::NoSelection);
      table->setFocusPolicy(Qt::NoFocus);
      table->setWordWrap(true);
      table->verticalHeader()->setVisible(false);
      table->verticalHeader()->setDefaultSectionSize(108);
      table->horizontalHeader()->setStretchLastSection(false);
      table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
      table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
      table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
      table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
      table->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
      table->horizontalHeader()->setSectionResizeMode(5, QHeaderView::ResizeToContents);
      table->horizontalHeader()->setSectionResizeMode(6, QHeaderView::ResizeToContents);
      table->horizontalHeader()->setSectionResizeMode(7, QHeaderView::Stretch);
      table->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
      table->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
      table->setMinimumHeight(250);
      table->setMaximumHeight(410);
      table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
      table->setShowGrid(true);
    };

    deviceStatsEmptyLabel_ = new QLabel(QStringLiteral("当前没有在线设备。设备连接后，这里会自动登记其 UUID、连接时间、运行状态和历史记录入口。"), logCard);
    deviceStatsEmptyLabel_->setObjectName(QStringLiteral("config_page_caption"));
    deviceStatsEmptyLabel_->setAlignment(Qt::AlignCenter);
    deviceStatsEmptyLabel_->setWordWrap(true);

    deviceStatsTablesHost_ = new QWidget(logCard);
    auto* tablesLayout = new QHBoxLayout(deviceStatsTablesHost_);
    tablesLayout->setContentsMargins(0, 0, 0, 0);
    tablesLayout->setSpacing(12);

    deviceStatsLeftTable_ = new QTableWidget(deviceStatsTablesHost_);
    deviceStatsRightTable_ = new QTableWidget(deviceStatsTablesHost_);
    setupDeviceStatsTable(deviceStatsLeftTable_);
    setupDeviceStatsTable(deviceStatsRightTable_);
    tablesLayout->addWidget(deviceStatsLeftTable_, 1);
    tablesLayout->addWidget(deviceStatsRightTable_, 1);

    ui_.sys_status_texts_2->hide();
    logLayout->addWidget(logTitle);
    logLayout->addWidget(deviceStatsEmptyLabel_);
    logLayout->addWidget(deviceStatsTablesHost_, 1);
    overviewLayout->addWidget(logCard, 1);

    // Keep the original traffic statistics and history actions accessible,
    // while making the consolidated status snapshots the default page.
    auto* settingsTabs = new QTabWidget(ui_.sys_config);
    deviceSettingsPanel_ = new DeviceSettingsPanel(settingsTabs);
    settingsTabs->addTab(deviceSettingsPanel_, QStringLiteral("设备信息"));
    settingsTabs->addTab(overviewPanel, QStringLiteral("采样统计明细"));
    ui_.horizontalLayout_3->addWidget(settingsTabs, 1);
    connect(deviceSettingsPanel_, &DeviceSettingsPanel::requestReady, this, [this](const QJsonObject& request) {
      if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState ||
          (cloud_gateway_mode_ && !cloud_gateway_logged_in_)) {
        deviceSettingsPanel_->setBackendConnected(false);
        return;
      }
      sendJson(request);
      if (request.value("id").toString().startsWith(QStringLiteral("ui-device-information-"))) {
        appendLog(QStringLiteral("[STA] 一键更新：已请求向全部在线设备群发 STS3 查询，等待状态回包。"));
      } else {
        const auto params = request.value("params").toObject();
        const QByteArray bytes = QByteArray::fromBase64(params.value("payload").toString().toLatin1());
        const QString command = QString::fromLatin1(bytes.mid(4, 4)).remove(QChar('\0'));
        appendLog(QStringLiteral("[设备设置] 已请求发送 AT+%1 → %2").arg(command,
            request.value("action").toString() == QStringLiteral("broadcast_raw") ? QStringLiteral("全部在线设备") : params.value("ip").toString()));
      }
    });

    renderDeviceStatsDetail();
    updateDeviceStatsOverview(0, 0, 0, 0, 0);

  }

  if (ui_.verticalLayout){
    autoStaStatusPollCheck_ = new QCheckBox(QStringLiteral("自动请求设备状态包（10分钟）"), ui_.tab_system_status);
    autoStaStatusPollCheck_->setObjectName(QStringLiteral("auto_sta_status_poll_check"));
    autoStaStatusPollCheck_->setChecked(false);
    autoStaStatusPollCheck_->setToolTip(QStringLiteral("勾选后，backend 会每 10 分钟自动向在线设备请求一次 STA 状态包。默认关闭。"));

    const int insertIndex = ui_.checkBox ? ui_.verticalLayout->indexOf(ui_.checkBox) : -1;
    if (insertIndex >= 0) {
      ui_.verticalLayout->insertWidget(insertIndex, autoStaStatusPollCheck_);
    } else {
      ui_.verticalLayout->addWidget(autoStaStatusPollCheck_);
    }

    connect(autoStaStatusPollCheck_, &QCheckBox::toggled, this, [this](bool checked) {
      QJsonObject params;
      params[QStringLiteral("auto_sta_status_poll")] = checked ? QStringLiteral("1") : QStringLiteral("0");

      QJsonObject req;
      req[QStringLiteral("kind")] = QStringLiteral("request");
      req[QStringLiteral("id")] = QStringLiteral("ui-set-auto-sta-status-poll");
      req[QStringLiteral("action")] = QStringLiteral("set_options");
      req[QStringLiteral("params")] = params;
      sendJson(req);

      appendLog(checked
        ? QStringLiteral("[STA] 已开启自动状态请求：backend 将每10分钟请求一次设备状态包")
        : QStringLiteral("[STA] 已关闭自动状态请求：backend 不再周期性请求设备状态包"));
    });

    nativeQtStyleCheck_ = new QCheckBox(QStringLiteral("Qt 原始风格（不使用 CSS 美化）"), ui_.tab_system_status);
    nativeQtStyleCheck_->setObjectName(QStringLiteral("native_qt_style_check"));
    nativeQtStyleCheck_->setToolTip(QStringLiteral("勾选后清除当前页面的 Qt Style Sheet，恢复 Qt 当前平台的原始控件风格。"));
    const int nativeStyleInsertIndex = ui_.verticalLayout->indexOf(autoStaStatusPollCheck_);
    if (nativeStyleInsertIndex >= 0) {
      ui_.verticalLayout->insertWidget(nativeStyleInsertIndex + 1, nativeQtStyleCheck_);
    } else {
      ui_.verticalLayout->addWidget(nativeQtStyleCheck_);
    }


    auto* rawBytesRow = new QWidget(ui_.tab_system_status);
    rawBytesRow->setObjectName(QStringLiteral("raw_sensor_bytes_options_row"));
    auto* rawBytesLayout = new QHBoxLayout(rawBytesRow);
    rawBytesLayout->setContentsMargins(0, 0, 0, 0);
    rawBytesLayout->setSpacing(18);
    rawHexBytesCheck_ = new QCheckBox(QStringLiteral("十六进制字节"), rawBytesRow);
    rawHexBytesCheck_->setObjectName(QStringLiteral("raw_hex_bytes_check"));
    rawHexBytesCheck_->setToolTip(QStringLiteral("在设备状态日志中显示每台设备上报的原始十六进制字节。数据量较大，默认关闭。"));
    rawByteDecodeCheck_ = new QCheckBox(QStringLiteral("字节转化"), rawBytesRow);
    rawByteDecodeCheck_->setObjectName(QStringLiteral("raw_byte_decode_check"));
    rawByteDecodeCheck_->setToolTip(QStringLiteral("将原始字节按UTF-8/可打印ASCII转成可读文本；不可打印字节显示为\\xNN。"));
    rawBytesLayout->addWidget(rawHexBytesCheck_);
    rawBytesLayout->addWidget(rawByteDecodeCheck_);
    rawBytesLayout->addStretch(1);

    const int rawInsertIndex = ui_.checkBox ? ui_.verticalLayout->indexOf(ui_.checkBox) : -1;
    if (rawInsertIndex >= 0) ui_.verticalLayout->insertWidget(rawInsertIndex, rawBytesRow);
    else ui_.verticalLayout->addWidget(rawBytesRow);

    const auto updateRawSensorBytesOption = [this]() {
      const bool enabled = (rawHexBytesCheck_ && rawHexBytesCheck_->isChecked())
        || (rawByteDecodeCheck_ && rawByteDecodeCheck_->isChecked());
      QJsonObject params;
      params[QStringLiteral("ui_raw_sensor_bytes")] = enabled ? QStringLiteral("1") : QStringLiteral("0");
      QJsonObject req;
      req[QStringLiteral("kind")] = QStringLiteral("request");
      req[QStringLiteral("id")] = QStringLiteral("ui-set-raw-sensor-bytes");
      req[QStringLiteral("action")] = QStringLiteral("set_options");
      req[QStringLiteral("params")] = params;
      sendJson(req);
      if (ui_.sys_status_texts && ui_.sys_status_texts->document()) {
        ui_.sys_status_texts->document()->setMaximumBlockCount(enabled ? 300 : 2000);
      }
      appendLog(enabled
        ? QStringLiteral("[RX_RAW] 已开启设备原始字节显示；实时波形期间日志数据量较大，仅保留最近300行")
        : QStringLiteral("[RX_RAW] 已关闭设备原始字节显示"));
    };
    connect(rawHexBytesCheck_, &QCheckBox::toggled, this, [updateRawSensorBytesOption](bool) {
      updateRawSensorBytesOption();
    });
    connect(rawByteDecodeCheck_, &QCheckBox::toggled, this, [updateRawSensorBytesOption](bool) {
      updateRawSensorBytesOption();
    });
  }

  if (ui_.horizontalLayout_9 && ui_.sys_status_texts_7) {
    ui_.sys_status_texts_7->setObjectName(QStringLiteral("alarm_status_log"));

    auto* overviewPanel = new QWidget(ui_.tab_6);
    overviewPanel->setObjectName(QStringLiteral("config_root_panel"));
    auto* overviewLayout = new QVBoxLayout(overviewPanel);
    overviewLayout->setContentsMargins(18, 18, 18, 18);
    overviewLayout->setSpacing(16);

    auto* headerRow = new QHBoxLayout();
    headerRow->setSpacing(16);
    auto* headerTextLayout = new QVBoxLayout();
    headerTextLayout->setSpacing(8);
    auto* headerTitle = new QLabel(QStringLiteral("告警信息总览"), overviewPanel);
    headerTitle->setObjectName(QStringLiteral("config_page_title"));
    auto* headerCaption = new QLabel(QStringLiteral("保留原始告警日志，同时在上方汇总告警总数、涉及设备、最近告警时间和未读数量，便于快速定位异常。"), overviewPanel);
    headerCaption->setObjectName(QStringLiteral("config_page_caption"));
    headerCaption->setWordWrap(true);
    headerTextLayout->addWidget(headerTitle);
    headerTextLayout->addWidget(headerCaption);

    alarmOverviewBadge_ = new QLabel(QStringLiteral("当前无告警"), overviewPanel);
    alarmOverviewBadge_->setObjectName(QStringLiteral("config_side_badge"));
    alarmOverviewBadge_->setAlignment(Qt::AlignCenter);

    headerRow->addLayout(headerTextLayout, 1);
    headerRow->addStretch();
    headerRow->addWidget(alarmOverviewBadge_, 0, Qt::AlignTop);
    overviewLayout->addLayout(headerRow);

    auto* statsLayout = new QHBoxLayout();
    statsLayout->setSpacing(14);
    const auto createStatCard = [overviewPanel, statsLayout](const QString& accent,
                                                             const QString& title,
                                                             const QString& hint,
                                                             QLabel** valueLabel) {
      auto* card = new QWidget(overviewPanel);
      card->setObjectName(QStringLiteral("config_stat_card"));
      card->setProperty("accent", accent);
      auto* cardLayout = new QVBoxLayout(card);
      cardLayout->setContentsMargins(18, 16, 18, 16);
      cardLayout->setSpacing(8);

      auto* titleLabel = new QLabel(title, card);
      titleLabel->setObjectName(QStringLiteral("config_stat_title"));
      auto* metricValue = new QLabel(QStringLiteral("0"), card);
      metricValue->setObjectName(QStringLiteral("config_stat_value"));
      auto* hintLabel = new QLabel(hint, card);
      hintLabel->setObjectName(QStringLiteral("config_stat_hint"));
      hintLabel->setWordWrap(true);

      cardLayout->addWidget(titleLabel);
      cardLayout->addWidget(metricValue);
      cardLayout->addWidget(hintLabel);
      statsLayout->addWidget(card, 1);
      if (valueLabel) *valueLabel = metricValue;
    };

    createStatCard(QStringLiteral("rose"), QStringLiteral("累计告警数"), QStringLiteral("当前告警页已接收并缓存的告警总条数"), &alarmCountValue_);
    createStatCard(QStringLiteral("blue"), QStringLiteral("涉及设备数"), QStringLiteral("产生过告警的 UUID/设备数量"), &alarmDeviceCountValue_);
    createStatCard(QStringLiteral("gold"), QStringLiteral("最近告警时间"), QStringLiteral("最新一条告警的上报时间"), &alarmLatestTimeValue_);
    createStatCard(QStringLiteral("violet"), QStringLiteral("当前未读"), QStringLiteral("尚未切到告警页查看的告警数量"), &alarmUnreadValue_);
    overviewLayout->addLayout(statsLayout);

    auto* footerBar = new QWidget(overviewPanel);
    footerBar->setObjectName(QStringLiteral("config_footer_bar"));
    auto* footerLayout = new QHBoxLayout(footerBar);
    footerLayout->setContentsMargins(18, 12, 18, 12);
    footerLayout->setSpacing(10);
    alarmOverviewFooter_ = new QLabel(QStringLiteral("当前尚未收到任何告警。"), footerBar);
    alarmOverviewFooter_->setObjectName(QStringLiteral("config_footer_label"));
    alarmOverviewFooter_->setWordWrap(true);
    footerLayout->addWidget(alarmOverviewFooter_);
    overviewLayout->addWidget(footerBar);

    auto* tableCard = new QWidget(overviewPanel);
    tableCard->setObjectName(QStringLiteral("config_log_card"));
    auto* tableLayout = new QVBoxLayout(tableCard);
    tableLayout->setContentsMargins(16, 16, 16, 16);
    tableLayout->setSpacing(10);
    auto* tableTitle = new QLabel(QStringLiteral("告警明细表"), tableCard);
    tableTitle->setObjectName(QStringLiteral("config_stat_title"));

    alarmEmptyLabel_ = new QLabel(QStringLiteral("当前没有告警记录。新的 cmd_error 或 DAT ZERO 告警到来后，这里会自动按 UUID、时间和报警信息登记。"), tableCard);
    alarmEmptyLabel_->setObjectName(QStringLiteral("config_page_caption"));
    alarmEmptyLabel_->setAlignment(Qt::AlignCenter);
    alarmEmptyLabel_->setWordWrap(true);

    alarmTable_ = new QTableWidget(tableCard);
    alarmTable_->setObjectName(QStringLiteral("device_stats_table"));
    alarmTable_->setColumnCount(3);
    alarmTable_->setHorizontalHeaderLabels({
      QStringLiteral("UUID"),
      QStringLiteral("时间"),
      QStringLiteral("报警信息")
    });
    alarmTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    alarmTable_->setSelectionMode(QAbstractItemView::NoSelection);
    alarmTable_->setFocusPolicy(Qt::NoFocus);
    alarmTable_->setWordWrap(true);
    alarmTable_->verticalHeader()->setVisible(false);
    alarmTable_->verticalHeader()->setDefaultSectionSize(64);
    alarmTable_->horizontalHeader()->setStretchLastSection(true);
    alarmTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    alarmTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    alarmTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    alarmTable_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    alarmTable_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    ui_.sys_status_texts_7->hide();
    tableLayout->addWidget(tableTitle);
    tableLayout->addWidget(alarmEmptyLabel_);
    tableLayout->addWidget(alarmTable_, 1);
    overviewLayout->addWidget(tableCard, 1);

    ui_.horizontalLayout_9->addWidget(overviewPanel, 1);

    renderAlarmDetail();
    updateAlarmOverview();
  }

  updateConnectionBadges(QStringLiteral("已断开连接"), QStringLiteral("disconnected"));

  // 报警信息页签：初始化未读红点（右上角数字）
  if (ui_.tabWidget && ui_.tab_6){
    alarmTabIndex_ = ui_.tabWidget->indexOf(ui_.tab_6);
    if (alarmTabIndex_ >= 0){
      QTabBar* tabBar = ui_.tabWidget->tabBar();
      if (tabBar){
        alarmUnreadBadge_ = new QLabel(tabBar);
        alarmUnreadBadge_->setAlignment(Qt::AlignCenter);
        alarmUnreadBadge_->setFixedHeight(16);
        alarmUnreadBadge_->setMinimumWidth(16);
        alarmUnreadBadge_->setStyleSheet(QStringLiteral("QLabel{background:#E53935;color:white;border-radius:8px;padding:0 4px;font-size:10px;font-weight:600;}"));
        tabBar->setTabButton(alarmTabIndex_, QTabBar::RightSide, alarmUnreadBadge_);
        updateAlarmUnreadBadge();
      }
      connect(ui_.tabWidget, &QTabWidget::currentChanged, this, [this](int idx){
        if (idx == alarmTabIndex_) clearAlarmUnread();
      });
    }
  }

  sock_ = new QTcpSocket(this);
  sock_->setProxy(QNetworkProxy::NoProxy);
  sock_->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 4 * 1024 * 1024);
  sock_->setSocketOption(QAbstractSocket::LowDelayOption, 1);
  connect(sock_, &QTcpSocket::connected, this, &AppWindow::onConnected);
  connect(sock_, &QTcpSocket::disconnected, this, &AppWindow::onDisconnected);
  connect(sock_, &QTcpSocket::readyRead, this, &AppWindow::onReadyRead);
  connect(sock_, &QTcpSocket::errorOccurred, this, &AppWindow::onErrorOccurred);
  /*
  if (ui_.connect_server){
    connect(ui_.connect_server, &QPushButton::clicked, this, &AppWindow::doConnect);
  }
  */
  if (ui_.refresh_status){
    connect(ui_.refresh_status, &QPushButton::clicked, this, &AppWindow::requestList);
  }
  if (ui_.sync_devs){
    connect(ui_.sync_devs, &QPushButton::clicked, this, &AppWindow::onSyncDevs);
  }
  if (ui_.pushButton_3){
    ui_.pushButton_3->setText(QStringLiteral("请选择AT指令"));
    ui_.pushButton_3->setToolTip(QStringLiteral("点击选择一条AT指令，并自动填充到输入框"));
    connect(ui_.pushButton_3, &QPushButton::clicked, this, &AppWindow::onChooseCmdTemplate);
  }
  if (ui_.ip_combo_2){
    ui_.ip_combo_2->setText(QStringLiteral("请选择设备"));
    ui_.ip_combo_2->setToolTip(QStringLiteral("点击选择一个在线设备 (IP)"));
    connect(ui_.ip_combo_2, &QPushButton::clicked, this, [this](){
      // 先向后端请求最新在线设备，再弹出选择器
      pending_open_ip_picker2_ = true;
      appendLog(QStringLiteral("正在向后端请求在线设备列表..."));
      requestList();
    });
  }
  if (ui_.send_all_btn){
    connect(ui_.send_all_btn, &QPushButton::clicked, this, &AppWindow::onSendAll);
  }
  if (ui_.send_cmd_btn){
    connect(ui_.send_cmd_btn, &QPushButton::clicked, this, &AppWindow::onSendOne);
  }
  if (ui_.udp_brod){
    connect(ui_.udp_brod, &QPushButton::clicked, this, &AppWindow::onUdpBrod);
  }
  if (ui_.server_status_btn){
    ui_.server_status_btn->setText(QStringLiteral("服务器管理"));
    ui_.server_status_btn->setToolTip(QStringLiteral("查看服务器状态、日志，或下载服务器 DAT 数据"));
    connect(ui_.server_status_btn, &QPushButton::clicked, this, &AppWindow::onServerManageClicked);
  }

  // WIFI 管理区按钮：轮询、取消、修改SSID
  /*
  if (ui_.poll_configuration){
    connect(ui_.poll_configuration, &QPushButton::clicked, this, &AppWindow::onPollConfigurationClicked);
  }
  if (ui_.cancel_poll){
    connect(ui_.cancel_poll, &QPushButton::clicked, this, &AppWindow::onCancelPollClicked);
  }
  */
  if (ui_.change_ssid){
    connect(ui_.change_ssid, &QPushButton::clicked, this, &AppWindow::onChangeSsidClicked);
  }
  if (ui_.set_SampleRate){
    connect(ui_.set_SampleRate, &QPushButton::clicked, this, &AppWindow::onSetSampleRateClicked);
  }
  if (ui_.set_gain){
    connect(ui_.set_gain, &QPushButton::clicked, this, &AppWindow::onSetGainClicked);
  }
  if (ui_.set_sleep){
    connect(ui_.set_sleep, &QPushButton::clicked, this, &AppWindow::onSetSleepClicked);
  }
  /*
  if (ui_.set_offset){
    connect(ui_.set_offset, &QPushButton::clicked, this, &AppWindow::onSetOffsetClicked);
  }
  */
  /*
  if (ui_.led_flash){
    connect(ui_.led_flash, &QPushButton::clicked, this, &AppWindow::onLedFlashClicked, Qt::UniqueConnection);
  }
  */
  if (ui_.save_data_btn){
    ui_.save_data_btn->setToolTip(QStringLiteral("一次性保存已收到的历史 DAT 数据到 data 目录"));
    connect(ui_.save_data_btn, &QPushButton::clicked, this, &AppWindow::onSaveDataClicked, Qt::UniqueConnection);
  }
  if (ui_.send_ota){
    connect(ui_.send_ota, &QPushButton::clicked, this, &AppWindow::onSendOtaClicked, Qt::UniqueConnection);
  }
  if (ui_.ota_flash){
    connect(ui_.ota_flash, &QPushButton::clicked, this, &AppWindow::onOtaFlashClicked, Qt::UniqueConnection);
  }

/*
  if (ui_.send_config){
    connect(ui_.send_config, &QPushButton::clicked, this, &AppWindow::onSendConfigClicked);
  }
*/
  if (ui_.send_uwb){
    ui_.send_uwb->setText(QStringLiteral("UWB控制(0-5；BROD 7-10)"));
    ui_.send_uwb->setToolTip(QStringLiteral("打开 UWB 控制面板，支持 UWB 0-5、6 UWB广播组合流程，以及 AT+BROD 7-10 Wi-Fi/TCP 广播控制"));
    connect(ui_.send_uwb, &QPushButton::clicked, this, &AppWindow::onSendUwbClicked, Qt::UniqueConnection);
  }
  if (ui_.hammer_mode){
    ui_.hammer_mode->setToolTip(QStringLiteral("先通知 UWB 上位机进入锤击模式，再选择锤击点并启动锤击测距流程"));
    connect(ui_.hammer_mode, &QPushButton::clicked, this, &AppWindow::onHammerModeClicked, Qt::UniqueConnection);
  }
  if (ui_.choose_xy){
    ui_.choose_xy->setToolTip(QStringLiteral("选择定位坐标 CSV 文件，格式为 UUID,X,Y；第二行坐标作为 SRC。"));
    connect(ui_.choose_xy, &QPushButton::clicked, this, &AppWindow::onChooseXyClicked, Qt::UniqueConnection);
  }
  if (ui_.draw_xy){
    ui_.draw_xy->setToolTip(QStringLiteral("将已加载的坐标文件绘制到定位信息展示页，支持缩放和平移。"));
    connect(ui_.draw_xy, &QPushButton::clicked, this, &AppWindow::onDrawXyClicked, Qt::UniqueConnection);
  }
  if (ui_.reset_xy){
    ui_.reset_xy->setToolTip(QStringLiteral("将定位坐标图恢复到初始显示范围。"));
    connect(ui_.reset_xy, &QPushButton::clicked, this, &AppWindow::onResetXyClicked, Qt::UniqueConnection);
  }
  if (ui_.Calibration_mode){
    ui_.Calibration_mode->setToolTip(QStringLiteral("先发送 MODE 标定模式指令，再打开 0m-21m 标定距离下发窗口"));
    connect(ui_.Calibration_mode, &QPushButton::clicked, this, &AppWindow::onCalibrationModeClicked, Qt::UniqueConnection);
  }
  if (ui_.scan_mode){
    ui_.scan_mode->setToolTip(QStringLiteral("随机抽取 N 台设备，分别测试串行和并行测距，总结最优时间方案"));
    connect(ui_.scan_mode, &QPushButton::clicked, this, &AppWindow::onScanModeClicked, Qt::UniqueConnection);
  }
  if (ui_.pushButton_2){
    ui_.pushButton_2->setCheckable(true);
    ui_.pushButton_2->setChecked(uwb_range_log_enabled_);
    ui_.pushButton_2->setText(QStringLiteral("UWB测距日志：写入"));
    ui_.pushButton_2->setToolTip(QStringLiteral("切换 backend 是否写入每条 UWB 测距结果；关闭后仍保留测距、校准和转发"));
    connect(ui_.pushButton_2, &QPushButton::toggled, this, [this](bool enabled){
      uwb_range_log_enabled_ = enabled;
      ui_.pushButton_2->setText(enabled ? QStringLiteral("UWB测距日志：写入")
                                         : QStringLiteral("UWB测距日志：不写"));
      QJsonObject req;
      req.insert(QStringLiteral("kind"), QStringLiteral("request"));
      req.insert(QStringLiteral("id"), QStringLiteral("ui-uwb-range-log-toggle"));
      req.insert(QStringLiteral("action"), QStringLiteral("set_uwb_range_logging"));
      req.insert(QStringLiteral("params"), QJsonObject{{QStringLiteral("enabled"), enabled}});
      sendJson(req);
    });
  }
  // WIFI 管理：四个按钮（与 wave 名称一致）
/*
  if (ui_.change_para){
    connect(ui_.change_para, &QPushButton::clicked, this, &AppWindow::onChangeParaClicked, Qt::UniqueConnection);
  }
*/
  /*
  if (ui_.request_version){
    connect(ui_.request_version, &QPushButton::clicked, this, &AppWindow::onRequestVersionClicked, Qt::UniqueConnection);
  }
  */
  if (ui_.pushButton_6){
    connect(ui_.pushButton_6, &QPushButton::clicked, this, &AppWindow::onPushButton6Clicked, Qt::UniqueConnection);
  }
  /*
  if (ui_.pps_time){
    connect(ui_.pps_time, &QPushButton::clicked, this, &AppWindow::onPpsTimeClicked, Qt::UniqueConnection);
  }
  */
  if (ui_.adjustment_mode){
    ui_.adjustment_mode->setText(QString::fromUtf8("开启自动调节"));
    connect(ui_.adjustment_mode, &QPushButton::clicked, this, &AppWindow::onAdjustmentModeClicked, Qt::UniqueConnection);
  }
  if (ui_.wave_debug_mode) {
    auto* debugHeartbeat = new QTimer(this);
    debugHeartbeat->setInterval(1000);
    connect(debugHeartbeat, &QTimer::timeout, this, [this]() {
      const qint64 now = QDateTime::currentMSecsSinceEpoch();
      appendWaveDebug(QStringLiteral("HEARTBEAT adjust=%1 socket=%2 stream=%3 rxBuffer=%4 received=%5 cached=%6 lastReceivedAgoMs=%7 lastCachedAgoMs=%8 devices=%9 plotDirty=%10 paused=%11 processingPaused=%12")
        .arg(adjustment_mode_on_).arg(sock_ && sock_->state() == QAbstractSocket::ConnectedState)
        .arg(data_stream_enabled_).arg(rx_.size()).arg(waveDebugReceived_).arg(waveDebugCached_)
        .arg(waveDebugLastReceivedMs_ ? now - waveDebugLastReceivedMs_ : -1)
        .arg(waveDebugLastCachedMs_ ? now - waveDebugLastCachedMs_ : -1)
        .arg(multiWaveCache_.size()).arg(wavePlotDirty_)
        .arg(ui_.multi_channel_wave && ui_.multi_channel_wave->property("paused").toBool())
        .arg(ui_.multi_channel_wave && ui_.multi_channel_wave->property("pause_wave_processing").toBool()));
    });
    connect(ui_.wave_debug_mode, &QCheckBox::toggled, this, [this, debugHeartbeat](bool enabled) {
      if (enabled) {
        waveDebugEnabled_ = true;
        waveDebugReceived_ = waveDebugCached_ = 0;
        waveDebugLastReceivedMs_ = waveDebugLastCachedMs_ = 0;
        const QString logDir = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("logs/ui"));
        QDir().mkpath(logDir);
        waveDebugPath_ = QDir(logDir).filePath(QStringLiteral("wave-debug.log"));
        appendWaveDebug(QStringLiteral("DEBUG ON executable=%1").arg(QCoreApplication::applicationFilePath()));
        appendLog(QStringLiteral("[WAVE_DEBUG] 已开启，日志：%1").arg(waveDebugPath_));
        debugHeartbeat->start();
      } else {
        appendWaveDebug(QStringLiteral("DEBUG OFF received=%1 cached=%2").arg(waveDebugReceived_).arg(waveDebugCached_));
        waveDebugEnabled_ = false;
        debugHeartbeat->stop();
        appendLog(QStringLiteral("[WAVE_DEBUG] 已关闭，日志：%1").arg(waveDebugPath_));
      }
    });
  }
  /*
  if (ui_.select_all_para){
    connect(ui_.select_all_para, &QPushButton::clicked, this, &AppWindow::onSelectAllParaClicked, Qt::UniqueConnection);
  }
  if (ui_.select_condition){
    connect(ui_.select_condition, &QPushButton::clicked, this, &AppWindow::onSelectConditionClicked, Qt::UniqueConnection);
  }
  */
  if (ui_.choose_uuid){
    connect(ui_.choose_uuid, &QPushButton::clicked, this, &AppWindow::onChooseUuidClicked, Qt::UniqueConnection);
  }
  if (ui_.uuid_request){
    connect(ui_.uuid_request, &QPushButton::clicked, this, &AppWindow::onUuidRequestClicked, Qt::UniqueConnection);
  }
  if (ui_.set_uuid){
    connect(ui_.set_uuid, &QPushButton::clicked, this, &AppWindow::onSetUuidClicked, Qt::UniqueConnection);
  }
  if (ui_.set_csv){
    connect(ui_.set_csv, &QPushButton::clicked, this, &AppWindow::onSetCsvClicked, Qt::UniqueConnection);
  }
  /*
  if (ui_.Modify_trigger){
    //ui_.Modify_trigger->setText(QString::fromUtf8("Modify_trigger"));
    connect(ui_.Modify_trigger, &QPushButton::clicked, this, &AppWindow::onModifyTriggerClicked, Qt::UniqueConnection);
  }
  */
  if (ui_.data_imcoming){
    // 切换是否从后端接收/处理数据包
    connect(ui_.data_imcoming, &QPushButton::clicked, this, &AppWindow::onToggleDataIncoming);
    ui_.data_imcoming->setToolTip(QStringLiteral("点击切换：暂停/恢复从后端接收数据"));
  }

  // 系统文件页由独立 system_file_plot_app.exe 提供，主 UI 只保留宿主。
  initializeSystemFilePlotHostPage();

  // 勾选“24位数据”后立即重绘当前缓冲数据
  if (ui_.bit24Check && ui_.multi_channel_wave){
    connect(ui_.bit24Check, &QCheckBox::toggled, this, [this](bool){
      scheduleWavePlotRefresh(true);
    });
  }
  if (ui_.showAmplitudeCheck && ui_.multi_channel_wave){
    ui_.showAmplitudeCheck->setChecked(true);
    connect(ui_.showAmplitudeCheck, &QCheckBox::toggled, this, [this](bool){
      scheduleWavePlotRefresh(true);
    });
  }
  if (ui_.multi_channel_wave){
    if (auto lowPowerCheck = this->findChild<QCheckBox*>(QStringLiteral("low_power_mode"))){
      {
        const bool checked = lowPowerCheck->isChecked();
        const QString msg = checked
          ? QStringLiteral("[LOW_POWER] 当前模式：已开启（绘制 3 台指定设备）")
          : QStringLiteral("[LOW_POWER] 当前模式：已关闭（多设备绘制）");
        appendLog(msg);
      }

      connect(lowPowerCheck, &QCheckBox::toggled, this, [this, lowPowerCheck](bool checked){
        if (!ui_.multi_channel_wave) return;

        if (!checked) {
          ui_.multi_channel_wave->setProperty("low_power_selected_ips", QStringList());
          appendLog(QStringLiteral("[LOW_POWER] 低功耗模式已关闭（恢复多设备绘制）"));
          scheduleWavePlotRefresh(true);
          return;
        }

        QStringList candidateIps;
        QSet<QString> seenIps;
        auto appendCandidateIp = [&candidateIps, &seenIps](const QString& rawIp) {
          const QString ip = rawIp.trimmed();
          if (ip.isEmpty() || seenIps.contains(ip)) return;
          seenIps.insert(ip);
          candidateIps.push_back(ip);
        };

        for (const QString& ip : lastSensors_) appendCandidateIp(ip);
        for (const auto& kv : multiWaveCache_) appendCandidateIp(QString::fromStdString(kv.first));

        std::sort(candidateIps.begin(), candidateIps.end(), [this](const QString& leftIp, const QString& rightIp) {
          const QString leftUuid = normalizeUuid6(ip_uuid_suffix_.value(leftIp));
          const QString rightUuid = normalizeUuid6(ip_uuid_suffix_.value(rightIp));
          const bool leftHasUuid = !leftUuid.isEmpty();
          const bool rightHasUuid = !rightUuid.isEmpty();
          if (leftHasUuid != rightHasUuid) return leftHasUuid;
          if (leftUuid != rightUuid) return leftUuid < rightUuid;
          return leftIp < rightIp;
        });

        if (candidateIps.size() < 3) {
          {
            QSignalBlocker blocker(lowPowerCheck);
            lowPowerCheck->setChecked(false);
          }
          ui_.multi_channel_wave->setProperty("low_power_selected_ips", QStringList());
          showSafeWarning(this,
            QStringLiteral("设备不足"),
            QStringLiteral("开启低功耗模式至少需要 3 台在线或已接收到波形数据的设备。"));
          appendLog(QStringLiteral("[LOW_POWER] 启用失败：当前可选设备不足 3 台。"));
          scheduleWavePlotRefresh(true);
          return;
        }

        QDialog dlg(this);
        dlg.setWindowTitle(QStringLiteral("选择低功耗模式设备"));
        dlg.setModal(true);
        dlg.resize(420, 360);

        auto* layout = new QVBoxLayout(&dlg);
        auto* tipLabel = new QLabel(QStringLiteral("请选择 3 台设备用于低功耗模式波形显示。"), &dlg);
        tipLabel->setWordWrap(true);
        layout->addWidget(tipLabel);

        auto* listWidget = new QListWidget(&dlg);
        listWidget->setSelectionMode(QAbstractItemView::MultiSelection);
        const QStringList currentSelectedIps = ui_.multi_channel_wave->property("low_power_selected_ips").toStringList();
        for (const QString& ip : candidateIps) {
          const QString uuidText = ip_uuid_suffix_.value(ip).trimmed();
          const QString displayText = uuidText.isEmpty()
            ? ip
            : QStringLiteral("%1 (%2)").arg(ip, uuidText);
          auto* item = new QListWidgetItem(displayText, listWidget);
          item->setData(Qt::UserRole, ip);
          if (currentSelectedIps.contains(ip)) item->setSelected(true);
        }
        if (listWidget->selectedItems().isEmpty()) {
          for (int index = 0; index < std::min(3, listWidget->count()); ++index) {
            if (auto* item = listWidget->item(index)) item->setSelected(true);
          }
        }
        layout->addWidget(listWidget, 1);

        auto* hintLabel = new QLabel(QStringLiteral("提示：必须恰好选择 3 台设备。"), &dlg);
        hintLabel->setWordWrap(true);
        layout->addWidget(hintLabel);

        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, Qt::Horizontal, &dlg);
        buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("启用"));
        buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
        layout->addWidget(buttons);
        QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

        if (dlg.exec() != QDialog::Accepted) {
          {
            QSignalBlocker blocker(lowPowerCheck);
            lowPowerCheck->setChecked(false);
          }
          ui_.multi_channel_wave->setProperty("low_power_selected_ips", QStringList());
          appendLog(QStringLiteral("[LOW_POWER] 已取消开启低功耗模式。"));
          scheduleWavePlotRefresh(true);
          return;
        }

        QStringList selectedIps;
        for (QListWidgetItem* item : listWidget->selectedItems()) {
          const QString ip = item->data(Qt::UserRole).toString().trimmed();
          if (!ip.isEmpty() && !selectedIps.contains(ip)) selectedIps.push_back(ip);
        }

        if (selectedIps.size() != 3) {
          {
            QSignalBlocker blocker(lowPowerCheck);
            lowPowerCheck->setChecked(false);
          }
          ui_.multi_channel_wave->setProperty("low_power_selected_ips", QStringList());
          showSafeWarning(this,
            QStringLiteral("选择数量不符"),
            QStringLiteral("低功耗模式必须恰好选择 3 台设备。"));
          appendLog(QStringLiteral("[LOW_POWER] 启用失败：未选择恰好 3 台设备。"));
          scheduleWavePlotRefresh(true);
          return;
        }

        ui_.multi_channel_wave->setProperty("low_power_selected_ips", selectedIps);
        ui_.multi_channel_wave->setProperty("low_power_target_ip", selectedIps.front());
        appendLog(QStringLiteral("[LOW_POWER] 低功耗模式已开启，选中设备：%1")
          .arg(selectedIps.join(QStringLiteral(", "))));
        scheduleWavePlotRefresh(true);
      });
    }
  }

  // 设置时间滚动：以最小数据时间为锚点，固定窗口5s，按墙钟前滚
  if (ui_.multi_channel_wave){
    // 可调预滚秒数，默认2秒
    if (!ui_.multi_channel_wave->property("preroll_sec").isValid()){
      ui_.multi_channel_wave->setProperty("preroll_sec", 5.0);
    }
    waveRefreshTimer_ = new QTimer(this);
    waveRefreshTimer_->setObjectName("waveScrollTimer");
    // Keep the previous smooth time-axis cadence.  The plot's monotonic clock
    // advances continuously between incoming DAT2 frames, so it must also be
    // redrawn while the cache is unchanged.
    waveRefreshTimer_->setInterval(100);
    connect(waveRefreshTimer_, &QTimer::timeout, this, [this](){ flushWavePlotRefresh(false); });
    waveRefreshTimer_->start();
  }

  initializeTunnelPages();
  LiteAppearance::install(ui_.tabWidget, nativeQtStyleCheck_, buildPresentationStyleSheet(),
                          [this](bool enabled) { applyNativeQtStyle(enabled); }, this);
  installFusionPages();
  QTimer::singleShot(300, this, &AppWindow::doConnect);
}

#include "FusionPages.inc"
#include "FusionScan.inc"
#include "FusionProject.inc"
#include "FusionMeasure.inc"
#include "FusionPair.inc"
#include "FusionRows.inc"

AppWindow::~AppWindow()
{
  handleAppAboutToQuit();
  clearUiRuntimeWaveCache(false);
}

void AppWindow::applyNativeQtStyle(bool enabled)
{
  if (nativeQtStyleEnabled_ == enabled) return;

  if (enabled) {
    savedWindowStyleSheet_ = styleSheet();
    savedWidgetStyleSheets_.clear();

    const auto widgets = findChildren<QWidget*>(QString(), Qt::FindChildrenRecursively);
    savedWidgetStyleSheets_.reserve(widgets.size());
    for (QWidget* widget : widgets) {
      if (!widget) continue;
      savedWidgetStyleSheets_.append(
        qMakePair(QPointer<QWidget>(widget), widget->styleSheet()));
    }

    // The presentation QSS is installed on the main window, but some dialogs
    // and dynamically-created controls also have their own local stylesheets.
    // Clear both levels so the switch really reaches the native Qt style.
    for (QWidget* widget : widgets) {
      if (widget) widget->setStyleSheet(QString());
    }
    setStyleSheet(QString());
    nativeQtStyleEnabled_ = true;
  } else {
    setStyleSheet(savedWindowStyleSheet_);
    for (const auto& saved : savedWidgetStyleSheets_) {
      if (saved.first) saved.first->setStyleSheet(saved.second);
    }
    savedWidgetStyleSheets_.clear();
    savedWindowStyleSheet_.clear();
    nativeQtStyleEnabled_ = false;
  }

  // Force an immediate repaint, including controls whose palette/metrics were
  // previously supplied by the stylesheet wrapper.
  const auto widgets = findChildren<QWidget*>(QString(), Qt::FindChildrenRecursively);
  style()->unpolish(this);
  style()->polish(this);
  update();
  for (QWidget* widget : widgets) {
    if (!widget || !widget->style()) continue;
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
    widget->update();
  }
}

void AppWindow::initializeUwbPluginTab() {
  if (!ui_.tabWidget) return;

  uwbPluginPlaceholder_ = createUwbErrorPage(
    QStringLiteral("UWB画图"),
    QStringLiteral("该页面包含 3D 显示和定位计算模块。为适配低配置平板，首次切换到本页时再加载。"),
    ui_.tabWidget);
  uwbPluginTabIndex_ = ui_.tabWidget->addTab(uwbPluginPlaceholder_, QStringLiteral("UWB画图"));
  if (setupUwbViewTab()) return;
  loadUwbPluginTab();
}

bool AppWindow::setupUwbViewTab() {
#if HAS_EMBEDDED_UWB_VIEW
  if (!ui_.tabWidget || uwbView_) return uwbView_ != nullptr;

  uwbView_ = new UwbView(ui_.tabWidget);
  connect(uwbView_, &UwbView::hammerPointLocalizationRequested, this,
          [this](const QString& uuid) { locateUwbHammerPoint(uuid); });
  connect(uwbView_, &UwbView::debugModeChanged, this, [this](bool enabled) {
    uwbViewDebugEnabled_ = enabled;
    appendUwbLog(QStringLiteral("[UWB_DEBUG] 定位页 Debug 模式：%1").arg(enabled ? QStringLiteral("开启") : QStringLiteral("关闭")), true);
  });
  QWidget* oldPage = ui_.tabWidget->widget(uwbPluginTabIndex_);
  ui_.tabWidget->removeTab(uwbPluginTabIndex_);
  if (oldPage) oldPage->deleteLater();
  uwbPluginTabIndex_ = ui_.tabWidget->insertTab(uwbPluginTabIndex_, uwbView_, QStringLiteral("UWB定位"));
  uwbPluginPlaceholder_ = nullptr;
  uwbPluginLoadAttempted_ = true;
  syncUwbViewOnlineDevices();
  applyUwbViewConfig();
  syncUwbHammerPointFromPositionCsv(true);
  flushUwbViewRangeQueue();
  appendLog(QStringLiteral("[UWB_VIEW] 已加载内嵌式 UWB 定位视图"));
  return true;
#else
  return false;
#endif
}

bool AppWindow::applyUwbViewConfig() {
#if HAS_EMBEDDED_UWB_VIEW
  if (!uwbView_) return false;
  if (uwbViewConfigApplied_) return true;

  const QVector<UwbBaseStationConfig> stationsConfig = effectiveKnownBaseStations();
  std::vector<uwb::Vec3> stations;
  std::vector<uint32_t> stationAddrs;
  stations.reserve(static_cast<size_t>(stationsConfig.size()));
  stationAddrs.reserve(static_cast<size_t>(stationsConfig.size()));

  for (const UwbBaseStationConfig& station : stationsConfig) {
    quint32 addr = 0;
    if (!parseUuidAddr24(station.uuid6, &addr)) continue;
    stations.emplace_back(station.x, station.y, 0.0);
    stationAddrs.push_back(static_cast<uint32_t>(addr));
  }
  if (stations.size() < 3) return false;

  try {
    uwbView_->setStations(stations, stationAddrs);
  } catch (...) {
    appendUwbLog(QStringLiteral("[UWB_VIEW] 基站配置下发异常，已保留 UI 状态，等待下次重试"), true);
    return false;
  }
  uwbViewConfigApplied_ = true;
  appendLog(QStringLiteral("[UWB_VIEW] 已下发 %1 个基站配置").arg(static_cast<int>(stations.size())));
  for (int i = 0; i < static_cast<int>(stationsConfig.size()); ++i) {
    quint32 addr = 0;
    const QString uuid6 = normalizeUuid6(stationsConfig[i].uuid6);
    if (!parseUuidAddr24(uuid6, &addr)) continue;
    appendUwbLog(QStringLiteral("[UWB_VIEW] 基站地址映射：UUID=%1 -> addr=0x%2")
                   .arg(uuid6)
                   .arg(QString::number(addr, 16).toUpper().rightJustified(6, QLatin1Char('0'))));
  }
  sendUwbConfigToCloud(true);
  return true;
#else
  return false;
#endif
}

QJsonObject AppWindow::buildUwbConfigPayload() const {
  QJsonObject payload;
  payload.insert(QStringLiteral("kind"), QStringLiteral("config"));
  payload.insert(QStringLiteral("srcClient"), cloud_gateway_client_id_.trimmed().isEmpty()
    ? QStringLiteral("uwb-host-01")
    : cloud_gateway_client_id_.trimmed());
  payload.insert(QStringLiteral("dstClient"), QStringLiteral("uwb-cloud-01"));
  payload.insert(QStringLiteral("sessionId"), uwbCloudSessionId_);
  payload.insert(QStringLiteral("solveSessionId"), uwbCloudSolveSessionId_);
  payload.insert(QStringLiteral("configVersion"), static_cast<double>(uwbCloudConfigVersion_));

  QJsonObject constraint;
  constraint.insert(QStringLiteral("mode"), QStringLiteral("disabled"));
  constraint.insert(QStringLiteral("surfaceH"), 0.0);
  constraint.insert(QStringLiteral("surfaceA"), 0.0);
  constraint.insert(QStringLiteral("surfaceB"), 0.0);
  constraint.insert(QStringLiteral("surfaceSigma"), 0.003);
  constraint.insert(QStringLiteral("surfaceBandwidth"), 0.0);
  constraint.insert(QStringLiteral("wallY"), 0.0);
  constraint.insert(QStringLiteral("wallProximity"), 0.0);
  constraint.insert(QStringLiteral("tunnelTiltDeg"), 0.0);
  payload.insert(QStringLiteral("constraint"), constraint);

  QJsonArray stations;
  for (const UwbBaseStationConfig& stationConfig : effectiveKnownBaseStations()) {
    quint32 addr = 0;
    if (!parseUuidAddr24(stationConfig.uuid6, &addr)) continue;
    QJsonObject station;
    station.insert(QStringLiteral("addr"), static_cast<double>(addr));
    station.insert(QStringLiteral("x"), stationConfig.x);
    station.insert(QStringLiteral("y"), stationConfig.y);
    station.insert(QStringLiteral("z"), 0.0);
    stations.append(station);
  }
  payload.insert(QStringLiteral("stations"), stations);
  payload.insert(QStringLiteral("optimizeIterations"), 100);
  payload.insert(QStringLiteral("minTags"), 2);

  const QString appDir = QCoreApplication::applicationDirPath();
  const QStringList calibrationCandidates = {
    QDir(appDir).filePath(QStringLiteral("../../data/uwb_calibration.json")),
    QDir(appDir).filePath(QStringLiteral("../data/uwb_calibration.json")),
    QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("data/uwb_calibration.json"))
  };
  for (const QString& candidate : calibrationCandidates) {
    QFile file(candidate);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) continue;
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error == QJsonParseError::NoError && doc.isObject()) {
      QJsonObject calibration = doc.object();
      calibration.insert(QStringLiteral("sourcePath"), QDir::toNativeSeparators(QFileInfo(candidate).absoluteFilePath()));
      payload.insert(QStringLiteral("calibration"), calibration);
    }
    break;
  }
  return payload;
}

void AppWindow::sendUwbConfigToCloud(bool quiet) {
  ++uwbCloudConfigVersion_;
  QJsonObject payload = buildUwbConfigPayload();
  payload.insert(QStringLiteral("configVersion"), static_cast<double>(uwbCloudConfigVersion_));
  const QJsonArray stations = payload.value(QStringLiteral("stations")).toArray();
  if (stations.size() < 3) {
    uwbCloudConfigPending_ = false;
    if (!quiet) appendLog(QStringLiteral("[UWB_VIEW] 云端配置未发送：基站少于 3 个"));
    return;
  }
  if (!cloud_gateway_mode_ || !cloud_gateway_logged_in_ || !sock_ ||
      sock_->state() != QAbstractSocket::ConnectedState) {
    uwbCloudConfigPending_ = true;
    if (!quiet) appendLog(QStringLiteral("[UWB_VIEW] 云端 UWB 配置已准备，等待 gateway 登录后发送"));
    return;
  }
  const QString messageId = QStringLiteral("ui-uwb-config-v%1").arg(uwbCloudConfigVersion_);
  sendUwbCloudPayloadReliable(payload, messageId, QStringLiteral("config"), quiet);
  uwbCloudConfigPending_ = false;
  if (!quiet) appendLog(QStringLiteral("[UWB_VIEW] 已发送云端 UWB 配置：%1 个基站").arg(stations.size()));
}

QJsonObject AppWindow::buildUwbRangePayload(quint32 selfAddr, quint32 targetAddr, double distance, qint64 sourceTimestampMs) const {
  QJsonObject payload;
  payload.insert(QStringLiteral("kind"), QStringLiteral("range"));
  payload.insert(QStringLiteral("srcClient"), cloud_gateway_client_id_.trimmed().isEmpty()
    ? QStringLiteral("uwb-host-01")
    : cloud_gateway_client_id_.trimmed());
  payload.insert(QStringLiteral("dstClient"), QStringLiteral("uwb-cloud-01"));
  payload.insert(QStringLiteral("a"), static_cast<double>(selfAddr));
  payload.insert(QStringLiteral("b"), static_cast<double>(targetAddr));
  payload.insert(QStringLiteral("d"), distance);
  payload.insert(QStringLiteral("sessionId"), uwbCloudSessionId_);
  payload.insert(QStringLiteral("solveSessionId"), uwbCloudSolveSessionId_);
  payload.insert(QStringLiteral("configVersion"), static_cast<double>(uwbCloudConfigVersion_));
  payload.insert(QStringLiteral("measureSessionId"), uwbCloudMeasureSessionId_);
  if (sourceTimestampMs > 0) payload.insert(QStringLiteral("ts"), static_cast<double>(sourceTimestampMs));
  return payload;
}

void AppWindow::sendUwbRangeToCloud(quint32 selfAddr, quint32 targetAddr, double distance, qint64 sourceTimestampMs) {
  if (!cloud_gateway_mode_ || !cloud_gateway_logged_in_ || !sock_) return;
  if (!isAcceptableUwbDistance(distance)) return;

  QJsonObject payload = buildUwbRangePayload(selfAddr, targetAddr, distance, sourceTimestampMs);
  const quint64 rangeSeq = ++uwbCloudRangeSeq_;
  const QString messageId = QStringLiteral("%1-range-%2").arg(uwbCloudMeasureSessionId_).arg(rangeSeq);
  payload.insert(QStringLiteral("rangeSeq"), static_cast<double>(rangeSeq));
  payload.insert(QStringLiteral("messageId"), messageId);
  sendUwbCloudPayloadReliable(payload, messageId, QStringLiteral("range"), true);
  ++uwbCloudRangeSentCount_;

  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  if (uwbCloudRangeSentCount_ <= 10 || uwbCloudRangeSentCount_ % 100 == 0 || nowMs - uwbCloudLastRangeLogMs_ > 5000) {
    uwbCloudLastRangeLogMs_ = nowMs;
    appendUwbLog(QStringLiteral("[UWB_CLOUD] 已发送测距到云端解算：累计=%1 self=%2 target=%3 d=%4")
      .arg(uwbCloudRangeSentCount_)
      .arg(QString::number(selfAddr, 16).toUpper().rightJustified(6, QLatin1Char('0')))
      .arg(QString::number(targetAddr, 16).toUpper().rightJustified(6, QLatin1Char('0')))
      .arg(QString::number(distance, 'f', 3)), true);
  }
}

void AppWindow::sendUwbCloudPayloadReliable(QJsonObject payload, const QString& messageId, const QString& kind, bool quiet) {
  if (messageId.trimmed().isEmpty()) return;
  payload.insert(QStringLiteral("messageId"), messageId);
  payload.insert(QStringLiteral("sentAtMs"), static_cast<double>(QDateTime::currentMSecsSinceEpoch()));

  if (kind == QStringLiteral("config")) {
    for (auto it = pendingUwbCloudMessages_.begin(); it != pendingUwbCloudMessages_.end(); ) {
      if (it.value().kind == QStringLiteral("config")) it = pendingUwbCloudMessages_.erase(it);
      else ++it;
    }
  }

  QJsonObject wrapped;
  wrapped.insert(QStringLiteral("type"), QStringLiteral("backend_request"));
  wrapped.insert(QStringLiteral("boardId"), cloud_gateway_board_id_);
  wrapped.insert(QStringLiteral("clientId"), cloud_gateway_client_id_);
  wrapped.insert(QStringLiteral("id"), messageId);
  wrapped.insert(QStringLiteral("payload"), payload);

  PendingUwbCloudMessage pending;
  pending.envelope = wrapped;
  pending.kind = kind;
  pending.attempts = 0;
  pending.nextSendMs = 0;
  pending.createdMs = QDateTime::currentMSecsSinceEpoch();
  pendingUwbCloudMessages_.insert(messageId, pending);

  if (!quiet) {
    appendUwbLog(QStringLiteral("[UWB_CLOUD] 已加入可靠发送队列：%1 id=%2").arg(kind, messageId), true);
  }
  flushPendingUwbCloudMessages();
}

void AppWindow::flushPendingUwbCloudMessages() {
  if (pendingUwbCloudMessages_.isEmpty()) return;
  if (!cloud_gateway_mode_ || !cloud_gateway_logged_in_ || !sock_ ||
      sock_->state() != QAbstractSocket::ConnectedState) {
    return;
  }

  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  constexpr int kMaxAttempts = 6;
  constexpr qint64 kBaseRetryMs = 1200;

  for (auto it = pendingUwbCloudMessages_.begin(); it != pendingUwbCloudMessages_.end(); ) {
    PendingUwbCloudMessage& pending = it.value();
    if (pending.nextSendMs > nowMs) {
      ++it;
      continue;
    }
    if (pending.attempts >= kMaxAttempts) {
      appendUwbLog(QStringLiteral("[UWB_CLOUD] 云端未确认，已停止重发：%1 id=%2 attempts=%3")
        .arg(pending.kind, it.key())
        .arg(pending.attempts), true);
      it = pendingUwbCloudMessages_.erase(it);
      continue;
    }

    QJsonObject envelope = pending.envelope;
    QJsonObject payload = envelope.value(QStringLiteral("payload")).toObject();
    payload.insert(QStringLiteral("attempt"), pending.attempts + 1);
    payload.insert(QStringLiteral("sentAtMs"), static_cast<double>(nowMs));
    envelope.insert(QStringLiteral("payload"), payload);
    pending.envelope = envelope;

    writeSocketFrame(QStringLiteral("ui_to_cloud_gateway"), packFrame(envelope));
    ++pending.attempts;
    const qint64 retryMs = kBaseRetryMs * (pending.attempts <= 3 ? pending.attempts : 3);
    pending.nextSendMs = nowMs + retryMs;
    ++it;
  }
}

void AppWindow::feedUwbRangeToView(quint32 selfAddr, quint32 targetAddr, double distance,
                                   qint64 sourceTimestampMs, quint32 channel) {
#if HAS_EMBEDDED_UWB_VIEW
  if (!activeHammerLocalizationUuid_.isEmpty()) {
    quint32 hammerAddr = 0;
    if (parseUuidAddr24(activeHammerLocalizationUuid_, &hammerAddr)) {
      if (selfAddr == hammerAddr) activeHammerLocalizationRanges_.insert(targetAddr, distance);
      else if (targetAddr == hammerAddr) activeHammerLocalizationRanges_.insert(selfAddr, distance);
      if (uwbViewDebugEnabled_ && (selfAddr == hammerAddr || targetAddr == hammerAddr)) {
        appendUwbLog(QStringLiteral("[HAMMER_DEBUG] 回包 self=%1 target=%2 distance=%3")
          .arg(QString::number(selfAddr,16).toUpper()).arg(QString::number(targetAddr,16).toUpper()).arg(distance,0,'f',4), true);
      }
    }
  }
  if (sourceTimestampMs > 0) {
    const quint32 a = qMin(selfAddr, targetAddr);
    const quint32 b = qMax(selfAddr, targetAddr);
    const QString key = QStringLiteral("%1:%2:%3:%4")
      .arg(a)
      .arg(b)
      .arg(sourceTimestampMs)
      .arg(QString::number(distance, 'f', 6));
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (auto it = recentUwbViewFeedKeys_.begin(); it != recentUwbViewFeedKeys_.end(); ) {
      if (nowMs - it.value() > 5000) it = recentUwbViewFeedKeys_.erase(it);
      else ++it;
    }
    if (recentUwbViewFeedKeys_.contains(key)) return;
    recentUwbViewFeedKeys_.insert(key, nowMs);
  }

  sendUwbRangeToCloud(selfAddr, targetAddr, distance, sourceTimestampMs);

  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  const QString pairKey = uwbViewPairKey(selfAddr, targetAddr);
  const auto existingIt = uwbViewRangeQueueIndexByPair_.constFind(pairKey);
  if (existingIt != uwbViewRangeQueueIndexByPair_.constEnd()) {
    const int index = existingIt.value();
    if (index >= 0 && index < uwbViewRangeQueue_.size()) {
      auto& item = uwbViewRangeQueue_[index];
      item.selfAddr = selfAddr;
      item.targetAddr = targetAddr;
      item.distance = distance;
      item.sourceTimestampMs = sourceTimestampMs;
      item.queuedAtMs = nowMs;
      item.channel = channel;
      return;
    }
  }

  UwbViewRangeFeedItem item;
  item.selfAddr = selfAddr;
  item.targetAddr = targetAddr;
  item.distance = distance;
  item.sourceTimestampMs = sourceTimestampMs;
  item.queuedAtMs = nowMs;
  item.channel = channel;
  uwbViewRangeQueue_.push_back(item);
  uwbViewRangeQueueIndexByPair_.insert(pairKey, uwbViewRangeQueue_.size() - 1);
  ++uwbViewEnqueuedCount_;

  if (uwbViewRangeQueue_.size() > kMaxUwbViewRangeQueue) {
    const int dropCount = uwbViewRangeQueue_.size() - static_cast<int>(kMaxUwbViewRangeQueue);
    uwbViewRangeQueue_.remove(0, dropCount);
    uwbViewDroppedCount_ += static_cast<quint64>(dropCount);
    rebuildUwbViewRangeQueueIndex();
    if (nowMs - uwbViewLastOverloadLogMs_ > 3000) {
      uwbViewLastOverloadLogMs_ = nowMs;
      appendUwbLog(QStringLiteral("[UWB_VIEW] 测距推送过载，已丢弃旧数据 %1 条，当前队列 %2 条")
        .arg(uwbViewDroppedCount_)
        .arg(uwbViewRangeQueue_.size()), true);
    }
  }

  if (uwbViewRangeFlushTimer_ && !uwbViewRangeFlushTimer_->isActive()) {
    uwbViewRangeFlushTimer_->start();
  }
#else
  Q_UNUSED(selfAddr);
  Q_UNUSED(targetAddr);
  Q_UNUSED(distance);
  Q_UNUSED(sourceTimestampMs);
#endif
}

void AppWindow::rebuildUwbViewRangeQueueIndex() {
  uwbViewRangeQueueIndexByPair_.clear();
  for (int index = 0; index < uwbViewRangeQueue_.size(); ++index) {
    const auto& item = uwbViewRangeQueue_[index];
    uwbViewRangeQueueIndexByPair_.insert(uwbViewPairKey(item.selfAddr, item.targetAddr), index);
  }
}

void AppWindow::clearUwbViewRuntimeBuffers() {
  recentUwbViewFeedKeys_.clear();
  uwbViewRangeQueue_.clear();
  uwbViewRangeQueueIndexByPair_.clear();
  uwbCloudMeasureSessionId_ = QStringLiteral("%1-measure-%2")
    .arg(uwbCloudSessionId_.isEmpty() ? QStringLiteral("ui-uwb") : uwbCloudSessionId_)
    .arg(QDateTime::currentMSecsSinceEpoch());
  uwbCloudRangeSeq_ = 0;
}

void AppWindow::beginUwbViewRangeSession(const QString& reason) {
  // 测距轮次是解算数据的边界：移动设备后不能把新距离同上一轮的样本混合。
  recentUwbViewFeedKeys_.clear();
  uwbViewRangeQueue_.clear();
  uwbViewRangeQueueIndexByPair_.clear();
  uwbCloudMeasureSessionId_ = QStringLiteral("%1-measure-%2")
    .arg(uwbCloudSessionId_.isEmpty() ? QStringLiteral("ui-uwb") : uwbCloudSessionId_)
    .arg(QDateTime::currentMSecsSinceEpoch());
  uwbCloudRangeSeq_ = 0;
#if HAS_EMBEDDED_UWB_VIEW
  if (uwbView_) {
    // 当前发布的嵌入式库已保证 setStations 会清除解算器样本；复用该稳定 ABI
    // 而不引入新库符号。下一次 apply 会以同一份基站配置开启全新的本地解算轮次。
    uwbViewConfigApplied_ = false;
    if (!applyUwbViewConfig()) {
      appendUwbLog(QStringLiteral("[UWB_VIEW] 新测距轮次未能重置定位视图：基站配置不足"), true);
    }
  }
#endif
  appendUwbLog(QStringLiteral("[UWB_VIEW] 已开始新的测距轮次：%1（%2）")
    .arg(uwbCloudMeasureSessionId_, reason), true);
}

void AppWindow::flushUwbViewRangeQueue() {
#if HAS_EMBEDDED_UWB_VIEW
  if (uwbViewRangeQueue_.isEmpty()) return;

  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  if (!uwbView_) {
    if (uwbViewRangeQueue_.size() > 64) {
      const int dropCount = uwbViewRangeQueue_.size() - 64;
      uwbViewRangeQueue_.remove(0, dropCount);
      uwbViewDroppedCount_ += static_cast<quint64>(dropCount);
      rebuildUwbViewRangeQueueIndex();
    }
    if (nowMs - uwbViewLastOverloadLogMs_ > 5000) {
      uwbViewLastOverloadLogMs_ = nowMs;
      appendUwbLog(QStringLiteral("[UWB_VIEW] 内嵌 UWB 视图未加载，暂存最新测距 %1 条")
        .arg(uwbViewRangeQueue_.size()), true);
    }
    return;
  }

  if (!uwbViewConfigApplied_ && !applyUwbViewConfig()) {
    ++uwbViewBlockedByConfigCount_;
    if (uwbViewBlockedByConfigCount_ <= 5 || uwbViewBlockedByConfigCount_ % 50 == 0) {
      appendUwbLog(QStringLiteral("[UWB_VIEW] 基站配置不足/未生效，测距暂存在队列：blocked=%1 queued=%2")
        .arg(uwbViewBlockedByConfigCount_)
        .arg(uwbViewRangeQueue_.size()), true);
    }
    if (uwbViewRangeQueue_.size() > 64) {
      const int dropCount = uwbViewRangeQueue_.size() - 64;
      uwbViewRangeQueue_.remove(0, dropCount);
      uwbViewDroppedCount_ += static_cast<quint64>(dropCount);
      rebuildUwbViewRangeQueueIndex();
    }
    return;
  }

  int deliveredThisTick = 0;
  int solvedThisTick = 0;
  quint64 expiredThisTick = 0;
  while (!uwbViewRangeQueue_.isEmpty() && deliveredThisTick < kMaxUwbViewFeedsPerTick) {
    const UwbViewRangeFeedItem item = uwbViewRangeQueue_.takeFirst();
    if (nowMs - item.queuedAtMs > kMaxUwbViewQueuedAgeMs) {
      ++expiredThisTick;
      continue;
    }
    try {
      // The current UWB4 embed API accepts the calibrated distance only;
      // channel metadata remains available in the host queue/log path.
      uwbView_->feedRange(static_cast<uint32_t>(item.selfAddr),
                          static_cast<uint32_t>(item.targetAddr),
                          item.distance);
      ++deliveredThisTick;
      ++uwbViewDeliveredCount_;
    } catch (...) {
      ++uwbViewDroppedCount_;
      appendUwbLog(QStringLiteral("[UWB_VIEW] feedRange 异常，已跳过一条测距，避免 UI 卡死"), true);
    }
  }
  if (expiredThisTick > 0) {
    uwbViewDroppedCount_ += expiredThisTick;
  }
  rebuildUwbViewRangeQueueIndex();

  if (deliveredThisTick > 0 &&
      (uwbViewDeliveredCount_ <= 10 || solvedThisTick > 0 || uwbViewDeliveredCount_ % 100 == 0)) {
    const QString status = solvedThisTick > 0
      ? QStringLiteral("已触发出图/刷新")
      : QStringLiteral("已喂入，等待更多基站-从机测距");
    appendUwbLog(QStringLiteral("[UWB_VIEW] %1：本批=%2 累计喂入=%3 本批出图=%4 累计出图=%5 queued=%6 dropped=%7")
      .arg(status)
      .arg(deliveredThisTick)
      .arg(uwbViewDeliveredCount_)
      .arg(solvedThisTick)
      .arg(uwbViewSolvedCount_)
      .arg(uwbViewRangeQueue_.size())
      .arg(uwbViewDroppedCount_), true);
  }
#endif
}

void AppWindow::syncUwbHammerPointFromPositionCsv(bool quiet) {
#if HAS_EMBEDDED_UWB_VIEW
  // A freshly ranged hammer point is authoritative for this session; the
  // legacy SRC value from the imported CSV is only an initial fallback.
  if (hasDynamicHammerPoint_) return;
  if (!uwbView_ || !xyPositionPageData_.hasSrc) return;
  try {
    uwbView_->setHammerPoint(uwb::Vec3(xyPositionPageData_.srcCoord.x(),
                                       xyPositionPageData_.srcCoord.y(),
                                       0.0));
  } catch (...) {
    appendUwbLog(QStringLiteral("[UWB_VIEW] SRC/锤击点同步异常，已跳过本次同步"), true);
    return;
  }
  if (!quiet) {
    appendUwbLog(QStringLiteral("[UWB_VIEW] 已同步 SRC/锤击点坐标：x=%1 y=%2")
      .arg(QString::number(xyPositionPageData_.srcCoord.x(), 'f', 3))
      .arg(QString::number(xyPositionPageData_.srcCoord.y(), 'f', 3)), true);
  }
#else
  Q_UNUSED(quiet);
#endif
}

void AppWindow::locateUwbHammerPoint(const QString& rawUuid) {
#if HAS_EMBEDDED_UWB_VIEW
  if (!uwbView_) return;
  const QString uuid = normalizeUuid6(rawUuid);
  quint32 hammerAddr = 0;
  if (uuid.size() != 6 || !parseUuidAddr24(uuid, &hammerAddr)) {
    showSafeWarning(this, QStringLiteral("锤击点定位"), QStringLiteral("请选择有效的 6 位 UUID。")); return;
  }
  const QVector<UwbDeviceEntry> online = collectUwbDevices();
  int hammerIndex = -1;
  for (int i = 0; i < online.size(); ++i) if (normalizeUuid6(online[i].uuid6) == uuid) { hammerIndex = i; break; }
  const QVector<UwbBaseStationConfig> bases = effectiveKnownBaseStations();
  QVector<int> baseIndices; QVector<QPointF> basePoints;
  for (const auto& base : bases) {
    const QString baseUuid = normalizeUuid6(base.uuid6);
    if (baseUuid == uuid) { showSafeWarning(this, QStringLiteral("锤击点定位"), QStringLiteral("锤击点不能是基站。")); return; }
    for (int i = 0; i < online.size(); ++i) if (normalizeUuid6(online[i].uuid6) == baseUuid) { baseIndices << i; basePoints << QPointF(base.x, base.y); break; }
  }
  if (hammerIndex < 0 || baseIndices.size() < 3) {
    showSafeWarning(this, QStringLiteral("锤击点定位"), QStringLiteral("锤击点须在线，且至少需要 3 个在线且已配置坐标的基站。")); return;
  }
  activeHammerLocalizationUuid_ = uuid;
  activeHammerLocalizationRanges_.clear();
  appendUwbLog(QStringLiteral("[HAMMER_LOCATE] 开始真实测距：锤击点 %1 -> %2 个基站").arg(uuid).arg(baseIndices.size()), true);
  const QVector<AutoUwbScheduleItem> schedule = buildAnchoredAutoUwbSchedule(hammerIndex, baseIndices, {}, 1);
  UwbAutoRunReport report;
  runAutoUwbRanging(online, 4, false, false, false, schedule,
                     QStringLiteral("锤击点定位：%1").arg(uuid), 4, &report);
  QVector<QPointF> p; QVector<double> d;
  for (int i = 0; i < bases.size(); ++i) {
    quint32 addr = 0; if (!parseUuidAddr24(normalizeUuid6(bases[i].uuid6), &addr)) continue;
    if (activeHammerLocalizationRanges_.contains(addr)) { p << QPointF(bases[i].x, bases[i].y); d << activeHammerLocalizationRanges_.value(addr); }
  }
  activeHammerLocalizationUuid_.clear();
  if (p.size() < 3) { showSafeWarning(this, QStringLiteral("锤击点定位"), QStringLiteral("未收到至少 3 个基站的有效测距反馈，未更新锤击点。")); return; }
  // Linearized 2-D multilateration, using the first fixed base as reference.
  double saa=0, sab=0, sbb=0, sac=0, sbc=0;
  for (int i = 1; i < p.size(); ++i) {
    const double a = 2.0 * (p[i].x() - p[0].x()), b = 2.0 * (p[i].y() - p[0].y());
    const double c = p[i].x()*p[i].x()+p[i].y()*p[i].y()-d[i]*d[i] - (p[0].x()*p[0].x()+p[0].y()*p[0].y()-d[0]*d[0]);
    saa += a*a; sab += a*b; sbb += b*b; sac += a*c; sbc += b*c;
  }
  const double det = saa*sbb-sab*sab;
  if (std::abs(det) < 1e-9) { showSafeWarning(this, QStringLiteral("锤击点定位"), QStringLiteral("基站几何分布无法定位，未更新锤击点。")); return; }
  const double x=(sbb*sac-sab*sbc)/det, y=(saa*sbc-sab*sac)/det;
  uwbView_->setHammerPointForUuid(uuid.toStdString(), uwb::Vec3(x,y,0));
  hasDynamicHammerPoint_ = true;
  const QString path = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("hammer_position_%1_%2.csv").arg(QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss"), uuid));
  QSaveFile file(path); if (file.open(QIODevice::WriteOnly|QIODevice::Text)) { QTextStream out(&file); out << "source,X,Y,dis,uuid\n" << "src," << QString::number(x,'f',6) << ',' << QString::number(y,'f',6) << ",," << uuid << '\n'; for (int i=0;i<p.size();++i) out << "base," << QString::number(p[i].x(),'f',6) << ',' << QString::number(p[i].y(),'f',6) << ',' << QString::number(std::hypot(p[i].x()-x,p[i].y()-y),'f',6) << ",\n"; file.commit(); }
  appendUwbLog(QStringLiteral("[HAMMER_LOCATE] 定位完成 %1: X=%2 Y=%3，已写入 %4").arg(uuid).arg(x,0,'f',3).arg(y,0,'f',3).arg(path), true);
#else
  Q_UNUSED(rawUuid);
#endif
}

void AppWindow::syncUwbViewOnlineDevices() {
#if HAS_EMBEDDED_UWB_VIEW
  if (!uwbView_) return;
  std::vector<std::string> uuidList;
  const QVector<UwbDeviceEntry> devices = collectUwbDevices();
  uuidList.reserve(static_cast<size_t>(devices.size()));
  for (const UwbDeviceEntry& device : devices) {
    const QString uuid6 = device.uuid6.trimmed();
    if (uuid6.size() == 6) uuidList.push_back(uuid6.toStdString());
  }
  try {
    uwbView_->setOnlineDeviceUuids(uuidList);
  } catch (...) {
    appendUwbLog(QStringLiteral("[UWB_VIEW] 在线设备列表同步异常，已等待下次刷新"), true);
  }
#endif
}

void AppWindow::feedUwbCoordinatesToView(const QJsonObject& payload) {
#if HAS_EMBEDDED_UWB_VIEW
  archiveUwbCoordinateSnapshot(payload, QStringLiteral("cloud"));
  if (!uwbView_) return;

  uwb::SolveResult coords;
  const QJsonArray stationsArray = payload.value(QStringLiteral("stations")).toArray();
  if (stationsArray.size() > 256) {
    appendUwbLog(QStringLiteral("[UWB_VIEW] 坐标快照站点数量异常：%1，已跳过").arg(stationsArray.size()), true);
    return;
  }
  coords.stations.reserve(static_cast<size_t>(stationsArray.size()));
  for (const QJsonValue& value : stationsArray) {
    const QJsonObject station = value.toObject();
    coords.stations.emplace_back(station.value(QStringLiteral("x")).toDouble(),
                                 station.value(QStringLiteral("y")).toDouble(),
                                 station.value(QStringLiteral("z")).toDouble());
  }

  const QJsonArray tagsArray = payload.value(QStringLiteral("tags")).toArray();
  if (tagsArray.size() > 512) {
    appendUwbLog(QStringLiteral("[UWB_VIEW] 坐标快照标签数量异常：%1，已跳过").arg(tagsArray.size()), true);
    return;
  }
  coords.tags.reserve(static_cast<size_t>(tagsArray.size()));
  coords.tagAddrs.reserve(static_cast<size_t>(tagsArray.size()));
  coords.tagErrors.reserve(static_cast<size_t>(tagsArray.size()));
  coords.tagConnectionCounts.reserve(static_cast<size_t>(tagsArray.size()));
  for (const QJsonValue& value : tagsArray) {
    const QJsonObject tag = value.toObject();
    const quint32 tagAddr = static_cast<quint32>(tag.value(QStringLiteral("addr")).toDouble());
    if (tagAddr != 0) {
      const QString uuid6 = normalizeUuid6(
        QString::number(static_cast<qulonglong>(tagAddr), 16).rightJustified(6, QLatin1Char('0')));
      if (uuid6.size() == 6) {
        latestUwbTagCoordinatesByUuid_.insert(
          uuid6,
          QPointF(tag.value(QStringLiteral("x")).toDouble(),
                  tag.value(QStringLiteral("y")).toDouble()));
      }
    }
    coords.tags.emplace_back(tag.value(QStringLiteral("x")).toDouble(),
                             tag.value(QStringLiteral("y")).toDouble(),
                             tag.value(QStringLiteral("z")).toDouble());
    coords.tagAddrs.push_back(static_cast<uint32_t>(tag.value(QStringLiteral("addr")).toDouble()));
    coords.tagErrors.push_back(tag.value(QStringLiteral("err")).toDouble());
    coords.tagConnectionCounts.push_back(tag.value(QStringLiteral("conn")).toInt());
  }

  const QJsonObject meta = payload.value(QStringLiteral("meta")).toObject();
  coords.autoGroupingEnabled = meta.value(QStringLiteral("autoGrouping")).toBool(false);
  coords.wallSlaveCount = meta.value(QStringLiteral("wallSlaveCount")).toInt(0);
  coords.archSlaveCount = meta.value(QStringLiteral("archSlaveCount")).toInt(0);

  // 云端解算同时回传每台设备的测距参与度，供 UwbView 的“测距检查”窗口查看。
  const QJsonObject rangeCheck = meta.value(QStringLiteral("rangeCheck")).toObject();
  if (!rangeCheck.isEmpty()) {
    coords.rangeReport.stationCount = rangeCheck.value(QStringLiteral("stationCount")).toInt();
    coords.rangeReport.minimumTagCount = rangeCheck.value(QStringLiteral("minimumTagCount")).toInt(2);
    coords.rangeReport.requiredAnchorRangeCount = rangeCheck.value(QStringLiteral("requiredAnchorRangeCount")).toInt();
    coords.rangeReport.observedTagCount = rangeCheck.value(QStringLiteral("observedTagCount")).toInt();
    coords.rangeReport.eligibleTagCount = rangeCheck.value(QStringLiteral("eligibleTagCount")).toInt();
    coords.rangeReport.minimumTagCountSatisfied = rangeCheck.value(QStringLiteral("minimumTagCountSatisfied")).toBool(false);
    coords.rangeReport.summary = rangeCheck.value(QStringLiteral("summary")).toString().toStdString();
    for (const QJsonValue& value : rangeCheck.value(QStringLiteral("devices")).toArray()) {
      const QJsonObject item = value.toObject();
      uwb::RangeParticipation device;
      device.addr = static_cast<uint32_t>(item.value(QStringLiteral("addr")).toDouble());
      device.effectiveRangeCount = item.value(QStringLiteral("effectiveRangeCount")).toInt();
      device.effectiveAnchorRangeCount = item.value(QStringLiteral("effectiveAnchorRangeCount")).toInt();
      device.solveRangeCount = item.value(QStringLiteral("solveRangeCount")).toInt();
      device.solveAnchorRangeCount = item.value(QStringLiteral("solveAnchorRangeCount")).toInt();
      device.requiredAnchorRangeCount = item.value(QStringLiteral("requiredAnchorRangeCount")).toInt();
      device.meetsRequirement = item.value(QStringLiteral("meetsRequirement")).toBool(false);
      device.includedInSolve = item.value(QStringLiteral("includedInSolve")).toBool(false);
      coords.rangeReport.devices.push_back(device);
    }
  }

  try {
    uwbView_->feedCoordinates(coords);
  } catch (...) {
    appendUwbLog(QStringLiteral("[UWB_VIEW] 坐标快照喂入异常，已跳过本次快照"), true);
  }
#else
  archiveUwbCoordinateSnapshot(payload, QStringLiteral("cloud"));
#endif
}

namespace {

QString uwbResearchRootPath() {
  const QString root = SessionArchive::instance()
      ? SessionArchive::instance()->dataDirectory(QStringLiteral("UWB结果"))
      : QDir::current().filePath(QStringLiteral("data/uwb_research"));
  QDir().mkpath(QDir(root).filePath(QStringLiteral("01_raw_data")));
  QDir().mkpath(QDir(root).filePath(QStringLiteral("02_processing_code")));
  QDir().mkpath(QDir(root).filePath(QStringLiteral("03_processed_data")));
  QDir().mkpath(QDir(root).filePath(QStringLiteral("04_figures")));

  const QString readmePath = QDir(root).filePath(QStringLiteral("README.md"));
  if (!QFile::exists(readmePath)) {
    QFile readme(readmePath);
    if (readme.open(QIODevice::WriteOnly | QIODevice::Text)) {
      QTextStream out(&readme);
      out.setEncoding(QStringConverter::Utf8);
      out << "# UWB定位实验数据归档\n\n"
             "目录按学生工作清单划分：\n"
             "- `01_raw_data/`：原始测距观测，不只保存平均值\n"
             "- `02_processing_code/`：处理脚本和参数记录\n"
             "- `03_processed_data/`：坐标、误差和统计结果\n"
             "- `04_figures/`：定位图和误差图\n\n"
             "UI 会自动写入原始测距 CSV、云端坐标快照 JSON/CSV；每次实验仍应补充实验日期、真实距离、设备数量、PCB 版本和配置。\n";
      readme.close();
    }
  }
  return root;
}

QString uwbCsvField(const QString& value) {
  QString escaped = value;
  escaped.replace(QChar::fromLatin1('"'), QStringLiteral("\"\""));
  return QStringLiteral("\"%1\"").arg(escaped);
}

}

void AppWindow::archiveUwbRawRange(quint32 selfAddr,
                                   quint32 targetAddr,
                                   double rawDistance,
                                   double finalDistance,
                                   int measureChannel,
                                   qint64 sourceTimestampMs,
                                   const QString& sourceMode,
                                   const QString& sourceIp) {
  const QString root = workRoot();
  const QString filePath = QDir(root).filePath(QStringLiteral("01_raw_data/uwb_ranges.csv"));
  const QString header = QStringLiteral(
    "record_type,timestamp_utc,source_mode,source_ip,self_addr,target_addr,"
    "raw_distance_m,calibration_offset_m,final_distance_m,reference_distance_m,"
    "channel,source_timestamp_ms,calibration_group,uuid6\n");
  QFile file(filePath);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) return;

  QTextStream out(&file);
  out.setEncoding(QStringConverter::Utf8);
  if (file.size() == 0) {
    out << header;
  }
  const QString now = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
  const double offset = finalDistance - rawDistance;
  out << QStringLiteral("measurement,")
      << uwbCsvField(now) << ','
      << uwbCsvField(sourceMode) << ','
      << uwbCsvField(sourceIp) << ','
      << QString::number(selfAddr) << ','
      << QString::number(targetAddr) << ','
      << QString::number(rawDistance, 'f', 9) << ','
      << QString::number(offset, 'f', 9) << ','
      << QString::number(finalDistance, 'f', 9) << ','
      << ','
      << QString::number(measureChannel) << ','
      << QString::number(sourceTimestampMs) << ",,\n";
}

void AppWindow::loadCalibrationArchiveMeasurements() {
  const QString filePath = QDir(workRoot()).filePath(
    QStringLiteral("01_raw_data/uwb_calibration_full_table.csv"));
  QFile file(filePath);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return;

  QTextStream in(&file);
  in.setEncoding(QStringConverter::Utf8);
  if (in.atEnd()) return;
  const QStringList header = in.readLine().split(QLatin1Char(','));
  const int blockCount = (header.size() + 1) / 10;
  if (blockCount <= 0) return;

  while (!in.atEnd()) {
    const QStringList fields = in.readLine().split(QLatin1Char(','));
    for (int block = 0; block < blockCount; ++block) {
      const int base = block * 10;
      if (base + 4 >= fields.size()) continue;
      const QString group = fields[base].trimmed();
      const QString uuid = fields[base + 1].trimmed();
      bool measuredOk = false;
      bool trueOk = false;
      const double measured = fields[base + 2].trimmed().toDouble(&measuredOk);
      const double trueDistance = fields[base + 3].trimmed().toDouble(&trueOk);
      if (group.isEmpty() || uuid.isEmpty() || !measuredOk || !trueOk) continue;
      QString cleanUuid = uuid;
      if (cleanUuid.startsWith(QLatin1Char('"')) && cleanUuid.endsWith(QLatin1Char('"'))) {
        cleanUuid = cleanUuid.mid(1, cleanUuid.size() - 2).replace(QStringLiteral("\"\""), QStringLiteral("\""));
      }
      const double offset = measured - trueDistance;
      calibrationArchiveMeasurements_[qRound(trueDistance)].push_back({
        normalizeUuid6(cleanUuid), measured, trueDistance, offset
      });
    }
  }
}

void AppWindow::archiveCalibrationMeasurement(int testGroup,
                                              const QString& uuid6,
                                              double measuredDistanceMeters,
                                              double trueDistanceMeters) {
  const QString root = workRoot();
  const QString filePath = QDir(root).filePath(QStringLiteral("01_raw_data/uwb_calibration_full_table.csv"));
  const QString rangeFilePath = QDir(root).filePath(QStringLiteral("01_raw_data/uwb_ranges.csv"));
  QFile file(filePath);
  const double offsetMeters = measuredDistanceMeters - trueDistanceMeters;
  const int trueDistance = qRound(trueDistanceMeters);
  calibrationArchiveMeasurements_[trueDistance].push_back({
    normalizeUuid6(uuid6), measuredDistanceMeters, trueDistanceMeters, offsetMeters
  });

  QList<int> distances = calibrationArchiveMeasurements_.keys();
  std::sort(distances.begin(), distances.end());
  if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) return;

  QTextStream out(&file);
  out.setEncoding(QStringConverter::Utf8);
  QStringList header;
  for (int index = 0; index < distances.size(); ++index) {
    header << QString::fromUtf8("测试组数")
           << QString::fromUtf8("UUID")
           << QString::fromUtf8("测量距离(m)")
           << QString::fromUtf8("真实距离(m)")
           << QString::fromUtf8("误差offset(m)")
           << QString::fromUtf8("mean error(m)")
           << QString::fromUtf8("mean absolute error(m)")
           << QString::fromUtf8("standard deviation(m)")
           << QString::fromUtf8("maximum absolute error(m)");
    if (index + 1 < distances.size()) header << QString();
  }
  out << header.join(QLatin1Char(',')) << '\n';

  int rowCount = 0;
  for (int distance : distances) {
    const auto& measurements = calibrationArchiveMeasurements_.value(distance);
    // 每个距离的最后一行放该距离自己的统计结果。
    rowCount = std::max(rowCount, static_cast<int>(measurements.size()) + 1);
  }

  for (int rowIndex = 0; rowIndex < rowCount; ++rowIndex) {
    QStringList row;
    for (int index = 0; index < distances.size(); ++index) {
      const auto& measurements = calibrationArchiveMeasurements_.value(distances[index]);
      if (rowIndex < measurements.size()) {
        const auto& measurement = measurements[rowIndex];
        row << QString::number(rowIndex + 1)
            << uwbCsvField(measurement.uuid6)
            << QString::number(measurement.measuredDistanceMeters, 'f', 6)
            << QString::number(measurement.trueDistanceMeters, 'f', 6)
            << QString::number(measurement.offsetMeters, 'f', 6)
            << QString() << QString() << QString() << QString();
      } else if (rowIndex == measurements.size()) {
        QVector<double> errors;
        for (const auto& measurement : measurements) errors.push_back(measurement.offsetMeters);
        double sumError = 0.0;
        double sumAbsoluteError = 0.0;
        double maximumAbsoluteError = 0.0;
        for (double error : errors) {
          sumError += error;
          sumAbsoluteError += std::abs(error);
          maximumAbsoluteError = std::max(maximumAbsoluteError, std::abs(error));
        }
        const double meanError = errors.isEmpty() ? 0.0 : sumError / errors.size();
        const double meanAbsoluteError = errors.isEmpty() ? 0.0 : sumAbsoluteError / errors.size();
        double sumSquaredDeviation = 0.0;
        for (double error : errors) {
          const double delta = error - meanError;
          sumSquaredDeviation += delta * delta;
        }
        const double standardDeviation = errors.isEmpty()
          ? 0.0 : std::sqrt(sumSquaredDeviation / errors.size());
        row << QString() << QString() << QString() << QString() << QString()
            << QString::number(meanError, 'f', 6)
            << QString::number(meanAbsoluteError, 'f', 6)
            << QString::number(standardDeviation, 'f', 6)
            << QString::number(maximumAbsoluteError, 'f', 6);
      } else {
        row << QString() << QString() << QString() << QString() << QString()
            << QString() << QString() << QString() << QString();
      }
      if (index + 1 < distances.size()) row << QString();
    }
  out << row.join(QLatin1Char(',')) << '\n';
  }

  // 同时把本次标定原始数据放进统一测距归档，并置于普通测距记录之前，便于验算。
  const QString rangeHeader = QStringLiteral(
    "record_type,timestamp_utc,source_mode,source_ip,self_addr,target_addr,"
    "raw_distance_m,calibration_offset_m,final_distance_m,reference_distance_m,"
    "channel,source_timestamp_ms,calibration_group,uuid6\n");
  QFile rangeFile(rangeFilePath);
  QByteArray existing;
  if (rangeFile.open(QIODevice::ReadOnly)) {
    existing = rangeFile.readAll();
    rangeFile.close();
  }
  QByteArray body = existing;
  const QByteArray oldHeader = QByteArray("timestamp_utc,source_mode,source_ip,self_addr,target_addr,distance_m,channel,source_timestamp_ms\n");
  if (body.startsWith(oldHeader)) {
    // 旧版 8 列数据保留，并迁移为 measurement/raw=final、offset=0。
    const QByteArray oldBody = body.mid(oldHeader.size());
    QByteArray migrated;
    const QList<QByteArray> lines = oldBody.split('\n');
    for (const QByteArray& line : lines) {
      if (line.trimmed().isEmpty()) continue;
      const QList<QByteArray> fields = line.split(',');
      if (fields.size() < 8) continue;
      migrated += "measurement," + fields[0] + ',' + fields[1] + ',' + fields[2] + ','
        + fields[3] + ',' + fields[4] + ',' + fields[5] + ",0," + fields[5] + ",,"
        + fields[6] + ',' + fields[7] + ",,\n";
    }
    body = migrated;
  } else if (body.startsWith(rangeHeader.toUtf8())) {
    body = body.mid(rangeHeader.toUtf8().size());
  } else if (!body.isEmpty()) {
    body.clear();
  }
  const QStringList calibrationFields{
    QStringLiteral("calibration"),
    QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs),
    QStringLiteral("calibration"), QString(), QString(), QString(),
    QString::number(measuredDistanceMeters, 'f', 9),
    QString::number(trueDistanceMeters - measuredDistanceMeters, 'f', 9),
    QString(), QString::number(trueDistanceMeters, 'f', 9),
    QString(), QString(), QString::number(testGroup), normalizeUuid6(uuid6)
  };
  const QString calibrationRow = calibrationFields.join(QLatin1Char(',')) + QLatin1Char('\n');
  if (rangeFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
    rangeFile.write(rangeHeader.toUtf8());
    rangeFile.write(calibrationRow.toUtf8());
    rangeFile.write(body);
    rangeFile.close();
  }
}

void AppWindow::archiveUwbCoordinateSnapshot(const QJsonObject& payload, const QString& sourceMode) {
  const QString root = workRoot();
  const QString timestamp = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz"));
  const QString snapshotId = timestamp;

  QHash<QString, QPointF> truthByUuid;
  for (const PositionXyEntry& entry : xyPositionPageData_.entries) {
    const QString key = normalizeUuid6(entry.uuid6);
    if (!key.isEmpty()) truthByUuid.insert(key, QPointF(entry.x, entry.y));
  }

  struct RecoveredPoint {
    QString addr;
    QPointF recovered;
    QPointF truth;
    bool hasTruth = false;
    double error = 0.0;
  };
  QVector<RecoveredPoint> recoveredPoints;
  QVector<double> errors;

  QFile jsonFile(QDir(root).filePath(QStringLiteral("03_processed_data/coordinates_%1.json").arg(timestamp)));
  if (jsonFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
    jsonFile.write(QJsonDocument(payload).toJson(QJsonDocument::Indented));
    jsonFile.close();
  }

  const QString csvPath = QDir(root).filePath(QStringLiteral("03_processed_data/uwb_coordinates.csv"));
  const bool needsHeader = !QFileInfo::exists(csvPath) || QFileInfo(csvPath).size() == 0;
  QFile csv(csvPath);
  if (csv.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
    QTextStream out(&csv);
    out.setEncoding(QStringConverter::Utf8);
    if (needsHeader) out << "snapshot_id,source_mode,kind,addr,x_m,y_m,z_m,truth_x_m,truth_y_m,error_m,connection_count\n";

    const QJsonArray stations = payload.value(QStringLiteral("stations")).toArray();
    for (const QJsonValue& value : stations) {
      const QJsonObject station = value.toObject();
      out << uwbCsvField(snapshotId) << ',' << uwbCsvField(sourceMode) << ",station,,"
          << QString::number(station.value(QStringLiteral("x")).toDouble(), 'f', 9) << ','
          << QString::number(station.value(QStringLiteral("y")).toDouble(), 'f', 9) << ','
          << QString::number(station.value(QStringLiteral("z")).toDouble(), 'f', 9) << ",,,\n";
    }
    const QJsonArray tags = payload.value(QStringLiteral("tags")).toArray();
    for (const QJsonValue& value : tags) {
      const QJsonObject tag = value.toObject();
      const quint32 addrValue = static_cast<quint32>(tag.value(QStringLiteral("addr")).toDouble());
      const QString addr = QString::number(addrValue, 16).rightJustified(6, QLatin1Char('0')).toUpper();
      const QPointF recovered(tag.value(QStringLiteral("x")).toDouble(), tag.value(QStringLiteral("y")).toDouble());
      const auto truthIt = truthByUuid.constFind(normalizeUuid6(addr));
      const bool hasTruth = truthIt != truthByUuid.constEnd();
      const QPointF truth = hasTruth ? truthIt.value() : QPointF();
      const double error = hasTruth ? std::hypot(recovered.x() - truth.x(), recovered.y() - truth.y()) : -1.0;
      recoveredPoints.push_back(RecoveredPoint{addr, recovered, truth, hasTruth, error});
      if (hasTruth) errors.push_back(error);
      out << uwbCsvField(snapshotId) << ',' << uwbCsvField(sourceMode) << ",tag,"
          << uwbCsvField(addr) << ','
          << QString::number(recovered.x(), 'f', 9) << ','
          << QString::number(recovered.y(), 'f', 9) << ','
          << QString::number(tag.value(QStringLiteral("z")).toDouble(), 'f', 9) << ','
          << (hasTruth ? QString::number(truth.x(), 'f', 9) : QString()) << ','
          << (hasTruth ? QString::number(truth.y(), 'f', 9) : QString()) << ','
          << (hasTruth ? QString::number(error, 'f', 9) : QString()) << ','
          << QString::number(tag.value(QStringLiteral("conn")).toInt()) << '\n';
    }
    csv.close();
  }

  const auto percentile = [&errors](double fraction) {
    if (errors.isEmpty()) return 0.0;
    QVector<double> sorted = errors;
    std::sort(sorted.begin(), sorted.end());
    const int index = qBound(0, static_cast<int>(std::ceil(fraction * sorted.size())) - 1, sorted.size() - 1);
    return sorted.at(index);
  };
  double sumSquared = 0.0;
  double maximum = 0.0;
  for (double error : errors) {
    sumSquared += error * error;
    maximum = std::max(maximum, error);
  }
  const double rmse = errors.isEmpty() ? 0.0 : std::sqrt(sumSquared / errors.size());
  const double medianError = percentile(0.50);
  const double p95Error = percentile(0.95);
  const QString metricsPath = QDir(root).filePath(QStringLiteral("03_processed_data/uwb_coordinate_metrics.csv"));
  const bool metricsHeader = !QFileInfo::exists(metricsPath) || QFileInfo(metricsPath).size() == 0;
  QFile metrics(metricsPath);
  if (metrics.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
    QTextStream out(&metrics);
    out.setEncoding(QStringConverter::Utf8);
    if (metricsHeader) out << "snapshot_id,matched_nodes,rmse_m,median_error_m,p95_error_m,max_error_m\n";
    out << uwbCsvField(snapshotId) << ',' << errors.size() << ','
        << QString::number(rmse, 'f', 9) << ','
        << QString::number(medianError, 'f', 9) << ','
        << QString::number(p95Error, 'f', 9) << ','
        << QString::number(maximum, 'f', 9) << '\n';
    metrics.close();
  }

  if (uwbView_ && QDateTime::currentMSecsSinceEpoch() - lastUwbResearchFigureSaveMs_ >= 5000) {
    lastUwbResearchFigureSaveMs_ = QDateTime::currentMSecsSinceEpoch();
    const QString figurePath = QDir(root).filePath(QStringLiteral("04_figures/uwb_coordinate_reconstruction_latest.png"));
    const QString viewPath = QDir(root).filePath(QStringLiteral("04_figures/uwb_view_latest.png"));
    QTimer::singleShot(0, this, [this, figurePath, viewPath, recoveredPoints, errors, rmse, medianError, p95Error, maximum]() {
      if (uwbView_) uwbView_->grab().save(viewPath);
      if (recoveredPoints.isEmpty()) return;

      double minX = std::numeric_limits<double>::max();
      double maxX = std::numeric_limits<double>::lowest();
      double minY = std::numeric_limits<double>::max();
      double maxY = std::numeric_limits<double>::lowest();
      for (const auto& point : recoveredPoints) {
        minX = std::min(minX, point.recovered.x()); maxX = std::max(maxX, point.recovered.x());
        minY = std::min(minY, point.recovered.y()); maxY = std::max(maxY, point.recovered.y());
        if (point.hasTruth) {
          minX = std::min(minX, point.truth.x()); maxX = std::max(maxX, point.truth.x());
          minY = std::min(minY, point.truth.y()); maxY = std::max(maxY, point.truth.y());
        }
      }
      const double dx = std::max(1.0, maxX - minX);
      const double dy = std::max(1.0, maxY - minY);
      const QRectF canvas(90.0, 70.0, 1040.0, 650.0);
      const auto mapPoint = [&](const QPointF& point) {
        return QPointF(canvas.left() + (point.x() - minX) / dx * canvas.width(),
                       canvas.bottom() - (point.y() - minY) / dy * canvas.height());
      };

      QImage image(QSize(1240, 820), QImage::Format_ARGB32);
      image.fill(Qt::white);
      QPainter painter(&image);
      painter.setRenderHint(QPainter::Antialiasing, true);
      painter.setPen(QPen(QColor(70, 80, 90), 1));
      painter.drawRect(canvas);
      painter.drawText(QPointF(92, 35), QStringLiteral("UWB 20节点坐标恢复：空心=真实位置，实心=UWB恢复位置"));
      painter.drawText(QPointF(92, 55), QStringLiteral("匹配节点=%1  RMSE=%2 m  median=%3 m  95%%=%4 m  max=%5 m")
        .arg(errors.size()).arg(rmse, 0, 'f', 4).arg(medianError, 0, 'f', 4)
        .arg(p95Error, 0, 'f', 4).arg(maximum, 0, 'f', 4));
      for (const auto& point : recoveredPoints) {
        const QPointF recoveredPixel = mapPoint(point.recovered);
        if (point.hasTruth) {
          const QPointF truthPixel = mapPoint(point.truth);
          painter.setPen(QPen(QColor(40, 90, 180), 1));
          painter.drawLine(truthPixel, recoveredPixel);
          painter.setBrush(Qt::NoBrush);
          painter.drawEllipse(truthPixel, 6, 6);
        }
        painter.setPen(QPen(QColor(210, 70, 60), 1));
        painter.setBrush(QColor(210, 70, 60));
        painter.drawEllipse(recoveredPixel, 5, 5);
        painter.drawText(recoveredPixel + QPointF(7, -7), point.addr);
      }
      painter.setPen(QPen(QColor(50, 50, 50), 1));
      painter.drawText(QPointF(560, 785), QStringLiteral("X (m)"));
      painter.save();
      painter.translate(25, 430);
      painter.rotate(-90);
      painter.drawText(QPointF(0, 0), QStringLiteral("Y (m)"));
      painter.restore();
      painter.end();
      image.save(figurePath);
    });
  }
}

void AppWindow::initializeSystemFilePlotHostPage()
{
  if (systemFilePlotHostPage_ || !ui_.tabWidget || !ui_.tab) {
    return;
  }
  const int systemTabIndex = ui_.tabWidget->indexOf(ui_.tab);
  if (systemTabIndex < 0) return;

  systemFilePlotHostPage_ = new SystemFilePlotHostPage(ui_.tabWidget);
  ui_.tabWidget->insertTab(systemTabIndex, systemFilePlotHostPage_, QStringLiteral("系统文件"));
  // The old generated page is only a placeholder in the main UI. Remove it
  // after replacing the tab so no duplicate system-file controls remain.
  ui_.tabWidget->removeTab(systemTabIndex + 1);
  QWidget* legacySystemPage = ui_.tab;
  ui_.tab = nullptr;
  if (legacySystemPage) legacySystemPage->deleteLater();
  ui_.tabWidget->setCurrentWidget(systemFilePlotHostPage_);
}

QWidget* AppWindow::createUwbIsolatedProcessPage(const QString& exePath) {
  auto* page = new QWidget(ui_.tabWidget);
  auto* layout = new QVBoxLayout(page);
  layout->setContentsMargins(28, 28, 28, 28);
  layout->setSpacing(14);

  auto* title = new QLabel(QStringLiteral("UWB画图"), page);
  QFont titleFont = title->font();
  titleFont.setPointSize(18);
  titleFont.setBold(true);
  title->setFont(titleFont);

  auto* detail = new QLabel(QStringLiteral("UWB画图软件将以独立子进程运行。UWB 窗口异常退出时，主控制台仍可继续操作。"), page);
  detail->setWordWrap(true);

  auto* pathLabel = new QLabel(QStringLiteral("程序路径：%1").arg(exePath), page);
  pathLabel->setWordWrap(true);
  pathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);

  auto* status = new QLabel(QStringLiteral("状态：准备启动"), page);
  status->setObjectName(QStringLiteral("uwbProcessStatus"));

  auto* buttons = new QHBoxLayout();
  auto* startButton = new QPushButton(QStringLiteral("启动 UWB"), page);
  auto* restartButton = new QPushButton(QStringLiteral("重启 UWB"), page);
  auto* stopButton = new QPushButton(QStringLiteral("停止 UWB"), page);
  buttons->addWidget(startButton);
  buttons->addWidget(restartButton);
  buttons->addWidget(stopButton);
  buttons->addStretch(1);

  layout->addWidget(title);
  layout->addWidget(detail);
  layout->addWidget(pathLabel);
  layout->addWidget(status);
  layout->addLayout(buttons);
  layout->addStretch(1);

  QPointer<QLabel> statusGuard(status);
  auto startProcess = [this, exePath, statusGuard]() {
    if (uwbProcess_ && uwbProcess_->state() != QProcess::NotRunning) {
      if (statusGuard) statusGuard->setText(QStringLiteral("状态：UWB 已在运行"));
      return;
    }
    if (!uwbProcess_) {
      uwbProcess_ = new QProcess(this);
      connect(uwbProcess_, &QProcess::errorOccurred, this, [this, statusGuard](QProcess::ProcessError error) {
        Q_UNUSED(error);
        if (statusGuard) statusGuard->setText(QStringLiteral("状态：启动失败或运行异常"));
        appendLog(QStringLiteral("[UWB_PROCESS] 运行异常: %1").arg(uwbProcess_ ? uwbProcess_->errorString() : QString()));
      });
      connect(uwbProcess_, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
              this, [this, statusGuard](int exitCode, QProcess::ExitStatus exitStatus) {
        const QString stateText = exitStatus == QProcess::CrashExit
          ? QStringLiteral("状态：UWB 子进程异常退出，主控制台仍在运行")
          : QStringLiteral("状态：UWB 已退出，退出码 %1").arg(exitCode);
        if (statusGuard) statusGuard->setText(stateText);
        appendLog(QStringLiteral("[UWB_PROCESS] %1").arg(stateText));
      });
    }

    const QFileInfo exeInfo(exePath);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    const QString uwbRoot = exeInfo.absolutePath();
#ifdef _WIN32
    const QString oldPath = env.value(QStringLiteral("PATH"));
    env.insert(QStringLiteral("PATH"), uwbRoot + QLatin1Char(';') + oldPath);
#endif
    uwbProcess_->setProcessEnvironment(env);
    uwbProcess_->setWorkingDirectory(uwbRoot);
    uwbProcess_->setProgram(exePath);
    uwbProcess_->setArguments(QStringList());
    uwbProcess_->start();
    if (statusGuard) statusGuard->setText(QStringLiteral("状态：正在启动..."));
    appendLog(QStringLiteral("[UWB_PROCESS] 启动: %1").arg(exePath));
  };

  connect(startButton, &QPushButton::clicked, this, startProcess);
  connect(restartButton, &QPushButton::clicked, this, [this, startProcess]() {
    stopUwbIsolatedProcess();
    QTimer::singleShot(300, this, startProcess);
  });
  connect(stopButton, &QPushButton::clicked, this, [this, statusGuard]() {
    stopUwbIsolatedProcess();
    if (statusGuard) statusGuard->setText(QStringLiteral("状态：已请求停止"));
  });

  QTimer::singleShot(0, this, startProcess);
  return page;
}

void AppWindow::stopUwbIsolatedProcess() {
  if (!uwbProcess_ || uwbProcess_->state() == QProcess::NotRunning) return;
  uwbProcess_->terminate();
  if (!uwbProcess_->waitForFinished(1500)) {
    uwbProcess_->kill();
    uwbProcess_->waitForFinished(1000);
  }
}

void AppWindow::loadUwbPluginTab() {
  if (!ui_.tabWidget || uwbPluginLoadAttempted_) return;
  uwbPluginLoadAttempted_ = true;

  const QString standalonePath = findUwbStandalonePath();
  if (false && !standalonePath.isEmpty()) {
    QWidget* processPage = createUwbIsolatedProcessPage(standalonePath);
    QWidget* oldPage = ui_.tabWidget->widget(uwbPluginTabIndex_);
    ui_.tabWidget->removeTab(uwbPluginTabIndex_);
    if (oldPage) oldPage->deleteLater();
    uwbPluginTabIndex_ = ui_.tabWidget->insertTab(uwbPluginTabIndex_, processPage, QStringLiteral("UWB画图"));
    uwbPluginPlaceholder_ = nullptr;
    appendLog(QStringLiteral("[UWB_PROCESS] 使用独立进程隔离模式"));
    return;
  }

  const QString pluginPath = findUwbPluginPath();
  if (pluginPath.isEmpty()) {
    QWidget* errorPage = createUwbErrorPage(
      QStringLiteral("UWB画图插件未找到"),
      QStringLiteral("未能在程序目录或上级目录中找到 uwb-dll/plugins/libUwbAppPlugin.dll。请确认 uwb-dll 文件夹与 1220 工程一起部署。"),
      ui_.tabWidget);
    QWidget* oldPage = ui_.tabWidget->widget(uwbPluginTabIndex_);
    ui_.tabWidget->removeTab(uwbPluginTabIndex_);
    if (oldPage) oldPage->deleteLater();
    uwbPluginTabIndex_ = ui_.tabWidget->insertTab(uwbPluginTabIndex_, errorPage, QStringLiteral("UWB画图"));
    uwbPluginPlaceholder_ = nullptr;
    appendLog(QStringLiteral("[UWB_PLUGIN] 未找到 libUwbAppPlugin.dll"));
    return;
  }

  prependProcessPathForUwbRuntime(pluginPath);

  uwbPluginLoader_ = new QPluginLoader(pluginPath, this);
  QObject* pluginObject = uwbPluginLoader_->instance();
  if (!pluginObject) {
    const QString error = uwbPluginLoader_->errorString();
    QWidget* errorPage = createUwbErrorPage(
      QStringLiteral("UWB画图插件加载失败"),
      QStringLiteral("插件路径：%1\n\n错误：%2").arg(pluginPath, error),
      ui_.tabWidget);
    QWidget* oldPage = ui_.tabWidget->widget(uwbPluginTabIndex_);
    ui_.tabWidget->removeTab(uwbPluginTabIndex_);
    if (oldPage) oldPage->deleteLater();
    uwbPluginTabIndex_ = ui_.tabWidget->insertTab(uwbPluginTabIndex_, errorPage, QStringLiteral("UWB画图"));
    uwbPluginPlaceholder_ = nullptr;
    appendLog(QStringLiteral("[UWB_PLUGIN] 加载失败: %1 | %2").arg(pluginPath, error));
    return;
  }

  uwbPlugin_ = qobject_cast<IUwbApp*>(pluginObject);
  if (!uwbPlugin_) {
    QWidget* errorPage = createUwbErrorPage(
      QStringLiteral("UWB画图插件接口不匹配"),
      QStringLiteral("已加载 DLL，但未获得 IUwbApp 接口。请确认插件 IID 为 com.uwb.UwbApp/1.0。"),
      ui_.tabWidget);
    QWidget* oldPage = ui_.tabWidget->widget(uwbPluginTabIndex_);
    ui_.tabWidget->removeTab(uwbPluginTabIndex_);
    if (oldPage) oldPage->deleteLater();
    uwbPluginTabIndex_ = ui_.tabWidget->insertTab(uwbPluginTabIndex_, errorPage, QStringLiteral("UWB画图"));
    uwbPluginPlaceholder_ = nullptr;
    appendLog(QStringLiteral("[UWB_PLUGIN] 接口不匹配: %1").arg(pluginPath));
    return;
  }

  uwbPluginView_ = uwbPlugin_->createView(ui_.tabWidget);
  if (!uwbPluginView_) {
    QWidget* errorPage = createUwbErrorPage(
      QStringLiteral("UWB画图页面创建失败"),
      QStringLiteral("插件已加载，但 createView() 返回空页面。"),
      ui_.tabWidget);
    QWidget* oldPage = ui_.tabWidget->widget(uwbPluginTabIndex_);
    ui_.tabWidget->removeTab(uwbPluginTabIndex_);
    if (oldPage) oldPage->deleteLater();
    uwbPluginTabIndex_ = ui_.tabWidget->insertTab(uwbPluginTabIndex_, errorPage, QStringLiteral("UWB画图"));
    uwbPluginPlaceholder_ = nullptr;
    appendLog(QStringLiteral("[UWB_PLUGIN] createView 返回空: %1").arg(pluginPath));
    return;
  }

  polishEmbeddedUwbPage(uwbPluginView_);
  uwbPluginScrollArea_ = new QScrollArea(ui_.tabWidget);
  uwbPluginScrollArea_->setWidgetResizable(true);
  uwbPluginScrollArea_->setFrameShape(QFrame::NoFrame);
  uwbPluginScrollArea_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
  uwbPluginScrollArea_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
  uwbPluginScrollArea_->setWidget(uwbPluginView_);
  QWidget* oldPage = ui_.tabWidget->widget(uwbPluginTabIndex_);
  ui_.tabWidget->removeTab(uwbPluginTabIndex_);
  if (oldPage) oldPage->deleteLater();
  uwbPluginTabIndex_ = ui_.tabWidget->insertTab(uwbPluginTabIndex_, uwbPluginScrollArea_, QStringLiteral("UWB画图"));
  uwbPluginPlaceholder_ = nullptr;
  appendLog(QStringLiteral("[UWB_PLUGIN] 已加载: %1").arg(pluginPath));
}

QStringList AppWindow::effectiveKnownBaseStationUuids() const {
  QStringList stationUuids;
  QSet<QString> seen;

  auto appendUuid = [this, &stationUuids, &seen](const QString& rawUuid) {
    const QString uuid = normalizeUuid6(rawUuid);
    if (uuid.size() != 6 || seen.contains(uuid)) return;
    seen.insert(uuid);
    stationUuids.push_back(uuid);
  };

  for (const QString& rawUuid : uwbBaseStationUuids_) appendUuid(rawUuid);
  return stationUuids;
}

QVector<AppWindow::UwbBaseStationConfig> AppWindow::effectiveKnownBaseStations() const {
  QVector<UwbBaseStationConfig> stations;
  QSet<QString> seen;

  auto appendStation = [this, &stations, &seen](const UwbBaseStationConfig& rawStation) {
    const QString uuid = normalizeUuid6(rawStation.uuid6);
    if (uuid.size() != 6 || seen.contains(uuid)) return;
    seen.insert(uuid);

    UwbBaseStationConfig station = rawStation;
    station.uuid6 = uuid;
    stations.push_back(station);
  };

  for (const auto& station : uwbBaseStations_) appendStation(station);
  return stations;
}

void AppWindow::closeEvent(QCloseEvent* event)
{
  handleAppAboutToQuit();
  clearUiRuntimeWaveCache(false);
  QMainWindow::closeEvent(event);
}

void AppWindow::scheduleWavePlotRefresh(bool force){
  wavePlotDirty_ = true;
  if (force) flushWavePlotRefresh(true);
}

void AppWindow::flushWavePlotRefresh(bool force){
  if (!ui_.multi_channel_wave) return;
  if (!force && ui_.multi_channel_wave->property("pause_wave_processing").toBool()) return;
  if (!force) {
    if (!data_stream_enabled_) return;
    if (multiWaveCache_.empty()) return;
    // Keep redrawing while live.  The time axis is driven by the monotonic
    // clock, not only by incoming frames; skipping idle redraws makes it jump
    // once per packet instead of scrolling naturally.
    if (!wavePlotDirty_ && ui_.multi_channel_wave->property("paused").toBool()) return;
  }

  QVariantMap effAll;
  for (auto it = waveEffectiveSamplesByIp_.constBegin(); it != waveEffectiveSamplesByIp_.constEnd(); ++it){
    QVariantMap perIp;
    for (auto jt = it.value().constBegin(); jt != it.value().constEnd(); ++jt) perIp.insert(QString::number(jt.key()), jt.value());
    effAll.insert(it.key(), perIp);
  }
  QVariantMap pktAll;
  for (auto it = wavePacketMsByIp_.constBegin(); it != wavePacketMsByIp_.constEnd(); ++it){
    QVariantMap perIp;
    for (auto jt = it.value().constBegin(); jt != it.value().constEnd(); ++jt) perIp.insert(QString::number(jt.key()), jt.value());
    pktAll.insert(it.key(), perIp);
  }
  QVariantMap uuidByIp;
  for (auto it = ip_uuid_suffix_.begin(); it != ip_uuid_suffix_.end(); ++it) uuidByIp.insert(it.key(), it.value());
  QVariantMap uuidDisplayByIp;
  for (auto it = ip_uuid_display_.begin(); it != ip_uuid_display_.end(); ++it) {
    if (!it.value().trimmed().isEmpty()) uuidDisplayByIp.insert(it.key(), it.value());
  }
  for (const auto& kv : multiWaveCache_) {
    const QString key = QString::fromStdString(kv.first);
    const QString suffix = key.startsWith(QStringLiteral("uuid:")) ? key.mid(5) : ip_uuid_suffix_.value(key);
    if (suffix.isEmpty() || uuidDisplayByIp.contains(key)) continue;
    for (auto it = ip_uuid_suffix_.cbegin(); it != ip_uuid_suffix_.cend(); ++it) {
      if (it.value().compare(suffix, Qt::CaseInsensitive) == 0) {
        const QString display = ip_uuid_display_.value(it.key()).trimmed();
        if (!display.isEmpty()) uuidDisplayByIp.insert(key, display);
        break;
      }
    }
  }
  QVariantMap waveformMetaByIp;
  for (const auto& kv : multiWaveCache_) {
    const QString ip = QString::fromStdString(kv.first);
    const QString uuid6 = ip_uuid_suffix_.value(ip);
    QVariantMap meta;
    const auto overrideIt = waveGainOverrideByIp_.constFind(ip);
    const auto paramIt = paramStates_.constFind(ip);
    if (overrideIt != waveGainOverrideByIp_.constEnd()) {
      meta.insert(QStringLiteral("gain"), QString::number(overrideIt.value()));
    } else if (paramIt != paramStates_.constEnd() && paramIt.value().secondaryGainValue >= 0) {
      meta.insert(QStringLiteral("gain"), QString::number(paramIt.value().secondaryGainValue));
    } else if (!uuid6.isEmpty()) {
      const auto statusIt = latestPositionStatusByUuid_.constFind(uuid6);
      if (statusIt != latestPositionStatusByUuid_.constEnd()) {
        meta.insert(QStringLiteral("gain"), QString::number(statusIt.value().gain));
      }
    }
    meta.insert(QStringLiteral("r"), QStringLiteral("未获取"));
    meta.insert(QStringLiteral("c"), QStringLiteral("未获取"));
    waveformMetaByIp.insert(ip, meta);
  }
  QStringList online;
  for (const auto &kv : multiWaveCache_) online << QString::fromStdString(kv.first);

  ui_.multi_channel_wave->setProperty("eff24_by_ts", effAll);
  ui_.multi_channel_wave->setProperty("pktms_by_ts", pktAll);
  ui_.multi_channel_wave->setProperty("uuid_by_ip", uuidByIp);
  ui_.multi_channel_wave->setProperty("uuid_display_by_ip", uuidDisplayByIp);
  ui_.multi_channel_wave->setProperty("waveform_meta_by_ip", waveformMetaByIp);
  ui_.multi_channel_wave->setProperty("online_ips", online);
  ui_.multi_channel_wave->setProperty("show_adjust_marker", adjustment_mode_on_);
  draw_multi_device_waveform_light(ui_.multi_channel_wave, multiWaveCache_);
  wavePlotDirty_ = false;
}

void AppWindow::clearUiRuntimeWaveCache(bool recreateDir)
{
  pendingWaveCacheWrites_.clear();
  pendingWaveCacheBytes_ = 0;
  QDir cacheDir(SessionArchive::instance() ? SessionArchive::instance()->dataDirectory(QStringLiteral("waveform_cache"))
                                           : QDir::currentPath() + "/ui_runtime_wave_cache");
  if (cacheDir.exists()) {
    cacheDir.removeRecursively();
  }
  if (recreateDir) {
    QDir().mkpath(cacheDir.path());
  }
}

QString AppWindow::deviceWaveCacheFilePath(const QString& ip, const QString& uuid6) const
{
  const QString stableKey = stableWaveDeviceKey(ip, uuid6, ip_uuid_suffix_);
  if (stableKey.isEmpty()) return QString();
  QDir dir(SessionArchive::instance() ? SessionArchive::instance()->dataDirectory(QStringLiteral("waveform_cache"))
                                      : QDir::currentPath() + "/ui_runtime_wave_cache");
  QString safeName = stableKey;
  safeName.replace(':', '_').replace('.', '_');
  return dir.filePath(QStringLiteral("%1.dat").arg(safeName));
}

void AppWindow::appendWaveCacheFrame(const QString& ip,
                                     const QString& uuid6,
                                     quint64 timestampUs,
                                     int bitDepth,
                                     const QByteArray& rawPayload,
                                     quint32 packetTimeMs,
                                     quint32 samplesEffective)
{
  const QString cachePath = deviceWaveCacheFilePath(ip, uuid6);
  if (cachePath.isEmpty() || rawPayload.isEmpty()) return;
  if (rawPayload.size() > kMaxWavePayloadBytesForUi) return;

  const QByteArray frame = buildUiRuntimeCacheFrame(uuid6, timestampUs, bitDepth, rawPayload, packetTimeMs, samplesEffective);
  pendingWaveCacheWrites_[cachePath].append(frame);
  pendingWaveCacheBytes_ += frame.size();
}

void AppWindow::flushPendingWaveCacheWrites()
{
  if (pendingWaveCacheWrites_.isEmpty()) return;
  QHash<QString, QByteArray> writes;
  writes.swap(pendingWaveCacheWrites_);
  pendingWaveCacheBytes_ = 0;

  constexpr qint64 kMaxCacheBytes = 6ll * 1024ll * 1024ll;
  constexpr qint64 kTrimTargetBytes = 4ll * 1024ll * 1024ll;
  for (auto it = writes.constBegin(); it != writes.constEnd(); ++it) {
    const QString cachePath = it.key();
    const QByteArray& batch = it.value();
    if (cachePath.isEmpty() || batch.isEmpty()) continue;
    QDir cacheDir(QFileInfo(cachePath).absolutePath());
    if (!cacheDir.exists()) cacheDir.mkpath(QStringLiteral("."));

    QFile cacheFile(cachePath);
    const qint64 currentSize = cacheFile.exists() ? cacheFile.size() : 0;
    if (currentSize + batch.size() <= kMaxCacheBytes) {
      if (!cacheFile.open(QIODevice::WriteOnly | QIODevice::Append)) continue;
      cacheFile.write(batch);
      cacheFile.close();
      continue;
    }

    QByteArray retainedData;
    if (cacheFile.exists() && cacheFile.open(QIODevice::ReadOnly)) {
      retainedData = cacheFile.readAll();
      cacheFile.close();
    }
    retainedData.append(batch);
    if (retainedData.size() > kTrimTargetBytes) {
      const int trimFrom = retainedData.size() - static_cast<int>(kTrimTargetBytes);
      int keepStart = retainedData.indexOf("DAT", trimFrom);
      if (keepStart < 0) keepStart = retainedData.lastIndexOf("DAT");
      if (keepStart > 0) retainedData.remove(0, keepStart);
      if (retainedData.size() > kTrimTargetBytes) retainedData = retainedData.right(static_cast<int>(kTrimTargetBytes));
    }
    if (!cacheFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) continue;
    cacheFile.write(retainedData);
    cacheFile.close();
  }
}

void AppWindow::saveFilteredRealtimeDat()
{
  if (!pendingWaveCacheWrites_.isEmpty()) flushPendingWaveCacheWrites();
  const QString cachePath = SessionArchive::instance()
      ? SessionArchive::instance()->dataDirectory(QStringLiteral("waveform_cache"))
      : QDir::currentPath() + QStringLiteral("/ui_runtime_wave_cache");
  const QString outputPath = QFileDialog::getExistingDirectory(
      this, QStringLiteral("选择滤波后 DAT2 保存目录"), QDir::homePath());
  if (outputPath.isEmpty()) return;

  bool lowpassEnabled = ui_.filterCheck && ui_.filterCheck->isChecked();
  bool cutoffOk = false;
  const double cutoff = ui_.lowcutEdit ? ui_.lowcutEdit->text().toDouble(&cutoffOk) : 0.0;
  if (!lowpassEnabled && cutoffOk && cutoff > 0.0) lowpassEnabled = true;
  if (!lowpassEnabled || !cutoffOk || cutoff <= 0.0) {
    QMessageBox::warning(this, QStringLiteral("保存滤波数据"),
                         QStringLiteral("请先勾选低通滤波，并填写有效的截止频率。"));
    return;
  }

  QDir cacheDir(cachePath);
  const QStringList inputs = cacheDir.entryList(QStringList() << QStringLiteral("*.dat"), QDir::Files);
  int exported = 0;
  QStringList errors;
  for (const QString& inputName : inputs) {
    QFile input(cacheDir.filePath(inputName));
    if (!input.open(QIODevice::ReadOnly)) {
      errors << inputName + QStringLiteral(": 无法读取");
      continue;
    }
    QVector<FilteredRuntimeDatFrame> frames;
    if (!parseRuntimeDatFrames(input.readAll(), &frames)) continue;

    QVector<double> concatenated;
    double sampleRate = 0.0;
    for (const auto& frame : frames) {
      const int count = frame.payload.size() / 3;
      const double frameRate = frame.packetTimeMs > 0
          ? static_cast<double>(frame.samplesEffective > 0 ? frame.samplesEffective : count)
              / (static_cast<double>(frame.packetTimeMs) / 1000.0)
          : 0.0;
      if (sampleRate <= 0.0 && frameRate > 0.0) sampleRate = frameRate;
      for (int index = 0; index < count; ++index) {
        concatenated.push_back(static_cast<double>(readSigned24(frame.payload, index * 3)));
      }
    }
    if (concatenated.isEmpty() || sampleRate <= 0.0 || cutoff >= sampleRate / 2.0) {
      errors << inputName + QStringLiteral(": 采样率或截止频率无效");
      continue;
    }
    QVector<double> filtered = lowpassForExport(concatenated, cutoff, sampleRate);
    QByteArray output;
    int offset = 0;
    for (const auto& frame : frames) {
      FilteredRuntimeDatFrame copy = frame;
      copy.payload.clear();
      const int count = frame.payload.size() / 3;
      copy.payload.reserve(frame.payload.size());
      for (int index = 0; index < count; ++index) {
        appendSigned24(&copy.payload, static_cast<int32_t>(std::llround(filtered.at(offset++))));
      }
      output.append(buildFilteredDat2Flag2Frame(copy, copy.payload));
    }

    QString outputName = QFileInfo(inputName).completeBaseName()
        + QStringLiteral("_lowpass_%1Hz.dat").arg(QString::number(cutoff, 'g', 6));
    outputName.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")), QStringLiteral("_"));
    QFile destination(QDir(outputPath).filePath(outputName));
    if (!destination.open(QIODevice::WriteOnly | QIODevice::Truncate)
        || destination.write(output) != output.size()) {
      errors << outputName + QStringLiteral(": 无法写入");
      continue;
    }
    destination.close();
    QFile info(QDir(outputPath).filePath(outputName + QStringLiteral(".filter.txt")));
    if (info.open(QIODevice::WriteOnly | QIODevice::Text)) {
      QTextStream stream(&info);
      stream << "filter=lowpass\ncutoff_hz=" << cutoff << "\norder=1\n"
             << "sample_rate_hz=" << sampleRate << "\nsource=" << inputName << "\n";
    }
    ++exported;
  }
  if (exported > 0) {
    QMessageBox::information(this, QStringLiteral("保存滤波数据"),
                             QStringLiteral("已导出 %1 个兼容 DAT2 的滤波文件。\n保存目录：%2")
                                 .arg(exported).arg(outputPath));
  } else {
    QMessageBox::warning(this, QStringLiteral("保存滤波数据"),
                         QStringLiteral("没有可导出的实时 DAT2 数据。\n%1").arg(errors.join('\n')));
  }
}

void AppWindow::openWaveFilesWithSystemPlot(const QStringList& files)
{
  if (files.isEmpty() || !systemFilePlotHostPage_) return;
  QMap<QString, QPointF> coordinates;
  for (const PositionXyEntry& entry : xyPositionPageData_.entries) {
    coordinates.insert(entry.uuid6.trimmed().toUpper(), QPointF(entry.x, entry.y));
  }
  if (xyPositionPageData_.hasSrc) {
    coordinates.insert(QStringLiteral("__src__"), xyPositionPageData_.srcCoord);
  }
  systemFilePlotHostPage_->setCoordinates(coordinates);
  systemFilePlotHostPage_->openFiles(files);
}

void AppWindow::showDeviceWaveHistory(const QString& ip, const QString& uuid6)
{
  flushPendingWaveCacheWrites();
  const QString normalizedIp = normalizeDeviceKey(ip).trimmed();
  const QString normalizedUuid = normalizeUuid6(uuid6);
  if (normalizedIp.isEmpty() && normalizedUuid.isEmpty()) return;

  const QString cachePath = deviceWaveCacheFilePath(normalizedIp, normalizedUuid);
  const QFileInfo cacheInfo(cachePath);
  if (!cacheInfo.exists() || cacheInfo.size() <= 0) {
    const QString targetLabel = normalizedUuid.isEmpty() ? normalizedIp : normalizedUuid;
    const QString msg = QStringLiteral("[设备统计] %1 暂无可回放的历史波形数据").arg(targetLabel);
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    showSafeInformation(this,
                        QStringLiteral("暂无历史波形"),
                        QStringLiteral("设备 %1 暂时无历史波形").arg(targetLabel));
    return;
  }

  openWaveFilesWithSystemPlot(QStringList{cachePath});

  const QString targetLabel = normalizedUuid.isEmpty() ? normalizedIp : normalizedUuid;
  const QString msg = QStringLiteral("[设备统计] 已打开 %1 的历史缓存窗口，展示 UI 运行以来缓存的全部波形数据").arg(targetLabel);
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
}

void AppWindow::onDeviceStatusAnchorClicked(const QUrl& url)
{
  QString action = url.scheme().trimmed().toLower();
  QString payload = url.path().trimmed();
  if (payload.isEmpty()) payload = url.host().trimmed();
  while (payload.startsWith('/')) payload.remove(0, 1);
  if (payload.isEmpty()) return;

  if (action == QStringLiteral("history")) {
    QString matchedIp;
    for (auto it = ip_uuid_suffix_.cbegin(); it != ip_uuid_suffix_.cend(); ++it) {
      if (it.value().trimmed().compare(payload, Qt::CaseInsensitive) == 0) {
        matchedIp = it.key();
        break;
      }
    }
    if (matchedIp.isEmpty()) matchedIp = payload;
    showDeviceWaveHistory(matchedIp, payload);
  }
}
void AppWindow::onSendConfigClicked(){
  // 1) 选择配置文件（记住上次路径）
  QSettings settings("dss", "uwb_station_lite");
  QString lastPath = settings.value("config/last_path", QString()).toString();
  QString fileName = QFileDialog::getOpenFileName(this, QString::fromUtf8("选择配置文件"), lastPath, "config.txt (*.txt);;所有文件 (*.*)");
  if (fileName.isEmpty()) return;
  settings.setValue("config/last_path", fileName);
  settings.sync();
  QFile f(fileName);
  if (!f.open(QIODevice::ReadOnly | QIODevice::Text)){
    QMessageBox::warning(this, QString::fromUtf8("无法打开文件"), fileName);
    return;
  }
  QTextStream in(&f);
  QMap<QString, QString> kv;
  while (!in.atEnd()){
    const QString line = in.readLine().trimmed();
    if (line.isEmpty()) continue;
    const int pos = line.indexOf(QLatin1Char(':'));
    if (pos <= 0) continue;
    const QString key = line.left(pos).trimmed().toLower();
    const QString val = line.mid(pos+1).trimmed();
    kv[key] = val;
  }
  f.close();

  // 必需字段（含 samplerate，BE32）
  const char* requiredKeys[] = {"time","ssid","password","hostip","hostport","trimode","trinum","recordnum","samplerate"};
  for (const char* k : requiredKeys){ if (!kv.contains(QString::fromLatin1(k))) { QMessageBox::warning(this, QString::fromUtf8("配置缺失"), QString::fromUtf8("缺少字段: %1").arg(k)); return; } }

  bool okPort=false, okMode=false, okRec=false, okSr=false, okTri=false;
  const uint32_t port    = kv["hostport"].toUInt(&okPort);
  const uint32_t triMode = kv["trimode"].toUInt(&okMode);
  const uint64_t triNum  = kv["trinum"].toULongLong(&okTri);
  const uint32_t recNum  = kv["recordnum"].toUInt(&okRec);
  const QString srToken = kv["samplerate"].trimmed();
  uint32_t srCode = 0;
  if (srToken == QStringLiteral("0") || srToken == QStringLiteral("2000")) {
    srCode = 0;
    okSr = true;
  } else if (srToken == QStringLiteral("1") || srToken == QStringLiteral("1200")) {
    srCode = 1;
    okSr = true;
  } else if (srToken == QStringLiteral("2") || srToken == QStringLiteral("660")) {
    srCode = 2;
    okSr = true;
  } else if (srToken == QStringLiteral("3") || srToken == QStringLiteral("350")) {
    srCode = 3;
    okSr = true;
  } else if (srToken == QStringLiteral("4") || srToken == QStringLiteral("180")) {
    srCode = 4;
    okSr = true;
  } else if (srToken == QStringLiteral("5") || srToken == QStringLiteral("90")) {
    srCode = 5;
    okSr = true;
  } else if (srToken == QStringLiteral("6") || srToken == QStringLiteral("40")) {
    srCode = 6;
    okSr = true;
  } else {
    srCode = srToken.toUInt(&okSr);
  }
  if (!okPort || !okMode || !okTri || !okRec || !okSr){ QMessageBox::warning(this, QString::fromUtf8("数值解析失败"), QString::fromUtf8("请检查 hostport/trimode/trinum/recordnum/samplerate")); return; }

  // 3) 询问群发/单发
  auto reply = QMessageBox::question(this, QString::fromUtf8("是否群发？"), QString::fromUtf8("是否群发指令到所有在线设备？\n是=群发，否=单发到当前选中设备"), QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel, QMessageBox::No);
  if (reply == QMessageBox::Cancel) return;

  const bool groupSend = (reply == QMessageBox::Yes);
  const QStringList targets = groupSend
    ? resolveUiActionTargets(true, false)
    : resolveUiActionTargets(false, true, QString::fromUtf8("无在线设备"), QString::fromUtf8("没有可发送的目标"));
  if (targets.isEmpty()) return;

  QJsonObject params;
  params.insert(QStringLiteral("time"), kv["time"].trimmed());
  params.insert(QStringLiteral("ssid"), kv["ssid"].trimmed());
  params.insert(QStringLiteral("password"), kv["password"].trimmed());
  params.insert(QStringLiteral("hostip"), kv["hostip"].trimmed());
  params.insert(QStringLiteral("hostport"), QString::number(port));
  params.insert(QStringLiteral("trimode"), QString::number(triMode));
  params.insert(QStringLiteral("trinum"), QString::number(triNum));
  params.insert(QStringLiteral("recordnum"), QString::number(recNum));
  params.insert(QStringLiteral("samplerateCode"), QString::number(srCode));
  params.insert(QStringLiteral("targets"), QJsonArray::fromStringList(targets));

  QJsonObject request;
  request.insert(QStringLiteral("kind"), QStringLiteral("request"));
  request.insert(QStringLiteral("id"), QStringLiteral("ui-send-config"));
  request.insert(QStringLiteral("action"), QStringLiteral("send_sensor_config"));
  request.insert(QStringLiteral("params"), params);
  sendJson(request);

  for (const auto& ip : targets) {
    const QString sfx = ip_uuid_suffix_.value(ip);
    const QString disp = sfx.isEmpty()? ip : sfx;
    const QString msg = QString::fromUtf8("[Config] 已请求发送到 %1").arg(disp);
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  }
  if (groupSend) {
    const QString msg = QString::fromUtf8("[Config] 群发请求完成，目标数=%1").arg(targets.size());
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  }

  // 4.1) 是否写入SD卡（AT+CFG 1）
  auto sdChoice = QMessageBox::question(this, QString::fromUtf8("是否写入SD卡？"), QString::fromUtf8("是否将上述配置写入SD卡？\n是=发送写入指令，否=不发送"), QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  if (sdChoice == QMessageBox::Yes){
    const QStringList sdTargets = groupSend
      ? resolveUiActionTargets(true, false)
      : resolveUiActionTargets(false, true, QString::fromUtf8("无在线设备"), QString::fromUtf8("没有可发送的目标"));
    if (sdTargets.isEmpty()) return;
    if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+CFG"), QStringLiteral("1"), sdTargets, groupSend, QStringLiteral("ui-send-config-sd"))) {
      return;
    }
    for (const auto& ip : sdTargets) {
      const QString sfx = ip_uuid_suffix_.value(ip);
      const QString disp = sfx.isEmpty()? ip : sfx;
      const QString msg = QString::fromUtf8("[SD写入] 已请求发送到 %1").arg(disp);
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    }
  }
}

// —— WIFI 管理：UUID 请求（群发，遵循轮询筛选）——
void AppWindow::onUuidRequestClicked(){
  const QStringList targets = resolveUiActionTargets(true, false);
  if (targets.isEmpty()) {
    appendLog(QStringLiteral("当前没有可执行 UUID 请求的在线设备"));
    return;
  }
  if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+UUID"), QStringLiteral("0"), targets, true, QStringLiteral("ui-uuid-broadcast"))) {
    return;
  }
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[UUID] 已请求后端群发 AT+UUID"));
}

// —— WIFI 管理：设置 UUID（单台/批量，与 wave 逻辑一致）——
void AppWindow::onSetUuidClicked(){
  auto normalizeLegacyUuid = [](QString value) -> QString {
    value = value.trimmed().toUpper();
    QRegularExpression legacyRe(QStringLiteral("^[0-9A-F]{6}$"));
    return legacyRe.match(value).hasMatch() ? value : QString();
  };
  auto formatModernUuid = [](const QString& batchCode,
                             const QString& sensorVersion,
                             const QString& boardType,
                             int serialValue,
                             QString* uuidOut) -> bool {
    if (batchCode.isEmpty() || sensorVersion.isEmpty() || boardType.isEmpty()) return false;
    if (serialValue < 0 || serialValue > 999999) return false;
    if (uuidOut) {
      *uuidOut = QStringLiteral("dss-%1-%2-%3-%4")
                   .arg(batchCode)
                   .arg(sensorVersion)
                   .arg(boardType.toLower())
                   .arg(serialValue, 6, 10, QLatin1Char('0'));
    }
    return true;
  };

  QDialog dialog(this);
  dialog.setWindowTitle(QStringLiteral("设置UUID"));
  dialog.setModal(true);

  auto* rootLayout = new QVBoxLayout(&dialog);
  auto* tipLabel = new QLabel(QStringLiteral("可选择旧 UUID 或新 UUID。\n新 UUID 格式：dss-日期批次-传感器版本-机型-流水号"), &dialog);
  tipLabel->setWordWrap(true);
  rootLayout->addWidget(tipLabel);

  auto* batchCheck = new QCheckBox(QStringLiteral("批量设置到当前在线设备"), &dialog);
  batchCheck->setChecked(false);
  rootLayout->addWidget(batchCheck);

  auto* modernCheck = new QCheckBox(QStringLiteral("使用新UUID格式"), &dialog);
  modernCheck->setChecked(true);
  rootLayout->addWidget(modernCheck);

  auto* legacyPanel = new QWidget(&dialog);
  auto* legacyForm = new QFormLayout(legacyPanel);
  auto* legacyEdit = new QLineEdit(legacyPanel);
  legacyEdit->setPlaceholderText(QStringLiteral("6 位十六进制，例如 123456"));
  legacyForm->addRow(QStringLiteral("旧UUID"), legacyEdit);
  rootLayout->addWidget(legacyPanel);

  auto* modernPanel = new QWidget(&dialog);
  auto* modernForm = new QFormLayout(modernPanel);
  auto* prefixLabel = new QLabel(QStringLiteral("dss"), modernPanel);
  auto* batchEdit = new QLineEdit(modernPanel);
  batchEdit->setPlaceholderText(QStringLiteral("日期批次，例如 2606"));
  auto* versionEdit = new QLineEdit(QStringLiteral("1220"), modernPanel);
  auto* modelCombo = new QComboBox(modernPanel);
  modelCombo->addItem(QStringLiteral("p - 生产板"), QStringLiteral("p"));
  modelCombo->addItem(QStringLiteral("e - 工程机"), QStringLiteral("e"));
  modelCombo->addItem(QStringLiteral("b - 广播机"), QStringLiteral("b"));
  auto* serialEdit = new QLineEdit(modernPanel);
  serialEdit->setPlaceholderText(QStringLiteral("6 位流水号，例如 000001"));
  modernForm->addRow(QStringLiteral("前缀"), prefixLabel);
  modernForm->addRow(QStringLiteral("日期批次"), batchEdit);
  modernForm->addRow(QStringLiteral("传感器版本"), versionEdit);
  modernForm->addRow(QStringLiteral("机型"), modelCombo);
  modernForm->addRow(QStringLiteral("流水号"), serialEdit);
  rootLayout->addWidget(modernPanel);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
  rootLayout->addWidget(buttons);
  QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
  QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

  auto updateModeUi = [legacyPanel, modernPanel, modernCheck]() {
    const bool useModern = modernCheck->isChecked();
    modernPanel->setVisible(useModern);
    legacyPanel->setVisible(!useModern);
  };
  QObject::connect(modernCheck, &QCheckBox::toggled, &dialog, updateModeUi);
  updateModeUi();

  if (dialog.exec() != QDialog::Accepted) {
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID] 已取消"));
    return;
  }

  const bool modernMode = modernCheck->isChecked();
  const bool batchMode = batchCheck->isChecked();
  QString uuidValue;
  QString batchCode;
  QString sensorVersion;
  QString boardType;
  int serialStart = 0;

  if (modernMode) {
    batchCode = batchEdit->text().trimmed();
    sensorVersion = versionEdit->text().trimmed();
    boardType = modelCombo->currentData().toString().trimmed().toLower();
    const QString serialText = serialEdit->text().trimmed();
    const QRegularExpression batchRe(QStringLiteral("^\\d{4,6}$"));
    const QRegularExpression versionRe(QStringLiteral("^[A-Za-z0-9_-]{1,16}$"));
    const QRegularExpression serialRe(QStringLiteral("^\\d{6}$"));
    if (!batchRe.match(batchCode).hasMatch() || !versionRe.match(sensorVersion).hasMatch() ||
        (boardType != QStringLiteral("p") && boardType != QStringLiteral("e") && boardType != QStringLiteral("b")) ||
        !serialRe.match(serialText).hasMatch()) {
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID] 新UUID输入无效：请检查日期批次、版本、机型和 6 位流水号"));
      return;
    }
    serialStart = serialText.toInt();
    if (!formatModernUuid(batchCode, sensorVersion, boardType, serialStart, &uuidValue)) {
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID] 新UUID生成失败"));
      return;
    }
  } else {
    uuidValue = normalizeLegacyUuid(legacyEdit->text());
    if (uuidValue.isEmpty()) {
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID] 旧UUID输入无效：请使用 6 位十六进制"));
      return;
    }
  }

  if (batchMode) {
    const QStringList targets = resolveUiActionTargets(true, false);
    if (targets.isEmpty()) {
      QMessageBox::information(this, QStringLiteral("无在线设备"), QStringLiteral("没有可设置的设备"));
      return;
    }

    QJsonArray assignments;
    for (int index = 0; index < targets.size(); ++index) {
      QString targetUuid;
      if (modernMode) {
        const int currentSerial = serialStart + index;
        if (currentSerial > 999999) {
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID_BATCH] 新格式流水号递增超出 000000-999999 范围"));
          return;
        }
        if (!formatModernUuid(batchCode, sensorVersion, boardType, currentSerial, &targetUuid)) {
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID_BATCH] 新UUID生成失败"));
          return;
        }
      } else {
        bool okHex = false;
        const quint32 base = uuidValue.toUInt(&okHex, 16);
        const quint32 value = base + static_cast<quint32>(index);
        if (!okHex || value > 0xFFFFFFu) {
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID_BATCH] 旧格式递增超出 6 位范围"));
          return;
        }
        targetUuid = QStringLiteral("%1").arg(value, 6, 16, QLatin1Char('0')).toUpper();
      }

      QJsonObject item;
      item.insert(QStringLiteral("target"), targets.at(index));
      item.insert(QStringLiteral("uuid"), targetUuid);
      assignments.append(item);

      QString disp = ip_uuid_suffix_.value(targets.at(index));
      if (disp.isEmpty()) disp = targets.at(index);
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID_BATCH] -> %1 UUID=%2 已下发").arg(disp, targetUuid));
    }

    QJsonObject params;
    params.insert(QStringLiteral("assignments"), assignments);
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("request"));
    request.insert(QStringLiteral("id"), QStringLiteral("ui-set-uuid-batch"));
    request.insert(QStringLiteral("action"), QStringLiteral("set_sensor_uuid"));
    request.insert(QStringLiteral("params"), params);
    sendJson(request);
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID_BATCH] 下发完成：%1 台").arg(targets.size()));
    return;
  }

  QString ip = selected_ip2_;
  if (ip.isEmpty()) {
    if (!selected_ips2_.isEmpty()) ip = selected_ips2_.first();
    else ip = pickTargetIp();
  }
  if (ip.isEmpty()) {
    QMessageBox::information(this, QStringLiteral("缺少目标IP"), QStringLiteral("请先选择一个在线设备 IP"));
    return;
  }

  QJsonObject params;
  params.insert(QStringLiteral("target"), ip);
  params.insert(QStringLiteral("uuid"), uuidValue);
  QJsonObject request;
  request.insert(QStringLiteral("kind"), QStringLiteral("request"));
  request.insert(QStringLiteral("id"), QStringLiteral("ui-set-uuid"));
  request.insert(QStringLiteral("action"), QStringLiteral("set_sensor_uuid"));
  request.insert(QStringLiteral("params"), params);
  sendJson(request);
  QString disp = ip_uuid_suffix_.value(ip);
  if (disp.isEmpty()) disp = ip;
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[SET_UUID] 向 %1 发送：UUID=%2 已下发").arg(disp, uuidValue));
}

QString AppWindow::normalizeUuid6(QString src) const {
  return extractUuidDisplaySuffix(src);
}

QString AppWindow::describeUwbCommand(quint16 commandCode) const {
  switch (commandCode) {
    case 0: return QStringLiteral("0: 关闭UWB");
    case 1: return QStringLiteral("1: reset -> idle");
    case 2: return QStringLiteral("2: 进入授时主机");
    case 3: return QStringLiteral("3: 进入授时从机");
    case 4: return QStringLiteral("4: 进入测距发起端");
    case 5: return QStringLiteral("5: 进入测距接收端");
    case 6: return QStringLiteral("6: 调试查询当前配置");
    case 7: return QStringLiteral("BROD 7: 开启 Wi-Fi");
    case 8: return QStringLiteral("BROD 8: 关闭 Wi-Fi");
    case 9: return QStringLiteral("BROD 9: 重启 TCP");
    case 10: return QStringLiteral("BROD 10: 关闭 TCP");
    default: return QStringLiteral("%1: 未知命令").arg(commandCode);
  }
}

QVector<AppWindow::UwbDeviceEntry> AppWindow::collectUwbDevices(bool includeWithoutUuid) const {
  QVector<UwbDeviceEntry> devices;
  QSet<QString> seenIps;
  devices.reserve(lastSensors_.size());
  for (const auto& ip : lastSensors_){
    if (!projectAllows(ip) || seenIps.contains(ip)) continue;
    seenIps.insert(ip);
    const QString uuid6 = normalizeUuid6(ip_uuid_suffix_.value(ip));
    if (!includeWithoutUuid && uuid6.size() < 6) continue;
    devices.push_back(UwbDeviceEntry{ip, uuid6});
  }
  std::sort(devices.begin(), devices.end(), [](const UwbDeviceEntry& lhs, const UwbDeviceEntry& rhs){
    const bool lhsHasUuid = lhs.uuid6.size() >= 6;
    const bool rhsHasUuid = rhs.uuid6.size() >= 6;
    if (lhsHasUuid != rhsHasUuid) return lhsHasUuid;
    if (lhsHasUuid && rhsHasUuid) {
      bool lhsOk = false;
      bool rhsOk = false;
      const quint32 lhsValue = lhs.uuid6.toUInt(&lhsOk, 16);
      const quint32 rhsValue = rhs.uuid6.toUInt(&rhsOk, 16);
      if (lhsOk && rhsOk && lhsValue != rhsValue) return lhsValue < rhsValue;
      if (lhs.uuid6 != rhs.uuid6) return lhs.uuid6 < rhs.uuid6;
    }
    return lhs.ip < rhs.ip;
  });
  return devices;
}

QString AppWindow::findCurrentUwbIpByUuid(const QString& uuid6, const QString& fallbackIp) const {
  const QString normalizedUuid = normalizeUuid6(uuid6);
  if (normalizedUuid.size() < 6) return fallbackIp;

  for (const auto& ip : lastSensors_) {
    if (normalizeUuid6(ip_uuid_suffix_.value(ip)) == normalizedUuid) return ip;
  }
  return fallbackIp;
}

AppWindow::UwbDeviceEntry AppWindow::resolveCurrentUwbDevice(const UwbDeviceEntry& device) const {
  UwbDeviceEntry resolved = device;
  const QString currentIp = findCurrentUwbIpByUuid(device.uuid6, device.ip);
  if (!currentIp.isEmpty()) resolved.ip = currentIp;
  return resolved;
}

bool AppWindow::waitForUwbUuidRefresh(int waitMs) {
  Q_UNUSED(waitMs);
  requestList();
  QEventLoop listLoop;
  QTimer::singleShot(350, &listLoop, &QEventLoop::quit);
  listLoop.exec();
  return !lastSensors_.isEmpty();
}

bool AppWindow::waitForCalibrationAck(int expectedDeviceCount,
                                      int timeoutMs,
                                      bool requireDeviceCountMatch,
                                      int* receivedDeviceCount,
                                      QString* ackText,
                                      QString* ackHex) {
  QEventLoop loop;
  calibrationAckWaitLoop_ = &loop;

  QTimer timeoutTimer;
  timeoutTimer.setSingleShot(true);
  QObject::connect(&timeoutTimer, &QTimer::timeout, &loop, &QEventLoop::quit);
  timeoutTimer.start(timeoutMs);

  while (!calibrationAckReceived_ && timeoutTimer.isActive()) {
    loop.exec();
  }

  if (calibrationAckWaitLoop_ == &loop) calibrationAckWaitLoop_ = nullptr;
  if (receivedDeviceCount) *receivedDeviceCount = calibrationAckDeviceCount_;
  if (ackText) *ackText = calibrationAckText_;
  if (ackHex) *ackHex = calibrationAckHex_;
  return calibrationAckReceived_
    && (!requireDeviceCountMatch || calibrationAckDeviceCount_ == expectedDeviceCount)
    && calibrationAckText_.contains(QStringLiteral("ack=OK"), Qt::CaseInsensitive);
}

bool AppWindow::waitForCalibrationChannelAck(const QString& expectedHex,
                                             int timeoutMs,
                                             QString* ackText,
                                             QString* ackHex) {
  QEventLoop loop;
  calibrationChannelAckWaitLoop_ = &loop;

  QTimer timeoutTimer;
  timeoutTimer.setSingleShot(true);
  QObject::connect(&timeoutTimer, &QTimer::timeout, &loop, &QEventLoop::quit);
  timeoutTimer.start(timeoutMs);

  if (calibrationChannelAckExpectedHex_.isEmpty()) {
    calibrationChannelAckExpectedHex_ = normalizeHexCompact(expectedHex);
  }
  while (!calibrationChannelAckReceived_ && timeoutTimer.isActive()) {
    loop.exec();
  }

  if (calibrationChannelAckWaitLoop_ == &loop) calibrationChannelAckWaitLoop_ = nullptr;
  if (ackText) *ackText = calibrationChannelAckText_;
  if (ackHex) *ackHex = calibrationChannelAckHex_;
  const bool matched = calibrationChannelAckReceived_;
  calibrationChannelAckExpectedHex_.clear();
  return matched;
}

void AppWindow::prepareCalibrationChannelAckWait(const QString& expectedHex) {
  calibrationChannelAckReceived_ = false;
  calibrationChannelAckText_.clear();
  calibrationChannelAckHex_.clear();
  calibrationChannelAckExpectedHex_ = normalizeHexCompact(expectedHex);
}

bool AppWindow::sendUwbCommandWithRequestId(const QString& senderIp,
                                            const QString& targetUuid,
                                            quint16 commandCode,
                                            quint32 channelValue,
                                            const QString& requestId,
                                            QString* errorMessage) {
  const QString normalizedTargetUuid = normalizeUuid6(targetUuid);
  auto fail = [this, errorMessage](const QString& msg) {
    if (errorMessage) *errorMessage = msg;
    appendUwbAutoScopedLog(msg);
    return false;
  };

  if (senderIp.isEmpty()) return fail(QStringLiteral("[UWB] 发送失败：未选择发送对象"));

  if (channelValue > 0xFFu) {
    return fail(QStringLiteral("[UWB] 发送失败：测距信道必须在 0-255 范围内"));
  }

  const bool requireTargetAddr = (commandCode == 4);
  const quint8 channel = static_cast<quint8>(channelValue & 0xFFu);
  quint32 targetAddr24 = 0;
  quint16 targetAddr = 0;
  if (commandCode == 5) {
    targetAddr24 = 0;
    targetAddr = 0;
  } else if (!normalizedTargetUuid.isEmpty()) {
    if (!parseUuidAddr24(normalizedTargetUuid, &targetAddr24)) {
      return fail(QStringLiteral("[UWB] 发送失败：目标UUID必须能解析出后6位地址"));
    }
    targetAddr = static_cast<quint16>(targetAddr24 & 0xFFFFu);
  } else if (requireTargetAddr) {
    return fail(QStringLiteral("[UWB] 发送失败：当前命令需要目标UUID/地址"));
  }

  if(!projectRoot_.isEmpty()){
    bool valid=targetAddr==0;
    for(const auto& peer:lastSensors_)if(projectAllows(peer) && ip_uuid_suffix_.value(peer).right(4).toUInt(nullptr,16)==targetAddr)valid=true;
    if(!projectAllows(senderIp)||!valid || commandCode>=7)return fail(tr("工程限制：无法向未登记设备或广播地址发送。"));
  }
  const quint64 para = static_cast<quint64>(targetAddr)
                     | (static_cast<quint64>(commandCode) << 16)
                     | (static_cast<quint64>(channel) << 32);
  std::vector<uint8_t> pkt(19, 0);
  pkt[0] = 'A'; pkt[1] = 'T'; pkt[2] = '+'; pkt[3] = 0x00;
  pkt[4] = 'U'; pkt[5] = 'W'; pkt[6] = 'B'; pkt[7] = 0x00;
  for (int i = 0; i < 8; ++i) pkt[8 + i] = static_cast<uint8_t>((para >> (8 * i)) & 0xFF);
  pkt[16] = 'E'; pkt[17] = 'A'; pkt[18] = 'T';

  QString hexStr;
  for (uint8_t b : pkt){
    hexStr += QString("%1 ").arg(b, 2, 16, QLatin1Char('0')).toUpper();
  }
  hexStr = hexStr.trimmed();
  if (ui_.textEdit_3) ui_.textEdit_3->setText(hexStr);

  const QByteArray payload(reinterpret_cast<const char*>(pkt.data()), (int)pkt.size());
  QJsonObject p;
  p["channel"] = "sensors";
  p["ip"] = senderIp;
  p["payload"] = QString::fromLatin1(payload.toBase64());
  QJsonObject o;
  o["kind"] = "request";
  o["id"] = requestId.isEmpty() ? QStringLiteral("ui-send-uwb") : requestId;
  o["action"] = "send_raw";
  o["params"] = p;
  sendJson(o);

  const QString senderDisp = ip_uuid_suffix_.value(senderIp, senderIp);
  const QString targetDisplay = (commandCode == 5)
    ? QStringLiteral("固定0x000000")
    : (normalizedTargetUuid.isEmpty() ? QStringLiteral("N/A") : normalizedTargetUuid);
  const QString msg = QStringLiteral("[UWB] 已发送请求 -> 命令下发设备=%1 | 目标UUID=%2 | target_addr=0x%3 | command=%4 | channel=%5 | para=0x%6")
    .arg(senderDisp)
    .arg(targetDisplay)
    .arg(QString::number(targetAddr24, 16).toUpper().rightJustified(6, QLatin1Char('0')))
    .arg(describeUwbCommand(commandCode))
    .arg(QString::number(channel))
    .arg(QString::number(para, 16).toUpper().rightJustified(16, QLatin1Char('0')));
  appendUwbAutoScopedLog(msg);
  return true;
}

bool AppWindow::sendUwbCommand(const QString& senderIp, const QString& targetUuid, quint16 commandCode, quint32 channelValue, QString* errorMessage) {
  return sendUwbCommandWithRequestId(senderIp, targetUuid, commandCode, channelValue, QStringLiteral("ui-send-uwb"), errorMessage);
}

bool AppWindow::sendUwbCommand(const QString& senderIp, const QString& targetUuid, quint16 commandCode, QString* errorMessage) {
  return sendUwbCommand(senderIp, targetUuid, commandCode, 0, errorMessage);
}

QString AppWindow::makeUwbResultKey(const QString& senderIp, quint32 targetAddr) const {
  return QStringLiteral("%1|%2").arg(senderIp).arg(targetAddr);
}

void AppWindow::clearCachedUwbResult(const QString& senderIp, quint32 targetAddr) {
  uwbPendingResults_.remove(makeUwbResultKey(senderIp, targetAddr));
}

void AppWindow::cacheUwbResult(const QString& senderIp,
                               quint32 targetAddr,
                               double distance,
                               qint64 backendEventMs,
                               qint64 uiReceivedMs,
                               qint64 navigationReceivedMs) {
  const QString key = makeUwbResultKey(senderIp, targetAddr);
  uwbPendingResults_[key].push_back(CachedUwbResultEntry{distance, backendEventMs, uiReceivedMs, navigationReceivedMs});
  if (uwbWaitLoop_) uwbWaitLoop_->quit();
}

bool AppWindow::takeCachedUwbResult(const QString& senderIp,
                                    quint32 targetAddr,
                                    double* distanceOut,
                                    qint64* backendEventMs,
                                    qint64* uiReceivedMs,
                                    qint64* navigationReceivedMs) {
  const QString key = makeUwbResultKey(senderIp, targetAddr);
  auto it = uwbPendingResults_.find(key);
  if (it == uwbPendingResults_.end() || it->isEmpty()) return false;

  const CachedUwbResultEntry entry = it->constFirst();
  it->remove(0);
  if (it->isEmpty()) uwbPendingResults_.erase(it);
  if (distanceOut) *distanceOut = entry.distance;
  if (backendEventMs) *backendEventMs = entry.backendEventMs;
  if (uiReceivedMs) *uiReceivedMs = entry.uiReceivedMs;
  if (navigationReceivedMs) *navigationReceivedMs = entry.navigationReceivedMs;
  return true;
}

void AppWindow::appendAutoUwbFeedback(const QString& line) {
  static QElapsedTimer processEventsThrottle;
  static bool processEventsThrottleStarted = false;
  auto shouldKeepAutoFeedbackLine = [](const QString& text) {
    if (text.contains(QStringLiteral("[UWB] 已发送请求 ->"))) return false;
    if (text.startsWith(QStringLiteral("[UWB]"))) return false;
    if (!text.startsWith(QStringLiteral("[UWB_AUTO]"))
        && !text.startsWith(QStringLiteral("[UWB_RETRY]"))
        && !text.startsWith(QStringLiteral("[HAMMER]"))) {
      return true;
    }

    if (text.contains(QStringLiteral("次测试"))) return true;
    if (text.contains(QStringLiteral("开始一键测距"))) return true;
    if (text.contains(QStringLiteral("用户取消"))) return true;
    if (text.contains(QStringLiteral("已暂停"))) return true;
    if (text.contains(QStringLiteral("已恢复"))) return true;
    if (text.contains(QStringLiteral("轮结束后"))) return true;
    if (text.contains(QStringLiteral("轮间控制点"))) return true;
    if (text.contains(QStringLiteral("继续执行第"))) return true;
    if (text.contains(QStringLiteral("已取消一键测距"))) return true;
    if (text.contains(QStringLiteral("一键测距流程完成"))) return true;
    if (text.contains(QStringLiteral("开始一键补发"))) return true;
    if (text.contains(QStringLiteral("失败项一键补发已取消"))) return true;
    if (text.contains(QStringLiteral("失败项一键补发完成"))) return true;
    return false;
  };

  if (!shouldKeepAutoFeedbackLine(line)) return;

  if (!processEventsThrottleStarted) {
    processEventsThrottle.start();
    processEventsThrottleStarted = true;
  }

  if (uwbAutoFeedbackText_) {
    uwbAutoFeedbackText_->appendPlainText(line);
    if (uwbAutoFeedbackText_->verticalScrollBar()) {
      uwbAutoFeedbackText_->verticalScrollBar()->setValue(uwbAutoFeedbackText_->verticalScrollBar()->maximum());
    }
  }

  // 自动测距期间日志很多，逐行强制 processEvents 会把 UI 刷新成本放大到主流程耗时里。
  if (processEventsThrottle.elapsed() >= 80) {
    qApp->processEvents();
    processEventsThrottle.restart();
  }
}

bool AppWindow::isSensitiveUiFlowActive() const {
  return uwbAutoSessionActive_ || calibrationSessionActive_;
}

void AppWindow::showSafeWarning(QWidget* parent, const QString& title, const QString& text) {
  showSafeMessageBox(parent, QMessageBox::Warning, title, text);
}

void AppWindow::showSafeInformation(QWidget* parent, const QString& title, const QString& text) {
  showSafeMessageBox(parent, QMessageBox::Information, title, text);
}

void AppWindow::ensureSdUploadDialogVisible() {
  if (!sdDlg_) {
    sdDlg_ = new SdUploadDialog(this);
    sdDlg_->setAttribute(Qt::WA_DeleteOnClose, false);
    connect(sdDlg_, &SdUploadDialog::finishAllRequested, this, [this]() {
      // “结束”既结束后端会话，也关闭当前统计窗口。使用 hide() 而不是
      // close()，避免再次触发 closeEvent，从而重复发送结束请求。
      sdDialogClosedByUser_ = true;
      appendLog(QStringLiteral("[SD][UI] finish button clicked"));
      requestFinishAllSdUploads(QStringLiteral("finish_button"));
      if (sdDlg_) sdDlg_->hide();
    });
    connect(sdDlg_, &SdUploadDialog::resendRequested, this, [this](const QString& ip) {
      resendSdUploadToTargets(QStringList{ip}, QStringLiteral("row_button"));
    });
    connect(sdDlg_, &SdUploadDialog::resendIncompleteRequested, this, [this](const QStringList& ips) {
      resendSdUploadToTargets(ips, QStringLiteral("incomplete_button"));
    });
    connect(sdDlg_, &SdUploadDialog::closeRequested, this, [this]() {
      sdDialogClosedByUser_ = true;
      appendLog(QStringLiteral("[SD][UI] upload dialog closeEvent received (X)"));
      requestFinishAllSdUploads(QStringLiteral("dialog_close_x"));
    });
  }
  // Always restore the normal visible state. The dialog is intentionally kept
  // alive after X closes it so a later SD upload can reuse the same instance;
  // checking only isVisible() is not enough for a hidden/minimized native
  // window on Windows.
  sdDlg_->showNormal();
  sdDlg_->setVisible(true);
  sdDlg_->setWindowState((sdDlg_->windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
  sdDlg_->raise();
  sdDlg_->activateWindow();
}

void AppWindow::prepareSdUploadDialogForNewUpload(int timeoutSeconds) {
  sdAutoShowRequested_ = true;
  sdAutoShowExpire_ = QDateTime::currentDateTime().addSecs(timeoutSeconds);
  sdDialogClosedByUser_ = false;
  sdUploadActiveLastSeen_ = false;
  if (sdDlg_) sdDlg_->resetStats();
  ensureSdUploadDialogVisible();
}

void AppWindow::resendSdUploadToTargets(const QStringList& targets, const QString& source) {
  QStringList normalizedTargets;
  for (const auto& target : targets) {
    const QString normalized = normalizeDeviceKey(target).trimmed();
    if (!normalized.isEmpty() && !normalizedTargets.contains(normalized)) {
      normalizedTargets.push_back(normalized);
    }
  }

  if (normalizedTargets.isEmpty()) {
    appendLog(QStringLiteral("[SD][UI] 没有可重发的未完成设备"));
    return;
  }

  prepareSdUploadDialogForNewUpload();

  QJsonObject params;
  params["targets"] = QJsonArray::fromStringList(normalizedTargets);
  params["packet_size"] = 15 * 1024;

  QJsonObject request;
  request["kind"] = "request";
  request["id"] = QStringLiteral("ui-sd-upload-resend-%1-%2")
    .arg(source, QString::number(QDateTime::currentMSecsSinceEpoch()));
  request["action"] = "sd_upload_start";
  request["params"] = params;
  sendJson(request);

  appendLog(QStringLiteral("[SD][UI] 已请求重发 %1 台设备的 SD 上传启动指令，source=%2")
              .arg(normalizedTargets.size())
              .arg(source));
}

void AppWindow::requestFinishAllSdUploads(const QString& source) {
  QJsonObject request;
  request["kind"] = "request";
  request["id"] = QStringLiteral("ui-finish-sd-upload-all-%1-%2")
    .arg(source, QString::number(QDateTime::currentMSecsSinceEpoch()));
  request["action"] = "finish_sd_upload_all";
  QJsonObject params;
  params["source"] = source;
  request["params"] = params;
  sendJson(request);
  appendLog(QStringLiteral("[SD][UI] finish request sent source=%1 id=%2")
              .arg(source, request["id"].toString()));
  appendLog(QStringLiteral("[SD] 已手动请求结束全部 SD 卡上传，会将当前所有设备标记为完成"));
}

void AppWindow::showSafeMessageBox(QWidget* parent, QMessageBox::Icon icon, const QString& title, const QString& text) {
  const QString trimmedTitle = title.trimmed();
  const QString trimmedText = text.trimmed();
  if (trimmedText.isEmpty()) return;

  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  const QString messageKey = QStringLiteral("%1|%2|%3").arg(QString::number(static_cast<int>(icon)), trimmedTitle, trimmedText);
  if (messageKey == lastSafeMessageKey_ && nowMs - lastSafeMessageMs_ < 1500) {
    return;
  }
  lastSafeMessageKey_ = messageKey;
  lastSafeMessageMs_ = nowMs;

  const QString logLine = QStringLiteral("[UI_POPUP] %1: %2")
    .arg(trimmedTitle.isEmpty() ? QStringLiteral("提示") : trimmedTitle)
    .arg(trimmedText);
  if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(logLine);
  else appendLog(logLine);

  if (statusBar()) {
    statusBar()->showMessage(trimmedTitle.isEmpty() ? trimmedText : QStringLiteral("%1: %2").arg(trimmedTitle, trimmedText), 5000);
  }

  if (isSensitiveUiFlowActive()) {
    return;
  }

  if (activeSafeMessageBox_ && activeSafeMessageBox_->isVisible()) {
    activeSafeMessageBox_->setIcon(icon);
    activeSafeMessageBox_->setWindowTitle(trimmedTitle.isEmpty() ? QStringLiteral("提示") : trimmedTitle);
    activeSafeMessageBox_->setText(trimmedText);
    activeSafeMessageBox_->show();
    activeSafeMessageBox_->raise();
    activeSafeMessageBox_->activateWindow();
    return;
  }

  QWidget* safeParent = parent ? parent : this;
  auto* box = new QMessageBox(icon,
                              trimmedTitle.isEmpty() ? QStringLiteral("提示") : trimmedTitle,
                              trimmedText,
                              QMessageBox::Ok,
                              safeParent);
  box->setAttribute(Qt::WA_DeleteOnClose);
  box->setModal(false);
  box->setWindowModality(Qt::NonModal);
  activeSafeMessageBox_ = box;
  QObject::connect(box, &QMessageBox::finished, this, [this, box]() {
    if (activeSafeMessageBox_ == box) {
      activeSafeMessageBox_.clear();
    }
  });
  box->open();
}

void AppWindow::appendCalibrationUwb2Feedback(const QString& line) {
  ensureCalibrationUwb2FeedbackDialog();

  if (calibrationUwb2FeedbackText_) {
    calibrationUwb2FeedbackText_->appendPlainText(line);
    if (calibrationUwb2FeedbackText_->verticalScrollBar()) {
      calibrationUwb2FeedbackText_->verticalScrollBar()->setValue(calibrationUwb2FeedbackText_->verticalScrollBar()->maximum());
    }
  }
}

void AppWindow::ensureCalibrationUwb2FeedbackDialog() {
  auto* feedbackDialog = calibrationUwb2FeedbackDialog_.data();
  if (feedbackDialog) return;

  feedbackDialog = new QDialog(this);
  feedbackDialog->setAttribute(Qt::WA_DeleteOnClose);
  feedbackDialog->setWindowTitle(QStringLiteral("标定结果反馈"));
  feedbackDialog->resize(760, 520);

  auto* layout = new QVBoxLayout(feedbackDialog);
  layout->setContentsMargins(12, 12, 12, 12);
  layout->setSpacing(10);

  auto* tip = new QLabel(QStringLiteral("这里显示 backend 计算并保存的标定结果。每个距离点收到第 3 组样本后先出结果，第 4/5 组继续更新同一行。"), feedbackDialog);
  tip->setWordWrap(true);
  layout->addWidget(tip);

  auto* table = new QTableWidget(feedbackDialog);
  table->setColumnCount(8);
  table->setHorizontalHeaderLabels(QStringList()
    << QStringLiteral("通道")
    << QStringLiteral("距离点")
    << QStringLiteral("UUID")
    << QStringLiteral("样本数")
    << QStringLiteral("实测测距")
    << QStringLiteral("offset")
    << QStringLiteral("final_dis (m)")
    << QStringLiteral("更新时间"));
  table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
  for (int column = 1; column < table->columnCount(); ++column) {
    table->horizontalHeader()->setSectionResizeMode(column, QHeaderView::Stretch);
  }
  table->verticalHeader()->setVisible(false);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setSelectionMode(QAbstractItemView::NoSelection);
  table->setFocusPolicy(Qt::NoFocus);
  calibrationUwb2FeedbackTable_ = table;
  layout->addWidget(table, 2);

  auto* text = new QPlainTextEdit(feedbackDialog);
  text->setReadOnly(true);
  calibrationUwb2FeedbackText_ = text;
  layout->addWidget(text, 1);

  auto* buttonRow = new QHBoxLayout();
  buttonRow->addStretch();
  auto* clearButton = new QPushButton(QStringLiteral("清空"), feedbackDialog);
  auto* closeButton = new QPushButton(QStringLiteral("关闭"), feedbackDialog);
  buttonRow->addWidget(clearButton);
  buttonRow->addWidget(closeButton);
  layout->addLayout(buttonRow);

  QObject::connect(clearButton, &QPushButton::clicked, feedbackDialog, [this]() {
    if (calibrationUwb2FeedbackText_) calibrationUwb2FeedbackText_->clear();
    if (calibrationUwb2FeedbackTable_) calibrationUwb2FeedbackTable_->setRowCount(0);
  });
  QObject::connect(closeButton, &QPushButton::clicked, feedbackDialog, &QDialog::close);
  QObject::connect(feedbackDialog, &QDialog::destroyed, this, [this]() {
    calibrationUwb2FeedbackDialog_ = nullptr;
    calibrationUwb2FeedbackTable_ = nullptr;
    calibrationUwb2FeedbackText_ = nullptr;
  });

  calibrationUwb2FeedbackDialog_ = feedbackDialog;
}

void AppWindow::setCalibrationUwb2SummaryRows(const QVector<QStringList>& rows) {
  ensureCalibrationUwb2FeedbackDialog();
  auto* feedbackDialog = calibrationUwb2FeedbackDialog_.data();
  auto* table = calibrationUwb2FeedbackTable_.data();
  if (!table) return;

  table->setRowCount(0);
  for (const QStringList& row : rows) {
    if (row.isEmpty()) continue;
    const int tableRow = table->rowCount();
    table->insertRow(tableRow);
    for (int column = 0; column < table->columnCount(); ++column) {
      const QString cellText = column < row.size() ? row[column] : QString();
      table->setItem(tableRow, column, new QTableWidgetItem(cellText));
    }
  }
  if (feedbackDialog && !feedbackDialog->isVisible()) feedbackDialog->show();
}

void AppWindow::clearCalibrationUwb2Feedback() {
  if (calibrationUwb2FeedbackText_) calibrationUwb2FeedbackText_->clear();
  if (calibrationUwb2FeedbackTable_) calibrationUwb2FeedbackTable_->setRowCount(0);
}

void AppWindow::ensureSyncTestTableDialog() {
  auto* dialog = syncTestDialog_.data();
  if (dialog) {
    if (!dialog->isVisible()) dialog->show();
    return;
  }

  dialog = new QDialog(this);
  dialog->setWindowTitle(QStringLiteral("SYNC_TEST 授时数据"));
  dialog->resize(1380, 680);
  dialog->setMinimumSize(980, 460);

  auto* layout = new QVBoxLayout(dialog);
  layout->setContentsMargins(12, 12, 12, 12);
  layout->setSpacing(9);

  auto* title = new QLabel(QStringLiteral("SYNC_TEST 授时数据（同一校正时间整秒内，每台设备一条记录视为同一组）"), dialog);
  QFont titleFont = title->font();
  titleFont.setPointSize(qMax(11, titleFont.pointSize() + 1));
  titleFont.setBold(true);
  title->setFont(titleFont);
  layout->addWidget(title);

  auto* summary = new QLabel(QStringLiteral("已记录 0 组 / 0 条设备数据"), dialog);
  summary->setStyleSheet(QStringLiteral("color:#49657F; padding-bottom:2px;"));
  syncTestSummaryLabel_ = summary;
  layout->addWidget(summary);

  auto* table = new QTableWidget(dialog);
  table->setColumnCount(7);
  table->setHorizontalHeaderLabels(QStringList()
    << QStringLiteral("序号")
    << QStringLiteral("UUID流水号（6位）")
    << QStringLiteral("本地时间 (us)")
    << QStringLiteral("偏移 (us)")
    << QStringLiteral("校正时间 (us)")
    << QStringLiteral("最近授时")
    << QStringLiteral("最近授时时间 (us)"));
  table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
  table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
  table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
  table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
  table->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
  table->horizontalHeader()->setSectionResizeMode(5, QHeaderView::ResizeToContents);
  table->horizontalHeader()->setSectionResizeMode(6, QHeaderView::Stretch);
  table->verticalHeader()->setVisible(false);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setSelectionBehavior(QAbstractItemView::SelectRows);
  table->setSelectionMode(QAbstractItemView::SingleSelection);
  table->setAlternatingRowColors(false);
  table->setSortingEnabled(false);
  table->setWordWrap(false);
  table->setStyleSheet(QStringLiteral(
    "QTableWidget{background:#FFFFFF;color:#17324D;gridline-color:#D8E2EC;alternate-background-color:#F6F9FC;}"
    "QTableWidget::item{padding:6px;}"
    "QTableWidget::item:selected{background:#DDEEFF;color:#17324D;}"
    "QHeaderView::section{background:#EAF2F9;color:#17324D;font-weight:600;padding:7px;border:0;border-right:1px solid #D1DDE8;border-bottom:1px solid #BCCDDD;}"));
  syncTestTable_ = table;
  layout->addWidget(table, 1);

  auto* buttonRow = new QHBoxLayout();
  buttonRow->addStretch();
  auto* exportButton = new QPushButton(QStringLiteral("导出 CSV"), dialog);
  auto* clearButton = new QPushButton(QStringLiteral("清空表格"), dialog);
  auto* closeButton = new QPushButton(QStringLiteral("关闭"), dialog);
  buttonRow->addWidget(exportButton);
  buttonRow->addWidget(clearButton);
  buttonRow->addWidget(closeButton);
  layout->addLayout(buttonRow);

  connect(exportButton, &QPushButton::clicked, dialog, [this]() { exportSyncTestTableCsv(); });
  connect(clearButton, &QPushButton::clicked, dialog, [this, dialog]() {
    if (QMessageBox::question(dialog,
                              QStringLiteral("清空 SYNC_TEST 数据"),
                              QStringLiteral("确定清空当前表格中的全部授时数据吗？导出前清空将无法恢复。"),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) == QMessageBox::Yes) {
      clearSyncTestTable();
    }
  });
  connect(closeButton, &QPushButton::clicked, dialog, &QDialog::close);
  connect(dialog, &QDialog::destroyed, this, [this]() {
    syncTestDialog_ = nullptr;
    syncTestTable_ = nullptr;
    syncTestSummaryLabel_ = nullptr;
    syncTestGroupNumberBySecond_.clear();
    syncTestNextOrdinalBySecond_.clear();
    syncTestRowByGroupDevice_.clear();
    syncTestNextGroupNumber_ = 1;
  });

  syncTestDialog_ = dialog;
  dialog->show();
}

void AppWindow::appendSyncTestSample(const QJsonObject& data, const QString& sourceName) {
  {
  // SYNC_TEST is logged in the main status area and persisted automatically;
  // it intentionally does not open a secondary table window.
  const auto integerText = [&data](const QString& key) {
    const QJsonValue value = data.value(key);
    if (value.isString()) return value.toString().trimmed();
    if (value.isDouble()) return QString::number(value.toDouble(), 'f', 0);
    return QStringLiteral("-");
  };
  const QString ip = data.value(QStringLiteral("ip")).toString().trimmed();
  QString uuid6 = normalizeUuid6(data.value(QStringLiteral("uuid6")).toString());
  if (uuid6.size() != 6) uuid6 = normalizeUuid6(data.value(QStringLiteral("device")).toString());
  if (uuid6.size() != 6) uuid6 = normalizeUuid6(ip_uuid_suffix_.value(ip));
  if (uuid6.size() != 6) uuid6 = QStringLiteral("------");

  const QString csvPath = QDir(QCoreApplication::applicationDirPath())
    .filePath(QStringLiteral("xls/SYNC_TEST.csv"));
  QDir().mkpath(QFileInfo(csvPath).absolutePath());

  // Preserve every device report.  Do not group by corrected second and do
  // not deduplicate repeated reports from the same device.
  if (!syncTestSequenceInitialized_) {
    quint64 existingRows = 0;
    QFile existing(csvPath);
    if (existing.open(QIODevice::ReadOnly | QIODevice::Text)) {
      QTextStream in(&existing);
      in.setEncoding(QStringConverter::Utf8);
      bool headerSkipped = false;
      while (!in.atEnd()) {
        const QString line = in.readLine().trimmed();
        if (line.isEmpty()) continue;
        if (!headerSkipped) {
          headerSkipped = true;
          continue;
        }
        ++existingRows;
      }
    }
    syncTestNextSequence_ = existingRows + 1;
    syncTestSequenceInitialized_ = true;
  }

  const quint64 sequence = syncTestNextSequence_;
  QFile csv(csvPath);
  const bool needsHeader = !QFileInfo::exists(csvPath) || QFileInfo(csvPath).size() == 0;
  if (csv.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
    QTextStream out(&csv);
    out.setEncoding(QStringConverter::Utf8);
    if (needsHeader) {
      out << QChar(0xFEFF)
          << QStringLiteral("序号,UUID流水号（6位）,本地时间 (us),偏移 (us),校正时间 (us),最近授时,最近授时时间 (us)\n");
    }
    const auto csvCell = [](QString value) {
      value.replace(QLatin1Char('"'), QStringLiteral("\"\""));
      return QStringLiteral("\"%1\"").arg(value);
    };
    const QStringList cells{
      QString::number(sequence),
      uuid6,
      integerText(QStringLiteral("device_time_us")),
      integerText(QStringLiteral("time_offset_us")),
      integerText(QStringLiteral("corrected_time_us")),
      sourceName,
      integerText(QStringLiteral("last_sync_time_us"))
    };
    QStringList escaped;
    for (const QString& cell : cells) escaped << csvCell(cell);
    out << escaped.join(QLatin1Char(',')) << QLatin1Char('\n');
    csv.close();
    ++syncTestNextSequence_;
    syncTestCsvInitialized_ = true;
    if (!syncTestCsvPathLogged_) {
      appendLog(QStringLiteral("[SYNC_TEST] 授时数据逐行自动保存：%1").arg(csvPath));
      syncTestCsvPathLogged_ = true;
    }
  } else {
    appendLog(QStringLiteral("[SYNC_TEST] CSV 写入失败：%1").arg(csvPath));
  }

  const QString logLine = QStringLiteral("[SYNC_TEST] 第%1行 | %2 | 本地时间=%3 us | 偏移=%4 us | 校正时间=%5 us | 最近授时=%6 | 最近授时时间=%7 us")
    .arg(sequence).arg(uuid6)
    .arg(integerText(QStringLiteral("device_time_us")))
    .arg(integerText(QStringLiteral("time_offset_us")))
    .arg(integerText(QStringLiteral("corrected_time_us")))
    .arg(sourceName)
    .arg(integerText(QStringLiteral("last_sync_time_us")));
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(logLine);
  else appendLog(logLine);
  return;
  }

  ensureSyncTestTableDialog();
  auto* table = syncTestTable_.data();
  if (!table) return;

  const auto integerText = [&data](const QString& key) {
    const QJsonValue value = data.value(key);
    if (value.isString()) return value.toString().trimmed();
    if (value.isDouble()) return QString::number(value.toDouble(), 'f', 0);
    return QStringLiteral("-");
  };

  const QString ip = data.value(QStringLiteral("ip")).toString().trimmed();
  QString uuid6 = normalizeUuid6(data.value(QStringLiteral("uuid6")).toString());
  if (uuid6.size() != 6) uuid6 = normalizeUuid6(data.value(QStringLiteral("device")).toString());
  if (uuid6.size() != 6) uuid6 = normalizeUuid6(ip_uuid_suffix_.value(ip));
  const QString deviceKey = uuid6.size() == 6 ? uuid6 : (ip.isEmpty() ? QStringLiteral("unknown") : ip);
  if (uuid6.size() != 6) uuid6 = QStringLiteral("------");

  bool groupOk = false;
  qint64 groupSecond = integerText(QStringLiteral("sample_group_second")).toLongLong(&groupOk);
  if (!groupOk) {
    bool correctedOk = false;
    const qint64 correctedTimeUs = integerText(QStringLiteral("corrected_time_us")).toLongLong(&correctedOk);
    groupSecond = correctedOk ? correctedTimeUs / 1000000LL
                              : QDateTime::currentMSecsSinceEpoch() / 1000LL;
  }

  int groupNumber = syncTestGroupNumberBySecond_.value(groupSecond, 0);
  if (groupNumber <= 0) {
    groupNumber = syncTestNextGroupNumber_++;
    syncTestGroupNumberBySecond_.insert(groupSecond, groupNumber);
    syncTestNextOrdinalBySecond_.insert(groupSecond, 1);

    // Insert a compact blank separator before every group except the first one.
    // It is display-only and is skipped when exporting CSV.
    if (!syncTestRowByGroupDevice_.isEmpty()) {
      const int separatorRow = table->rowCount();
      table->insertRow(separatorRow);
      table->setSpan(separatorRow, 0, 1, table->columnCount());
      auto* separatorItem = new QTableWidgetItem();
      separatorItem->setData(Qt::UserRole, true);
      separatorItem->setFlags(Qt::NoItemFlags);
      separatorItem->setBackground(QColor(QStringLiteral("#DCE7F0")));
      table->setItem(separatorRow, 0, separatorItem);
      table->setRowHeight(separatorRow, 10);
    }
  }

  const QString rowKey = QStringLiteral("%1|%2").arg(groupSecond).arg(deviceKey);
  int row = syncTestRowByGroupDevice_.value(rowKey, -1);
  int deviceOrdinal = 0;
  if (row < 0 || row >= table->rowCount()) {
    row = table->rowCount();
    table->insertRow(row);
    syncTestRowByGroupDevice_.insert(rowKey, row);
    deviceOrdinal = syncTestNextOrdinalBySecond_.value(groupSecond, 1);
    syncTestNextOrdinalBySecond_.insert(groupSecond, deviceOrdinal + 1);
  } else if (auto* serialItem = table->item(row, 0)) {
    const QRegularExpressionMatch match = QRegularExpression(QStringLiteral("-(\\d+)$")).match(serialItem->text());
    if (match.hasMatch()) deviceOrdinal = match.captured(1).toInt();
  }
  if (deviceOrdinal <= 0) deviceOrdinal = 1;

  const QStringList cells{
    QStringLiteral("第%1组-%2").arg(groupNumber).arg(deviceOrdinal, 2, 10, QLatin1Char('0')),
    uuid6,
    integerText(QStringLiteral("device_time_us")),
    integerText(QStringLiteral("time_offset_us")),
    integerText(QStringLiteral("corrected_time_us")),
    sourceName,
    integerText(QStringLiteral("last_sync_time_us"))
  };
  const QColor groupColor = (groupNumber % 2 == 0) ? QColor(QStringLiteral("#F3F8FC"))
                                                    : QColor(QStringLiteral("#FFFFFF"));
  for (int column = 0; column < table->columnCount(); ++column) {
    auto* item = table->item(row, column);
    if (!item) {
      item = new QTableWidgetItem();
      table->setItem(row, column, item);
    }
    item->setText(cells.value(column));
    item->setBackground(groupColor);
    item->setTextAlignment(column == 5 ? (Qt::AlignLeft | Qt::AlignVCenter)
                                       : (Qt::AlignHCenter | Qt::AlignVCenter));
  }
  table->scrollToBottom();
  if (syncTestSummaryLabel_) {
    syncTestSummaryLabel_->setText(QStringLiteral("已记录 %1 组 / %2 条设备数据；同组同设备重复上报时更新原行")
      .arg(syncTestGroupNumberBySecond_.size())
      .arg(syncTestRowByGroupDevice_.size()));
  }
}

void AppWindow::exportSyncTestTableCsv() {
  auto* table = syncTestTable_.data();
  if (!table || table->rowCount() <= 0) {
    QMessageBox::information(syncTestDialog_.data(), QStringLiteral("导出 SYNC_TEST 数据"), QStringLiteral("当前没有可导出的授时数据。"));
    return;
  }
  const QString defaultName = QDir::home().filePath(
    QStringLiteral("SYNC_TEST_%1.csv").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"))));
  const QString path = QFileDialog::getSaveFileName(syncTestDialog_.data(),
                                                     QStringLiteral("导出 SYNC_TEST 授时数据"),
                                                     defaultName,
                                                     QStringLiteral("CSV 文件 (*.csv);;所有文件 (*.*)"));
  if (path.isEmpty()) return;
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
    QMessageBox::warning(syncTestDialog_.data(), QStringLiteral("导出失败"), QStringLiteral("无法写入文件：%1").arg(path));
    return;
  }
  QTextStream out(&file);
  out.setEncoding(QStringConverter::Utf8);
  out << QChar(0xFEFF);
  const auto csvCell = [](QString value) {
    value.replace(QLatin1Char('"'), QStringLiteral("\"\""));
    return QStringLiteral("\"%1\"").arg(value);
  };
  QStringList header;
  for (int column = 0; column < table->columnCount(); ++column) {
    header << csvCell(table->horizontalHeaderItem(column)->text());
  }
  out << header.join(QLatin1Char(',')) << QLatin1Char('\n');
  int exportedRows = 0;
  for (int row = 0; row < table->rowCount(); ++row) {
    const auto* firstItem = table->item(row, 0);
    if (firstItem && firstItem->data(Qt::UserRole).toBool()) continue;
    QStringList fields;
    for (int column = 0; column < table->columnCount(); ++column) {
      fields << csvCell(table->item(row, column) ? table->item(row, column)->text() : QString());
    }
    out << fields.join(QLatin1Char(',')) << QLatin1Char('\n');
    ++exportedRows;
  }
  file.close();
  QMessageBox::information(syncTestDialog_.data(), QStringLiteral("导出完成"), QStringLiteral("已导出 %1 条数据：\n%2")
    .arg(exportedRows).arg(path));
}

void AppWindow::clearSyncTestTable() {
  if (syncTestTable_) syncTestTable_->setRowCount(0);
  syncTestGroupNumberBySecond_.clear();
  syncTestNextOrdinalBySecond_.clear();
  syncTestRowByGroupDevice_.clear();
  syncTestNextGroupNumber_ = 1;
  if (syncTestSummaryLabel_) syncTestSummaryLabel_->setText(QStringLiteral("已记录 0 组 / 0 条设备数据"));
}

bool AppWindow::isUwbRxErrorAlarm(const QJsonObject& data) const {
  QString rawKey = data.value("raw_key").toString().trimmed().toUpper();
  rawKey.replace(QLatin1Char('_'), QLatin1Char(' '));
  const QString message = data.value("message").toString().trimmed();
  return rawKey == QStringLiteral("UWB 0")
    || message.contains(QStringLiteral("uwb接收错误"), Qt::CaseInsensitive)
    || message.contains(QStringLiteral("rx接收错误"), Qt::CaseInsensitive);
}

void AppWindow::beginSingleUwbMeasureWait(const QString& hostIp,
                                          const QString& hostUuid,
                                          const QString& slaveIp,
                                          const QString& slaveUuid) {
  singleUwbMeasureWait_.active = true;
  singleUwbMeasureWait_.hostIp = normalizeDeviceKey(hostIp);
  singleUwbMeasureWait_.hostUuid = normalizeUuid6(hostUuid);
  singleUwbMeasureWait_.slaveIp = normalizeDeviceKey(slaveIp);
  singleUwbMeasureWait_.slaveUuid = normalizeUuid6(slaveUuid);
  singleUwbMeasureWait_.feedbackCmd.clear();
  singleUwbMeasureWait_.feedbackMessage.clear();
}

void AppWindow::clearSingleUwbMeasureWait() {
  singleUwbMeasureWait_ = SingleUwbMeasureWaitContext{};
}

void AppWindow::handleSingleUwbMeasureFeedback(const QJsonObject& data) {
  if (!singleUwbMeasureWait_.active) return;

  const QString ip = normalizeDeviceKey(data.value("ip").toString());
  const QString cmd = data.value("cmd").toString().trimmed().toUpper();
  if (ip.isEmpty() || cmd.isEmpty()) return;

  QString message;
  if (cmd == QStringLiteral("ERR0")) {
    if (ip != singleUwbMeasureWait_.slaveIp) return;
    const QString disp = singleUwbMeasureWait_.slaveUuid.isEmpty() ? ip : singleUwbMeasureWait_.slaveUuid;
    message = QStringLiteral("从机 %1 发送内容：此次测距失败").arg(disp);
  } else if (cmd == QStringLiteral("END0")) {
    if (ip != singleUwbMeasureWait_.hostIp) return;
    return;
  } else if (cmd == QStringLiteral("ERR1")) {
    if (ip != singleUwbMeasureWait_.hostIp) return;
    const QString disp = singleUwbMeasureWait_.hostUuid.isEmpty() ? ip : singleUwbMeasureWait_.hostUuid;
    message = QStringLiteral("主机 %1 发送内容：此次测距失败").arg(disp);
  } else {
    return;
  }

  singleUwbMeasureWait_.feedbackCmd = cmd;
  singleUwbMeasureWait_.feedbackMessage = message;
  if (uwbWaitLoop_) uwbWaitLoop_->quit();
}

bool AppWindow::takeSingleUwbMeasureFeedback(QString* reason) {
  if (!singleUwbMeasureWait_.active || singleUwbMeasureWait_.feedbackCmd.isEmpty()) return false;
  if (reason) *reason = singleUwbMeasureWait_.feedbackMessage;
  clearSingleUwbMeasureWait();
  return true;
}

bool AppWindow::waitForSingleUwbCommandResponse(const QString& requestId,
                                                int timeoutMs,
                                                qint64* receivedMs,
                                                QString* errorMessage) {
  auto consumeResponse = [this, &requestId, receivedMs, errorMessage]() -> int {
    auto it = pendingSingleUwbCommandResponses_.find(requestId);
    if (it == pendingSingleUwbCommandResponses_.end() || !it->ready) return 0;
    if (receivedMs) *receivedMs = it->receivedMs;
    if (errorMessage) *errorMessage = it->errorMessage;
    const bool ok = it->ok;
    pendingSingleUwbCommandResponses_.erase(it);
    return ok ? 1 : -1;
  };

  const int immediate = consumeResponse();
  if (immediate != 0) return immediate > 0;

  QEventLoop loop;
  QTimer timeoutTimer;
  bool timedOut = false;
  timeoutTimer.setSingleShot(true);
  QObject::connect(&timeoutTimer, &QTimer::timeout, &loop, [&loop, &timedOut]() {
    timedOut = true;
    loop.quit();
  });
  timeoutTimer.start(timeoutMs);

  while (!timedOut) {
    uwbWaitLoop_ = &loop;
    loop.exec();
    if (uwbWaitLoop_ == &loop) uwbWaitLoop_ = nullptr;
    const int state = consumeResponse();
    if (state != 0) return state > 0;
  }

  if (uwbWaitLoop_ == &loop) uwbWaitLoop_ = nullptr;
  pendingSingleUwbCommandResponses_.remove(requestId);
  if (errorMessage) *errorMessage = QStringLiteral("等待 backend 响应超时");
  return false;
}

void AppWindow::clearAutoUwbRetryContexts() {
  uwbAutoRetryContexts_.clear();
}

void AppWindow::markUwbDeviceRestart(const QString& ip) {
  if (ip.isEmpty()) return;
  uwbDeviceEpochs_[ip] = currentUwbDeviceEpoch(ip) + 1;
  if (uwbWaitLoop_) uwbWaitLoop_->quit();
}

int AppWindow::currentUwbDeviceEpoch(const QString& ip) const {
  return uwbDeviceEpochs_.value(ip, 0);
}

void AppWindow::handleAutoUwbCmdError(const QJsonObject& data) {
  if (!isUwbRxErrorAlarm(data)) return;

  const QString alarmIp = data.value("ip").toString();
  auto it = uwbAutoRetryContexts_.end();
  for (auto ctxIt = uwbAutoRetryContexts_.begin(); ctxIt != uwbAutoRetryContexts_.end(); ++ctxIt) {
    if (!ctxIt->active || ctxIt->terminalFailure) continue;
    if (ctxIt.key() == alarmIp
      || ctxIt->pollIp == alarmIp
      || ctxIt->responderIp == alarmIp
      || ctxIt->resultIp == alarmIp) {
      it = ctxIt;
      break;
    }
  }
  if (it == uwbAutoRetryContexts_.end()) return;

  const int nextFailureCount = it->failureCount + 1;
  it->active = false;
  it->resendScheduled = false;
  it->alarmRetryUsed = true;
  if (nextFailureCount >= it->maxFailureCount) {
    it->terminalFailure = true;
    it->terminalReason = QStringLiteral("测距过程中累计失败已达%1次，停止继续重试")
      .arg(it->maxFailureCount);
  } else {
    it->terminalReason = QStringLiteral("收到 ERR0/UWB0 告警，本次测距尝试失败，将按完整流程重试");
  }

  appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 第%1轮 第%2组 poll=%3 resp=%4 收到 ERR0/UWB0 告警，当前尝试终止")
    .arg(it->round)
    .arg(it->group)
    .arg(it->pollUuid.isEmpty() ? it->targetUuid : it->pollUuid)
    .arg(it->responderUuid.isEmpty() ? it->senderUuid : it->responderUuid));
  if (uwbWaitLoop_) uwbWaitLoop_->quit();
}

void AppWindow::handleAutoUwbMeasureFeedback(const QJsonObject& data) {
  const QString feedbackIp = normalizeDeviceKey(data.value("ip").toString());
  const QString cmd = data.value("cmd").toString().trimmed().toUpper();
  if (feedbackIp.isEmpty() || cmd.isEmpty()) return;

  auto it = uwbAutoRetryContexts_.end();
  for (auto ctxIt = uwbAutoRetryContexts_.begin(); ctxIt != uwbAutoRetryContexts_.end(); ++ctxIt) {
    if (!ctxIt->active || ctxIt->terminalFailure) continue;
    if (cmd == QStringLiteral("ERR0") && ctxIt->responderIp == feedbackIp) {
      it = ctxIt;
      break;
    }
    if ((cmd == QStringLiteral("END0") || cmd == QStringLiteral("ERR1")) && ctxIt->pollIp == feedbackIp) {
      it = ctxIt;
      break;
    }
  }
  if (it == uwbAutoRetryContexts_.end()) return;

  QString message;
  if (cmd == QStringLiteral("ERR0")) {
    const QString disp = it->responderUuid.isEmpty() ? feedbackIp : it->responderUuid;
    message = QStringLiteral("从机 %1 发送内容：此次测距失败").arg(disp);
  } else if (cmd == QStringLiteral("END0")) {
    return;
  } else if (cmd == QStringLiteral("ERR1")) {
    const QString disp = it->pollUuid.isEmpty() ? feedbackIp : it->pollUuid;
    message = QStringLiteral("主机 %1 发送内容：此次测距失败").arg(disp);
  } else {
    return;
  }

  it->feedbackCmd = cmd;
  it->feedbackMessage = message;
  it->active = false;
  it->terminalReason = message;
  appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 第%1轮 第%2组 poll=%3 resp=%4 收到%5，当前尝试终止")
    .arg(it->round)
    .arg(it->group)
    .arg(it->pollUuid.isEmpty() ? it->targetUuid : it->pollUuid)
    .arg(it->responderUuid.isEmpty() ? it->senderUuid : it->responderUuid)
    .arg(cmd));
  if (uwbWaitLoop_) uwbWaitLoop_->quit();
}

bool AppWindow::waitForActiveAutoUwbResult(const QString& senderIp, quint32 targetAddr, double* distanceOut,
                                           QString* reason, qint64* navigationReceivedMs) {
  double distance = -100.0;
  constexpr qint64 kUwbActiveWaitSliceMs = 20;

  while (true) {
    if (takeCachedUwbResult(senderIp, targetAddr, &distance, nullptr, nullptr, navigationReceivedMs)) {
      if (distanceOut) *distanceOut = distance;
      QString invalidReason;
      if (!isAcceptableUwbDistance(distance, &invalidReason)) {
        if (reason) *reason = invalidReason;
        return false;
      }
      return true;
    }

    if (uwbAutoCancelled_) {
      if (distanceOut) *distanceOut = distance;
      if (reason) *reason = QStringLiteral("用户取消");
      return false;
    }

    auto it = uwbAutoRetryContexts_.find(senderIp);
    if (it != uwbAutoRetryContexts_.end() && it->terminalFailure) {
      if (distanceOut) *distanceOut = distance;
      if (reason) {
        *reason = it->terminalReason.isEmpty()
          ? QStringLiteral("测距过程中累计失败次数已达上限")
          : it->terminalReason;
      }
      return false;
    }

    if (it != uwbAutoRetryContexts_.end() && !it->active && !it->terminalReason.isEmpty()) {
      if (distanceOut) *distanceOut = distance;
      if (reason) *reason = it->terminalReason;
      return false;
    }

    if (it != uwbAutoRetryContexts_.end() && !it->feedbackCmd.isEmpty()) {
      if (distanceOut) *distanceOut = distance;
      if (reason) *reason = it->feedbackMessage.isEmpty() ? it->terminalReason : it->feedbackMessage;
      return false;
    }

    if (it == uwbAutoRetryContexts_.end() || !it->active || it->targetAddr != targetAddr) {
      if (distanceOut) *distanceOut = distance;
      if (reason) *reason = QStringLiteral("测距任务上下文已失效");
      return false;
    }

    const QString resultIp = it->resultIp.isEmpty() ? it->senderIp : it->resultIp;
    const quint32 resultTargetAddr = it->resultTargetAddr == 0 ? targetAddr : it->resultTargetAddr;
    if (!resultIp.isEmpty() && resultIp != senderIp) {
      if (takeCachedUwbResult(resultIp, resultTargetAddr, &distance, nullptr, nullptr, navigationReceivedMs)) {
        if (distanceOut) *distanceOut = distance;
        QString invalidReason;
        if (!isAcceptableUwbDistance(distance, &invalidReason)) {
          if (reason) *reason = invalidReason;
          return false;
        }
        return true;
      }
    }

    const qint64 remainingMs = it->deadlineMs - QDateTime::currentMSecsSinceEpoch();
    if (remainingMs <= 0) {
      if (distanceOut) *distanceOut = distance;
      if (reason) *reason = QStringLiteral("等待测距结果超时");
      return false;
    }

    QEventLoop loop;
    uwbWaitLoop_ = &loop;
    QTimer::singleShot(static_cast<int>(std::min<qint64>(remainingMs, kUwbActiveWaitSliceMs)), &loop, &QEventLoop::quit);
    loop.exec();
    if (uwbWaitLoop_ == &loop) uwbWaitLoop_ = nullptr;
  }
}

QVector<AppWindow::AutoUwbScheduleItem> AppWindow::buildSequentialAutoUwbSchedule(int deviceCount) const {
  QVector<AutoUwbScheduleItem> schedule;
  if (deviceCount < 2) return schedule;

  int groupIndex = 0;
  for (int senderIndex = 0; senderIndex < deviceCount; ++senderIndex) {
    for (int targetIndex = senderIndex + 1; targetIndex < deviceCount; ++targetIndex) {
      AutoUwbScheduleItem item;
      item.round = 1;
      item.group = ++groupIndex;
      item.senderIndex = senderIndex;
      item.targetIndex = targetIndex;
      schedule.push_back(item);
    }
  }

  return schedule;
}

QVector<AppWindow::AutoUwbScheduleItem> AppWindow::buildAnchoredAutoUwbSchedule(int anchorIndex,
                                                                                 const QVector<int>& stationTargetIndices,
                                                                                 const QVector<int>& randomTargetIndices,
                                                                                 int randomTargetsPerRound) const {
  QVector<AutoUwbScheduleItem> schedule;
  if (anchorIndex < 0) return schedule;

  int groupIndex = 0;
  auto appendTargets = [anchorIndex, &schedule, &groupIndex](const QVector<int>& targetIndices, int round) {
    for (int targetIndex : targetIndices) {
      if (targetIndex < 0 || targetIndex == anchorIndex) continue;
      AutoUwbScheduleItem item;
      item.round = round;
      item.group = ++groupIndex;
      item.senderIndex = anchorIndex;
      item.targetIndex = targetIndex;
      schedule.push_back(item);
    }
  };

  appendTargets(stationTargetIndices, 1);
  const int safeBatchSize = std::max(1, randomTargetsPerRound);
  int round = stationTargetIndices.isEmpty() ? 1 : 2;
  for (int offset = 0; offset < randomTargetIndices.size(); offset += safeBatchSize, ++round) {
    appendTargets(randomTargetIndices.mid(offset, safeBatchSize), round);
  }
  return schedule;
}

bool AppWindow::waitForUwbResult(const QString& senderIp,
                                 quint32 targetAddr,
                                 int timeoutMs,
                                 double* distanceOut,
                                 QString* reason,
                                 qint64* backendEventMs,
                                 qint64* uiReceivedMs) {
  double distance = -100.0;
  qint64 cachedBackendEventMs = 0;
  qint64 cachedUiReceivedMs = 0;
  auto consumeMeasureFeedback = [this, reason, distanceOut, &distance]() -> bool {
    if (!takeSingleUwbMeasureFeedback(reason)) return false;
    if (distanceOut) *distanceOut = distance;
    return true;
  };

  bool received = takeCachedUwbResult(senderIp, targetAddr, &distance, &cachedBackendEventMs, &cachedUiReceivedMs);
  if (!received && consumeMeasureFeedback()) return false;
  bool timedOut = false;

  if (!received){
    QEventLoop loop;
    uwbWaitLoop_ = &loop;

    QTimer timeoutTimer;
    timeoutTimer.setSingleShot(true);
    QObject::connect(&timeoutTimer, &QTimer::timeout, &loop, [&loop, &timedOut]() {
      timedOut = true;
      loop.quit();
    });
    timeoutTimer.start(timeoutMs);

    while (!uwbAutoCancelled_ && !timedOut){
      if (consumeMeasureFeedback()) {
        uwbWaitLoop_ = nullptr;
        return false;
      }
      if (takeCachedUwbResult(senderIp, targetAddr, &distance, &cachedBackendEventMs, &cachedUiReceivedMs)){
        received = true;
        break;
      }
      loop.exec();
    }

    uwbWaitLoop_ = nullptr;
  }

  const bool cancelled = uwbAutoCancelled_;

  if (distanceOut) *distanceOut = distance;
  if (backendEventMs) *backendEventMs = cachedBackendEventMs;
  if (uiReceivedMs) *uiReceivedMs = cachedUiReceivedMs;
  if (cancelled){
    clearSingleUwbMeasureWait();
    if (reason) *reason = QStringLiteral("用户取消");
    return false;
  }
  if (!received){
    clearSingleUwbMeasureWait();
    if (reason) *reason = QStringLiteral("发送测距指令后5秒内未收到反馈");
    return false;
  }
  clearSingleUwbMeasureWait();
  QString invalidReason;
  if (!isAcceptableUwbDistance(distance, &invalidReason)) {
    if (reason) *reason = invalidReason;
    return false;
  }
  return true;
}

void AppWindow::runAutoUwbRanging(const QVector<UwbDeviceEntry>& devices,
                                  quint16 flag,
                                  bool sendGroupsInParallel,
                                  bool skipResetBefore,
                                  bool skipResetAfter,
                                  const QVector<AutoUwbScheduleItem>& scheduleOverride,
                                  const QString& scheduleDescription,
                                  quint8 measureChannel,
                                  UwbAutoRunReport* reportOut,
                                  const std::function<void(int, const QString&)>& rangeFeedback,
                                  const UwbSerialPairControl* serialControl) {
  Q_UNUSED(flag);
  if (reportOut) *reportOut = UwbAutoRunReport();
  lastUwbAutoStateUpdatedMs_ = QDateTime::currentMSecsSinceEpoch();
  lastUwbAutoRequestArgs_ = QJsonObject{
    {QStringLiteral("measureChannel"), static_cast<int>(measureChannel)},
    {QStringLiteral("sendGroupsInParallel"), sendGroupsInParallel},
    {QStringLiteral("skipResetBefore"), skipResetBefore},
    {QStringLiteral("skipResetAfter"), skipResetAfter},
    {QStringLiteral("scheduleDescription"), scheduleDescription}
  };
  hasLastUwbAutoRunReport_ = false;
  lastUwbAutoRunReport_ = UwbAutoRunReport();
  if (devices.size() < 2){
    if (reportOut) {
      reportOut->selectedDeviceCount = devices.size();
      reportOut->measureChannel = measureChannel;
      reportOut->note = QStringLiteral("一键发送测距至少需要 2 台已获取 UUID 的在线设备。");
    }
    lastUwbAutoRunReport_.selectedDeviceCount = devices.size();
    lastUwbAutoRunReport_.measureChannel = measureChannel;
    lastUwbAutoRunReport_.note = QStringLiteral("一键发送测距至少需要 2 台已获取 UUID 的在线设备。");
    hasLastUwbAutoRunReport_ = true;
    showSafeWarning(this, QStringLiteral("设备数量不符"), QStringLiteral("一键发送测距至少需要 2 台已获取 UUID 的在线设备。"));
    return;
  }

  constexpr quint16 kResetFlag = 1;
  constexpr quint16 kPollFlag = 4;
  constexpr quint16 kRespFlag = 5;
  constexpr int kMaxUwbFailureCount = 3;
  constexpr int kMaxUwbAttempts = kMaxUwbFailureCount;
  // 单次测距实测约 300ms，这里只保留必要的发送节流，避免 UI 侧保守等待把单次任务拉长到接近 1s。
  constexpr int kGroupSendGapMs = 20;
  constexpr int kCommandGapMs = 20;
  constexpr int kResultTimeoutMs = 5000;

  const bool useCustomSchedule = !scheduleOverride.isEmpty();
  const QVector<AutoUwbScheduleItem> schedule = useCustomSchedule
    ? scheduleOverride
    : (sendGroupsInParallel ? buildParallelAutoUwbSchedule(devices) : buildSequentialAutoUwbSchedule(devices.size()));
  const QString effectiveDescription = scheduleDescription.isEmpty()
    ? (sendGroupsInParallel ? QStringLiteral("固定通道分组并发") : QStringLiteral("按组合顺序逐对测距"))
    : scheduleDescription;
  if (schedule.isEmpty()) {
    if (reportOut) {
      reportOut->selectedDeviceCount = devices.size();
      reportOut->sendGroupsInParallel = sendGroupsInParallel;
      reportOut->usedCustomSchedule = useCustomSchedule;
      reportOut->measureChannel = measureChannel;
      reportOut->scheduleDescription = effectiveDescription;
      reportOut->note = QStringLiteral("没有生成可执行的测距任务。");
    }
    return;
  }

  beginUwbViewRangeSession(QStringLiteral("自动测距：%1").arg(effectiveDescription));

  const int plannedRoundCount = schedule.constLast().round;
  const bool boundaryControlMode = useCustomSchedule && plannedRoundCount > 1;

  QElapsedTimer autoRunTimer;
  autoRunTimer.start();
  const auto autoRunStartedAtMs = std::make_shared<qint64>(QDateTime::currentMSecsSinceEpoch());

  if (!tunnelMeasuring_ && projectRoot_.isEmpty()) {
    std::vector<uint8_t> stopSamplingPacket(19, 0);
    stopSamplingPacket[0] = 'A'; stopSamplingPacket[1] = 'T'; stopSamplingPacket[2] = '+'; stopSamplingPacket[3] = 0x00;
    stopSamplingPacket[4] = 'D'; stopSamplingPacket[5] = 'A'; stopSamplingPacket[6] = 'T'; stopSamplingPacket[7] = 'A';
    stopSamplingPacket[16] = 'E'; stopSamplingPacket[17] = 'A'; stopSamplingPacket[18] = 'T';

    const QByteArray payload(reinterpret_cast<const char*>(stopSamplingPacket.data()), static_cast<int>(stopSamplingPacket.size()));
    QJsonObject params;
    params["channel"] = "sensors";
    params["payload"] = QString::fromLatin1(payload.toBase64());

    QJsonObject request;
    request["kind"] = "request";
    request["id"] = "ui-auto-uwb-stop-data-broadcast";
    request["action"] = "broadcast_raw";
    request["params"] = params;
    sendJson(request);

    const QString stopSamplingHex = QStringLiteral("41 54 2B 00 44 41 54 41 00 00 00 00 00 00 00 00 45 41 54");
    const QString message = QStringLiteral("[UWB_AUTO] 测距开始前，已请求后端向所有在线设备群发停止采样指令 AT+DATA 0。HEX=%1")
      .arg(stopSamplingHex);
    if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(message);
    else appendLog(message);
  }

  auto waitWhilePaused = [this, boundaryControlMode]() {
    if (boundaryControlMode) return;
    while (uwbAutoPaused_ && !uwbAutoCancelled_) {
      QEventLoop pauseLoop;
      QTimer::singleShot(100, &pauseLoop, &QEventLoop::quit);
      pauseLoop.exec();
    }
  };

  auto waitMs = [this, waitWhilePaused](int delayMs) {
    int remainingMs = delayMs;
    while (remainingMs > 0 && !uwbAutoCancelled_) {
      waitWhilePaused();
      if (uwbAutoCancelled_) return;
      const int sliceMs = std::min(remainingMs, 100);
      QEventLoop delayLoop;
      QTimer::singleShot(sliceMs, &delayLoop, &QEventLoop::quit);
      delayLoop.exec();
      remainingMs -= sliceMs;
    }
  };

  auto ensureSendingAllowed = [this, waitWhilePaused]() {
    waitWhilePaused();
    return !uwbAutoCancelled_;
  };

  auto waitAtRoundBoundary = [this, boundaryControlMode, plannedRoundCount](int completedRound) {
    if (!boundaryControlMode || completedRound <= 0 || completedRound >= plannedRoundCount) return !uwbAutoCancelled_;
    appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 第%1轮已完成，已到达轮间控制点。").arg(completedRound));
    if (uwbAutoStopAfterRoundRequested_) {
      uwbAutoCancelled_ = true;
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 已按用户要求在第%1轮结束后停止测距。").arg(completedRound));
      return false;
    }
    if (uwbAutoPaused_) {
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 已在第%1轮结束后暂停，点击继续后进入下一轮。").arg(completedRound));
    }
    while (uwbAutoPaused_ && !uwbAutoCancelled_ && !uwbAutoStopAfterRoundRequested_) {
      QEventLoop pauseLoop;
      QTimer::singleShot(100, &pauseLoop, &QEventLoop::quit);
      pauseLoop.exec();
    }
    if (uwbAutoStopAfterRoundRequested_) {
      uwbAutoCancelled_ = true;
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 已按用户要求在第%1轮结束后停止测距。").arg(completedRound));
      return false;
    }
    if (!uwbAutoCancelled_) {
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 继续执行第%1轮。").arg(completedRound + 1));
    }
    return !uwbAutoCancelled_;
  };

  struct RoundTaskState {
    AutoUwbScheduleItem scheduleItem;
    const UwbDeviceEntry* primarySender = nullptr;
    const UwbDeviceEntry* primaryTarget = nullptr;
    quint32 primarySenderAddr = 0;
    quint32 primaryTargetAddr = 0;
    const UwbDeviceEntry* sender = nullptr;
    const UwbDeviceEntry* target = nullptr;
    quint32 senderAddr = 0;
    quint32 targetAddr = 0;
    bool addressValid = false;
    bool success = false;
    bool sentThisAttempt = false;
    bool prepared = false;
    int slaveResetCount = 0;
    int failureCount = 0;
    bool retryLimitReached = false;
    double distance = -100.0;
    qint64 resultAtMs = 0;
    qint64 navigationReceivedMs = 0;
    QString finalSenderUuid;
    QString finalTargetUuid;
    QString lastSenderIp;
    quint32 lastTargetAddr = 0;
    QString lastReason;
    qint64 lastSendPhaseMs = 0;
    qint64 lastWaitPhaseMs = 0;
    qint64 lastCleanupPhaseMs = 0;
    bool reported = false;
  };

  struct FailedUwbPair {
    int round = 0;
    int group = 0;
    quint8 measureChannel = 0;
    QString senderIp;
    QString senderUuid;
    quint32 senderAddr = 0;
    QString targetIp;
    QString targetUuid;
    quint32 targetAddr = 0;
  };

  uwbAutoCancelled_ = false;
  uwbAutoStopAfterRoundRequested_ = false;
  uwbAutoBoundaryControlMode_ = boundaryControlMode;
  clearAutoUwbRetryContexts();
  auto* feedbackDialog = uwbAutoFeedbackDialog_.data();
  const QString preResetText = skipResetBefore ? QStringLiteral("已关闭测距前 reset") : QStringLiteral("每次尝试固定执行 reset AB");
  const QString postResetText = skipResetAfter ? QStringLiteral("已关闭测距后 reset") : QStringLiteral("测距完成后再双端 reset");
  if (!feedbackDialog) {
    feedbackDialog = new QDialog(this);
    feedbackDialog->setAttribute(Qt::WA_DeleteOnClose);
    feedbackDialog->setMinimumSize(680, 420);
    feedbackDialog->setModal(false);
    feedbackDialog->setWindowModality(Qt::NonModal);
    feedbackDialog->setWindowFlag(Qt::WindowCloseButtonHint, false);
    feedbackDialog->setWindowTitle(QStringLiteral("一键测距进度"));
    uwbAutoFeedbackDialog_ = feedbackDialog;
    QObject::connect(feedbackDialog, &QDialog::destroyed, this, [this]() {
      uwbAutoCancelled_ = true;
      uwbAutoPaused_ = false;
      uwbAutoBoundaryControlMode_ = false;
      uwbAutoStopAfterRoundRequested_ = false;
      clearAutoUwbRetryContexts();
      uwbAutoSessionActive_ = false;
      uwbAutoFeedbackDialog_ = nullptr;
      uwbAutoFeedbackLabel_ = nullptr;
      uwbAutoFeedbackText_ = nullptr;
      uwbAutoProgressTextLabel_ = nullptr;
      uwbAutoProgressBar_ = nullptr;
      uwbAutoSummaryTable_ = nullptr;
      uwbAutoResendFailedBtn_ = nullptr;
      uwbAutoPauseBtn_ = nullptr;
      uwbAutoCancelBtn_ = nullptr;
      uwbAutoCloseBtn_ = nullptr;
    });

    auto* feedbackLayout = new QVBoxLayout(feedbackDialog);
    auto* feedbackLabel = new QLabel(feedbackDialog);
    feedbackLabel->setWordWrap(true);
    feedbackLayout->addWidget(feedbackLabel);
    uwbAutoFeedbackLabel_ = feedbackLabel;

    auto* progressTextLabel = new QLabel(feedbackDialog);
    auto* progressBar = new QProgressBar(feedbackDialog);
    progressBar->setRange(0, 100);
    progressBar->setValue(0);
    progressBar->setTextVisible(true);
    feedbackLayout->addWidget(progressTextLabel);
    feedbackLayout->addWidget(progressBar);
    uwbAutoProgressTextLabel_ = progressTextLabel;
    uwbAutoProgressBar_ = progressBar;

    auto* contentRow = new QHBoxLayout();
    auto* feedbackText = new QPlainTextEdit(feedbackDialog);
    feedbackText->setReadOnly(true);
    contentRow->addWidget(feedbackText, 3);
    uwbAutoFeedbackText_ = feedbackText;

    auto* summaryTable = new QTableWidget(feedbackDialog);
    summaryTable->setColumnCount(4);
    summaryTable->setHorizontalHeaderLabels(QStringList()
      << QStringLiteral("任务号")
      << QStringLiteral("发送")
      << QStringLiteral("目标")
      << QStringLiteral("结果"));
    summaryTable->horizontalHeader()->setStretchLastSection(true);
    summaryTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    summaryTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    summaryTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    summaryTable->verticalHeader()->setVisible(false);
    summaryTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    summaryTable->setSelectionMode(QAbstractItemView::NoSelection);
    summaryTable->setFocusPolicy(Qt::NoFocus);
    summaryTable->setMinimumWidth(320);
    contentRow->addWidget(summaryTable, 2);
    feedbackLayout->addLayout(contentRow, 1);
    uwbAutoSummaryTable_ = summaryTable;

    auto* buttonRow = new QHBoxLayout();
    buttonRow->addStretch();
    auto* resendFailedBtn = new QPushButton(QStringLiteral("失败项一键补发"), feedbackDialog);
    auto* pauseBtn = new QPushButton(QStringLiteral("暂停"), feedbackDialog);
    auto* cancelBtn = new QPushButton(QStringLiteral("取消"), feedbackDialog);
    auto* closeBtn = new QPushButton(QStringLiteral("关闭"), feedbackDialog);
    buttonRow->addWidget(resendFailedBtn);
    buttonRow->addWidget(pauseBtn);
    buttonRow->addWidget(cancelBtn);
    buttonRow->addWidget(closeBtn);
    feedbackLayout->addLayout(buttonRow);
    uwbAutoResendFailedBtn_ = resendFailedBtn;
    uwbAutoPauseBtn_ = pauseBtn;
    uwbAutoCancelBtn_ = cancelBtn;
    uwbAutoCloseBtn_ = closeBtn;

    QObject::connect(cancelBtn, &QPushButton::clicked, this, [this]() {
      if (uwbAutoBoundaryControlMode_) {
        uwbAutoStopAfterRoundRequested_ = true;
        uwbAutoPaused_ = false;
        if (uwbAutoPauseBtn_) uwbAutoPauseBtn_->setText(QStringLiteral("暂停"));
        if (uwbAutoCancelBtn_) {
          uwbAutoCancelBtn_->setText(QStringLiteral("停止中"));
          uwbAutoCancelBtn_->setEnabled(false);
        }
        appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 已请求本轮结束后停止测距。"));
        return;
      }
      uwbAutoCancelled_ = true;
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 用户取消了一键测距"));
      if (uwbWaitLoop_) uwbWaitLoop_->quit();
    });
    QObject::connect(pauseBtn, &QPushButton::clicked, this, [this]() {
      uwbAutoPaused_ = !uwbAutoPaused_;
      if (uwbAutoPauseBtn_) {
        uwbAutoPauseBtn_->setText(uwbAutoPaused_ ? QStringLiteral("继续") : QStringLiteral("暂停"));
      }
      if (uwbAutoBoundaryControlMode_) {
        appendAutoUwbFeedback(uwbAutoPaused_
          ? QStringLiteral("[UWB_AUTO] 已请求本轮结束后暂停。")
          : QStringLiteral("[UWB_AUTO] 已恢复，下一轮将继续执行。"));
        return;
      }
      appendAutoUwbFeedback(uwbAutoPaused_
        ? QStringLiteral("[UWB_AUTO] 已暂停后续测距指令发送")
        : QStringLiteral("[UWB_AUTO] 已恢复测距指令发送"));
    });
    QObject::connect(closeBtn, &QPushButton::clicked, feedbackDialog, &QDialog::hide);
  }

  if (uwbAutoFeedbackLabel_) {
    uwbAutoFeedbackLabel_->setText(QStringLiteral("按两台一组显示测距结果。运行中可取消；%1，然后在 3 次重试内按 A->B、B->A、A->B 轮换主从方向发送测距指令；%2。任一环节累计失败 3 次即判定该组测距失败；同一发送端若连续 3 组失败，则本轮后续非基站任务自动跳过，但涉及基站的任务始终保留。")
      .arg(preResetText)
      .arg(postResetText));
  }
  if (uwbAutoFeedbackText_) uwbAutoFeedbackText_->clear();
  if (uwbAutoSummaryTable_) uwbAutoSummaryTable_->setRowCount(0);
  if (uwbAutoProgressBar_) {
    uwbAutoProgressBar_->setRange(0, 100);
    uwbAutoProgressBar_->setValue(0);
    uwbAutoProgressBar_->setTextVisible(true);
    uwbAutoProgressBar_->setStyleSheet(QString());
  }
  if (uwbAutoProgressTextLabel_) {
    uwbAutoProgressTextLabel_->clear();
    uwbAutoProgressTextLabel_->setStyleSheet(QString());
  }
  if (uwbAutoResendFailedBtn_) uwbAutoResendFailedBtn_->setEnabled(false);
  if (uwbAutoPauseBtn_) {
    uwbAutoPauseBtn_->setText(QStringLiteral("暂停"));
    uwbAutoPauseBtn_->setEnabled(true);
  }
  if (uwbAutoCancelBtn_) uwbAutoCancelBtn_->setEnabled(true);
  if (uwbAutoCancelBtn_) uwbAutoCancelBtn_->setText(QStringLiteral("取消"));
  if (uwbAutoCloseBtn_) uwbAutoCloseBtn_->setEnabled(false);

  uwbAutoPaused_ = false;
  uwbAutoSessionActive_ = true;
  const int currentUwbAutoSessionSerial = ++uwbAutoSessionSerial_;
  if (!tunnelMeasuring_ && !feedbackDialog->isVisible()) feedbackDialog->show();

  const QPointer<QDialog> feedbackDialogGuard(feedbackDialog);
  const QPointer<QPushButton> resendFailedBtnGuard(uwbAutoResendFailedBtn_);
  const QPointer<QPushButton> pauseBtnGuard(uwbAutoPauseBtn_);
  const QPointer<QPushButton> cancelBtnGuard(uwbAutoCancelBtn_);
  const QPointer<QPushButton> closeBtnGuard(uwbAutoCloseBtn_);

  const QPointer<QTableWidget> summaryTableGuard(uwbAutoSummaryTable_);
  auto appendSummary = [summaryTableGuard](int group, const QString& senderUuid, const QString& targetUuid, const QString& resultText) {
    static QElapsedTimer summaryUiThrottle;
    static bool summaryUiThrottleStarted = false;
    if (!summaryUiThrottleStarted) {
      summaryUiThrottle.start();
      summaryUiThrottleStarted = true;
    }

    auto* summaryTable = summaryTableGuard.data();
    if (!summaryTable) return;
    const int row = summaryTable->rowCount();
    summaryTable->insertRow(row);
    Q_UNUSED(group);
    summaryTable->setItem(row, 0, new QTableWidgetItem(QStringLiteral("第%1项").arg(row + 1)));
    summaryTable->setItem(row, 1, new QTableWidgetItem(senderUuid));
    summaryTable->setItem(row, 2, new QTableWidgetItem(targetUuid));
    summaryTable->setItem(row, 3, new QTableWidgetItem(resultText));
    summaryTable->scrollToBottom();
    if (summaryUiThrottle.elapsed() >= 80) {
      summaryTable->viewport()->update();
      qApp->processEvents();
      summaryUiThrottle.restart();
    }
  };

  const auto failedPairs = std::make_shared<QVector<FailedUwbPair>>();
  const auto retryRunning = std::make_shared<bool>(false);
  const auto completedTaskKeys = std::make_shared<QSet<QString>>();
  const auto successMeasureCount = std::make_shared<int>(0);
  const auto failedMeasureCount = std::make_shared<int>(0);
  const int totalTaskCount = schedule.size();
  const auto channelTaskCounts = std::make_shared<QHash<int, int>>();
  const auto completedChannelTaskCounts = std::make_shared<QHash<int, int>>();
  const int totalRoundCount = schedule.isEmpty() ? 0 : schedule.constLast().round;
  const auto totalTasksPerRound = std::make_shared<QHash<int, int>>();
  const auto completedTasksPerRound = std::make_shared<QHash<int, int>>();
  const auto completedRoundCount = std::make_shared<int>(0);
  const bool isHammerModeSession = scheduleDescription.startsWith(QStringLiteral("锤击模式："));
  QSet<int> scheduledDeviceIndices;
  for (const auto& item : schedule) {
    scheduledDeviceIndices.insert(item.senderIndex);
    scheduledDeviceIndices.insert(item.targetIndex);
    totalTasksPerRound->insert(item.round, totalTasksPerRound->value(item.round, 0) + 1);
    if (item.measureChannel > 0) {
      channelTaskCounts->insert(static_cast<int>(item.measureChannel), channelTaskCounts->value(static_cast<int>(item.measureChannel), 0) + 1);
    }
  }
  const int sessionDeviceCount = scheduledDeviceIndices.size();
  QSet<QString> stationUuidSet;
  for (const QString& rawStationUuid : uwbBaseStationUuids_) {
    const QString stationUuid = normalizeUuid6(rawStationUuid);
    if (stationUuid.size() == 6) stationUuidSet.insert(stationUuid);
  }

  QSet<int> stationDeviceIndices;
  for (int index = 0; index < devices.size(); ++index) {
    // A tunnel network schedule contains only anchors, including newly placed ones.
    if (!debugNetworkBatch_.isEmpty() || stationUuidSet.contains(normalizeUuid6(devices[index].uuid6))) {
      stationDeviceIndices.insert(index);
    }
  }
  const auto hammerMeasuredTargetUuids = std::make_shared<QSet<QString>>();
  if (isHammerModeSession) {
    for (const auto& item : schedule) {
      if (item.targetIndex < 0 || item.targetIndex >= devices.size()) continue;
      const QString targetUuid = normalizeUuid6(devices[item.targetIndex].uuid6);
      if (targetUuid.size() == 6) hammerMeasuredTargetUuids->insert(targetUuid);
    }
  }

  QHash<int, int> consecutiveSenderFailureCounts;
  QSet<int> skippedSenderIndices;

  enum class ProgressVisualState {
    Running,
    Completed,
    Warning,
  };

  const QPointer<QLabel> progressTextLabelGuard(uwbAutoProgressTextLabel_);
  const QPointer<QProgressBar> progressBarGuard(uwbAutoProgressBar_);
  auto setProgressVisualState = [progressBarGuard, progressTextLabelGuard](ProgressVisualState state) {
    auto* progressBar = progressBarGuard.data();
    auto* progressTextLabel = progressTextLabelGuard.data();
    QString chunkColor;
    switch (state) {
      case ProgressVisualState::Running:
        chunkColor = QStringLiteral("#2F80ED");
        break;
      case ProgressVisualState::Completed:
        chunkColor = QStringLiteral("#27AE60");
        break;
      case ProgressVisualState::Warning:
        chunkColor = QStringLiteral("#F2994A");
        break;
    }

    if (progressBar) {
      progressBar->setStyleSheet(QStringLiteral(
        "QProgressBar{border:1px solid #C9D3E0;border-radius:4px;background:#F5F7FA;text-align:center;color:#1F2937;}"
        "QProgressBar::chunk{background:%1;border-radius:4px;}"
      ).arg(chunkColor));
    }
    if (progressTextLabel) {
      progressTextLabel->setStyleSheet(QStringLiteral("QLabel{color:%1;font-weight:600;}").arg(chunkColor));
    }
  };

  auto formatProgressElapsed = [autoRunStartedAtMs]() {
    const qint64 elapsedMs = autoRunStartedAtMs
      ? std::max<qint64>(0, QDateTime::currentMSecsSinceEpoch() - *autoRunStartedAtMs)
      : 0;
    const qint64 totalSeconds = elapsedMs / 1000;
    const qint64 minutes = totalSeconds / 60;
    const qint64 seconds = totalSeconds % 60;
    return QStringLiteral("%1分%2秒").arg(minutes).arg(seconds);
  };

  auto updateMainProgress = [progressBarGuard, progressTextLabelGuard, totalTaskCount, totalRoundCount, sendGroupsInParallel, successMeasureCount, failedMeasureCount, completedRoundCount, formatProgressElapsed](int completedCount) {
    static QElapsedTimer progressUiThrottle;
    static bool progressUiThrottleStarted = false;
    if (!progressUiThrottleStarted) {
      progressUiThrottle.start();
      progressUiThrottleStarted = true;
    }

    auto* progressBar = progressBarGuard.data();
    auto* progressTextLabel = progressTextLabelGuard.data();
    const int safeCompleted = std::clamp(completedCount, 0, totalTaskCount);
    const int percent = (totalTaskCount <= 0)
      ? 100
      : static_cast<int>((safeCompleted * 100.0) / totalTaskCount + 0.5);
    if (progressBar) progressBar->setValue(percent);
    if (progressTextLabel) {
      const QString progressText = sendGroupsInParallel
        ? QStringLiteral("测距任务进度：%1/%2 (%3%)  完整轮次：%4/%5  成功：%6  失败：%7  耗时：%8")
            .arg(safeCompleted)
            .arg(totalTaskCount)
            .arg(percent)
            .arg(*completedRoundCount)
            .arg(totalRoundCount)
            .arg(*successMeasureCount)
            .arg(*failedMeasureCount)
            .arg(formatProgressElapsed())
        : QStringLiteral("测距任务进度：%1/%2 (%3%)  成功：%4  失败：%5  耗时：%6")
            .arg(safeCompleted)
            .arg(totalTaskCount)
            .arg(percent)
            .arg(*successMeasureCount)
            .arg(*failedMeasureCount)
            .arg(formatProgressElapsed());
      progressTextLabel->setText(progressText);
    }
    if (progressUiThrottle.elapsed() >= 80 || safeCompleted == totalTaskCount) {
      qApp->processEvents();
      progressUiThrottle.restart();
    }
  };

  auto markMainTaskCompleted = [completedTaskKeys, completedTasksPerRound, totalTasksPerRound, completedRoundCount, completedChannelTaskCounts, updateMainProgress](const AutoUwbScheduleItem& item) {
    const QString key = QStringLiteral("%1-%2").arg(item.round).arg(item.group);
    if (completedTaskKeys->contains(key)) return;
    completedTaskKeys->insert(key);
    const int completedInRound = completedTasksPerRound->value(item.round, 0) + 1;
    completedTasksPerRound->insert(item.round, completedInRound);
    if (completedInRound == totalTasksPerRound->value(item.round, 0)) {
      *completedRoundCount += 1;
    }
    if (item.measureChannel > 0) {
      const int channel = static_cast<int>(item.measureChannel);
      completedChannelTaskCounts->insert(channel, completedChannelTaskCounts->value(channel, 0) + 1);
    }
    updateMainProgress(completedTaskKeys->size());
  };

  auto describeParallelTask = [](const RoundTaskState& task) {
    const int channel = task.scheduleItem.measureChannel > 0 ? static_cast<int>(task.scheduleItem.measureChannel) : 0;
    const QString senderUuid = task.primarySender ? task.primarySender->uuid6 : task.finalSenderUuid;
    const QString targetUuid = task.primaryTarget ? task.primaryTarget->uuid6 : task.finalTargetUuid;
    return QStringLiteral("通道%1的%2和%3").arg(channel).arg(senderUuid).arg(targetUuid);
  };

  auto describeTaskTiming = [](const RoundTaskState& task) {
    return QStringLiteral("发送=%1ms，等待结果=%2ms，收尾=%3ms")
      .arg(task.lastSendPhaseMs)
      .arg(task.lastWaitPhaseMs)
      .arg(task.lastCleanupPhaseMs);
  };

  auto appendParallelChannelProgress = [this, channelTaskCounts, completedChannelTaskCounts](const AutoUwbScheduleItem& item) {
    if (item.measureChannel <= 0) return;
    const int channel = static_cast<int>(item.measureChannel);
    appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 通道%1进度：%2/%3")
      .arg(channel)
      .arg(completedChannelTaskCounts->value(channel, 0))
      .arg(channelTaskCounts->value(channel, 0)));
  };

  auto isStationDeviceIndex = [stationDeviceIndices](int deviceIndex) {
    return stationDeviceIndices.contains(deviceIndex);
  };

  auto taskInvolvesStation = [isStationDeviceIndex](const AutoUwbScheduleItem& item) {
    return isStationDeviceIndex(item.senderIndex) || isStationDeviceIndex(item.targetIndex);
  };

  auto noteSenderTaskOutcome = [this, &consecutiveSenderFailureCounts, &skippedSenderIndices, isStationDeviceIndex](const RoundTaskState& task, bool success) {
    const int senderIndex = task.scheduleItem.senderIndex;
    if (senderIndex < 0 || isStationDeviceIndex(senderIndex)) return;

    if (success) {
      consecutiveSenderFailureCounts.remove(senderIndex);
      return;
    }

    const int nextCount = consecutiveSenderFailureCounts.value(senderIndex, 0) + 1;
    consecutiveSenderFailureCounts.insert(senderIndex, nextCount);
    if (nextCount >= 3 && !skippedSenderIndices.contains(senderIndex)) {
      skippedSenderIndices.insert(senderIndex);
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 发送端 %1 已连续 %2 组测距失败，后续与非基站设备的测距任务将自动跳过；涉及基站的任务继续保留")
        .arg(task.primarySender ? task.primarySender->uuid6 : task.finalSenderUuid)
        .arg(nextCount));
    }
  };

  auto shouldSkipSenderTask = [&skippedSenderIndices, taskInvolvesStation](const RoundTaskState& task) {
    const int senderIndex = task.scheduleItem.senderIndex;
    return senderIndex >= 0
      && skippedSenderIndices.contains(senderIndex)
      && !taskInvolvesStation(task.scheduleItem);
  };

  setProgressVisualState(ProgressVisualState::Running);
  updateMainProgress(0);

  auto sameFailedPair = [](const FailedUwbPair& left, const FailedUwbPair& right) {
    return left.group == right.group
      && left.measureChannel == right.measureChannel
      && left.senderUuid == right.senderUuid
      && left.targetUuid == right.targetUuid;
  };

  auto updateRetryButtonState = [resendFailedBtnGuard, failedPairs, retryRunning]() {
    auto* resendFailedBtn = resendFailedBtnGuard.data();
    if (!resendFailedBtn) return;
    resendFailedBtn->setEnabled(!*retryRunning && !failedPairs->isEmpty());
  };

  auto upsertFailedPair = [failedPairs, sameFailedPair](const FailedUwbPair& pair) {
    for (auto& existing : *failedPairs) {
      if (sameFailedPair(existing, pair)) {
        existing = pair;
        return;
      }
    }
    failedPairs->push_back(pair);
  };

  auto removeFailedPair = [failedPairs, sameFailedPair](const FailedUwbPair& pair) {
    for (int index = 0; index < failedPairs->size(); ++index) {
      if (sameFailedPair(failedPairs->at(index), pair)) {
        failedPairs->removeAt(index);
        return;
      }
    }
  };

  auto makeFailedPair = [](const RoundTaskState& task) {
    FailedUwbPair pair;
    pair.round = task.scheduleItem.round;
    pair.group = task.scheduleItem.group;
    pair.measureChannel = task.scheduleItem.measureChannel;
    if (task.primarySender) {
      pair.senderIp = task.primarySender->ip;
      pair.senderUuid = task.primarySender->uuid6;
      pair.senderAddr = task.primarySenderAddr;
    }
    if (task.primaryTarget) {
      pair.targetIp = task.primaryTarget->ip;
      pair.targetUuid = task.primaryTarget->uuid6;
      pair.targetAddr = task.primaryTargetAddr;
    }
    return pair;
  };

  auto configureAttemptDirection = [](RoundTaskState& task, int attempt) {
    const bool swapDirection = (attempt % 2) == 0;
    task.sender = swapDirection ? task.primaryTarget : task.primarySender;
    task.target = swapDirection ? task.primarySender : task.primaryTarget;
    task.senderAddr = swapDirection ? task.primaryTargetAddr : task.primarySenderAddr;
    task.targetAddr = swapDirection ? task.primarySenderAddr : task.primaryTargetAddr;
    task.finalSenderUuid = task.sender ? task.sender->uuid6 : QString();
    task.finalTargetUuid = task.target ? task.target->uuid6 : QString();
  };

  auto finishRunUi = [this, pauseBtnGuard, cancelBtnGuard, closeBtnGuard, updateRetryButtonState, setProgressVisualState](ProgressVisualState state) {
    uwbAutoPaused_ = false;
    auto* pauseBtn = pauseBtnGuard.data();
    auto* cancelBtn = cancelBtnGuard.data();
    auto* closeBtn = closeBtnGuard.data();
    if (pauseBtn) {
      pauseBtn->setText(QStringLiteral("暂停"));
      pauseBtn->setEnabled(false);
    }
    if (cancelBtn) {
      cancelBtn->setText(QStringLiteral("取消"));
      cancelBtn->setEnabled(false);
    }
    if (closeBtn) closeBtn->setEnabled(true);
    setProgressVisualState(state);
    uwbAutoSessionActive_ = false;
    uwbAutoBoundaryControlMode_ = false;
    uwbAutoStopAfterRoundRequested_ = false;
    updateRetryButtonState();
  };

  QHash<int, double> tunnelRanges;
  QHash<int, qint64> tunnelRangeTimes;
  auto finalizeRunReport = [reportOut,
                            &tunnelRanges,
                            &tunnelRangeTimes,
                            &devices,
                            sendGroupsInParallel,
                            useCustomSchedule,
                            measureChannel,
                            effectiveDescription,
                            &autoRunTimer,
                            totalTaskCount,
                            totalRoundCount,
                            sessionDeviceCount,
                            successMeasureCount,
                            failedMeasureCount,
                            this](const QString& noteText = QString()) {
    UwbAutoRunReport finalizedReport;
    finalizedReport.started = true;
    finalizedReport.completed = !uwbAutoCancelled_;
    finalizedReport.cancelled = uwbAutoCancelled_;
    finalizedReport.sendGroupsInParallel = sendGroupsInParallel;
    finalizedReport.usedCustomSchedule = useCustomSchedule;
    finalizedReport.selectedDeviceCount = devices.size();
    finalizedReport.sessionDeviceCount = sessionDeviceCount;
    finalizedReport.totalTaskCount = totalTaskCount;
    finalizedReport.totalRoundCount = totalRoundCount;
    finalizedReport.successCount = *successMeasureCount;
    finalizedReport.rangesByGroup = tunnelRanges;
    finalizedReport.rangeTimeByGroup = tunnelRangeTimes;
    finalizedReport.failedCount = *failedMeasureCount;
    finalizedReport.measureChannel = measureChannel;
    finalizedReport.elapsedMs = autoRunTimer.elapsed();
    finalizedReport.scheduleDescription = effectiveDescription;
    finalizedReport.note = noteText;
    lastUwbAutoRunReport_ = finalizedReport;
    hasLastUwbAutoRunReport_ = true;
    lastUwbAutoStateUpdatedMs_ = QDateTime::currentMSecsSinceEpoch();
    if (!reportOut) return;
    *reportOut = finalizedReport;
  };

  auto preparePairBeforeMeasure = [](const QString&, const UwbDeviceEntry&, const UwbDeviceEntry&, QString*) {
    return true;
  };

  auto resetSlaveAfterFailure = [this, sendGroupsInParallel](const QString& label,
                                       const UwbDeviceEntry& slave,
                                       int resetIndex,
                                       QString* reason) {
    Q_UNUSED(reason);
    if (!sendGroupsInParallel) {
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] %1 第%2次失败后准备重新执行完整流程，resp=%3")
        .arg(label)
        .arg(resetIndex)
        .arg(slave.uuid6));
    }
    return true;
  };

  auto resetPairAfterMeasure = [this, waitMs, ensureSendingAllowed, kResetFlag, kCommandGapMs, skipResetAfter, sendGroupsInParallel](const QString& label,
                                                                           const UwbDeviceEntry& first,
                                                                           const UwbDeviceEntry& second,
                                                                           QString* reason) {
    if (skipResetAfter) {
      if (!sendGroupsInParallel) {
        appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] %1 已按设置跳过测距后双端 reset").arg(label));
      }
      return true;
    }
    if (!sendGroupsInParallel) {
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] %1 测距结束后执行双端 reset：%2、%3")
        .arg(label)
        .arg(first.uuid6)
        .arg(second.uuid6));
    }

    QString sendError;
    if (!ensureSendingAllowed()) {
      if (reason && reason->isEmpty()) *reason = QStringLiteral("用户取消");
      return false;
    }
    if (!sendUwbCommand(first.ip, first.uuid6, kResetFlag, &sendError)) {
      const QString msg = QStringLiteral("[UWB_AUTO] %1 收尾 reset %2 失败：%3")
        .arg(label)
        .arg(first.uuid6)
        .arg(sendError);
      appendAutoUwbFeedback(msg);
      if (reason && reason->isEmpty()) *reason = msg;
      return false;
    }
    waitMs(kCommandGapMs);

    if (!ensureSendingAllowed()) {
      if (reason && reason->isEmpty()) *reason = QStringLiteral("用户取消");
      return false;
    }
    if (!sendUwbCommand(second.ip, second.uuid6, kResetFlag, &sendError)) {
      const QString msg = QStringLiteral("[UWB_AUTO] %1 收尾 reset %2 失败：%3")
        .arg(label)
        .arg(second.uuid6)
        .arg(sendError);
      appendAutoUwbFeedback(msg);
      if (reason && reason->isEmpty()) *reason = msg;
      return false;
    }
    waitMs(kCommandGapMs);
    return true;
  };

  auto sendMeasureAttempt = [this, &rangeFeedback, waitMs, ensureSendingAllowed, kResetFlag, kRespFlag, kPollFlag, kCommandGapMs, kResultTimeoutMs, kMaxUwbFailureCount, kMaxUwbAttempts, configureAttemptDirection, skipResetBefore, sendGroupsInParallel, describeParallelTask](RoundTaskState& task,
                                                                                                                                   const QString& label,
                                                                                                                                   int attempt,
                                                                                                                                   quint8 currentMeasureChannel) {
    QElapsedTimer attemptSendTimer;
    attemptSendTimer.start();
    if (!ensureSendingAllowed()) {
      task.lastSendPhaseMs = attemptSendTimer.elapsed();
      task.lastReason = QStringLiteral("用户取消");
      return false;
    }
    configureAttemptDirection(task, attempt);
    task.lastReason.clear();
    task.sentThisAttempt = false;
    task.retryLimitReached = false;

    if (!task.sender || !task.target) {
      task.lastSendPhaseMs = attemptSendTimer.elapsed();
      task.lastReason = QStringLiteral("测距对象无效");
      return false;
    }

    const UwbDeviceEntry currentSender = resolveCurrentUwbDevice(*task.sender);
    const UwbDeviceEntry currentTarget = resolveCurrentUwbDevice(*task.target);
    task.lastSenderIp = currentSender.ip;
    task.lastTargetAddr = task.senderAddr;
    if (rangeFeedback) {
      rangeFeedback(task.scheduleItem.group,
                    QStringLiteral("配置测距 · 第 %1/%2 次").arg(attempt).arg(kMaxUwbAttempts));
    }

    auto failAttempt = [this, &task, label, attempt, &attemptSendTimer, kMaxUwbFailureCount, sendGroupsInParallel, describeParallelTask](const QString& reason) {
      task.lastSendPhaseMs = attemptSendTimer.elapsed();
      task.lastReason = reason;
      task.sentThisAttempt = false;
      task.failureCount = std::min(task.failureCount + 1, kMaxUwbFailureCount);
      task.retryLimitReached = task.failureCount >= kMaxUwbFailureCount;
      appendAutoUwbFeedback(sendGroupsInParallel
        ? QStringLiteral("[UWB_AUTO] %1 第%2次失败：%3（累计失败 %4/%5）")
            .arg(describeParallelTask(task))
            .arg(attempt)
            .arg(reason)
            .arg(task.failureCount)
            .arg(kMaxUwbFailureCount)
        : QStringLiteral("[UWB_AUTO] %1 发起端=%2 接收端=%3 第%4次失败：%5（累计失败 %6/%7）")
            .arg(label)
            .arg(task.finalSenderUuid)
            .arg(task.finalTargetUuid)
            .arg(attempt)
            .arg(reason)
            .arg(task.failureCount)
            .arg(kMaxUwbFailureCount));
      return false;
    };

    uwbAutoRetryContexts_.remove(currentSender.ip);
    clearCachedUwbResult(currentTarget.ip, task.senderAddr);
    appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 当前 %1 和 %2，第%3次测试")
      .arg(currentSender.uuid6)
      .arg(currentTarget.uuid6)
      .arg(attempt));

    QString sendError;
    if (!skipResetBefore) {
      if (!ensureSendingAllowed()) return failAttempt(QStringLiteral("用户取消"));
      if (!sendUwbCommand(currentSender.ip, currentSender.uuid6, kResetFlag, &sendError)) {
        return failAttempt(QStringLiteral("reset 发起端失败：%1").arg(sendError));
      }
      waitMs(kCommandGapMs);

      if (!ensureSendingAllowed()) return failAttempt(QStringLiteral("用户取消"));
      if (!sendUwbCommand(currentTarget.ip, currentTarget.uuid6, kResetFlag, &sendError)) {
        return failAttempt(QStringLiteral("reset 接收端失败：%1").arg(sendError));
      }
      waitMs(kCommandGapMs);
    }

    if (!ensureSendingAllowed()) return failAttempt(QStringLiteral("用户取消"));
    if (!sendUwbCommand(currentTarget.ip, QString(), kRespFlag, currentMeasureChannel, &sendError)) {
      return failAttempt(QStringLiteral("配置测距接收端失败：%1").arg(sendError));
    }
    waitMs(kCommandGapMs);

    AutoUwbRetryContext context;
    context.senderIp = currentTarget.ip;
    context.senderUuid = currentTarget.uuid6;
    context.targetIp = currentSender.ip;
    context.targetUuid = currentSender.uuid6;
    context.pollIp = currentSender.ip;
    context.pollUuid = currentSender.uuid6;
    context.responderIp = currentTarget.ip;
    context.responderUuid = currentTarget.uuid6;
    context.resultIp = currentTarget.ip;
    context.resultTargetAddr = task.senderAddr;
    context.targetAddr = task.senderAddr;
    context.round = task.scheduleItem.round;
    context.group = task.scheduleItem.group;
    context.attempt = attempt;
    context.deadlineMs = QDateTime::currentMSecsSinceEpoch() + kResultTimeoutMs;
    context.failureCount = task.failureCount;
    context.maxFailureCount = kMaxUwbFailureCount;
    context.active = true;
    uwbAutoRetryContexts_.insert(currentSender.ip, context);

    if (!ensureSendingAllowed()) {
      uwbAutoRetryContexts_.remove(currentSender.ip);
      return failAttempt(QStringLiteral("用户取消"));
    }
    if (!sendUwbCommand(currentSender.ip, currentTarget.uuid6, kPollFlag, currentMeasureChannel, &sendError)) {
      uwbAutoRetryContexts_.remove(currentSender.ip);
      return failAttempt(QStringLiteral("配置测距发起端失败：%1").arg(sendError));
    }

    task.sentThisAttempt = true;
    task.lastSendPhaseMs = attemptSendTimer.elapsed();
    if (rangeFeedback) {
      rangeFeedback(task.scheduleItem.group,
                    QStringLiteral("等待回包 · 第 %1/%2 次").arg(attempt).arg(kMaxUwbAttempts));
    }
    return true;
  };

  auto waitMeasureAttempt = [this, kMaxUwbFailureCount, sendGroupsInParallel, describeParallelTask](RoundTaskState& task, const QString& label, int attempt) {
    QElapsedTimer waitTimer;
    waitTimer.start();
    if (!task.sentThisAttempt) return false;

    QString reason = QStringLiteral("等待测距结果超时");
    double distance = -100.0;
    const bool gotResult = waitForActiveAutoUwbResult(task.lastSenderIp, task.lastTargetAddr, &distance,
                                                      &reason, &task.navigationReceivedMs);
    int failureCountSnapshot = task.failureCount;
    bool terminalFailure = false;
    auto retryIt = uwbAutoRetryContexts_.find(task.lastSenderIp);
    if (retryIt != uwbAutoRetryContexts_.end()) {
      failureCountSnapshot = retryIt->failureCount;
      terminalFailure = retryIt->terminalFailure;
      if (terminalFailure && !retryIt->terminalReason.isEmpty()) reason = retryIt->terminalReason;
    }
    uwbAutoRetryContexts_.remove(task.lastSenderIp);

    if (gotResult) {
      task.success = true;
      task.distance = distance;
      task.resultAtMs = QDateTime::currentMSecsSinceEpoch();
      task.failureCount = failureCountSnapshot;
      task.lastWaitPhaseMs = waitTimer.elapsed();
      return true;
    }

    task.lastWaitPhaseMs = waitTimer.elapsed();
    if (uwbAutoCancelled_) return false;

    task.failureCount = failureCountSnapshot;
    if (!terminalFailure) {
      ++task.failureCount;
      if (task.failureCount >= kMaxUwbFailureCount) {
        task.failureCount = kMaxUwbFailureCount;
        terminalFailure = true;
        if (reason.isEmpty()
          || reason == QStringLiteral("等待测距结果超时")
          || reason == QStringLiteral("收到距离=0，视为错误数据")
          || reason == QStringLiteral("收到距离=-100")) {
          reason = QStringLiteral("测距过程中累计失败已达%1次，停止继续重试").arg(kMaxUwbFailureCount);
        }
      }
    }

    task.retryLimitReached = terminalFailure;
    task.lastReason = reason;
    appendAutoUwbFeedback(sendGroupsInParallel
      ? QStringLiteral("[UWB_AUTO] %1 第%2次失败：%3（累计失败 %4/%5）")
          .arg(describeParallelTask(task))
          .arg(attempt)
          .arg(reason)
          .arg(task.failureCount)
          .arg(kMaxUwbFailureCount)
      : QStringLiteral("[UWB_AUTO] %1 发起端=%2 接收端=%3 第%4次失败：%5（累计失败 %6/%7）")
          .arg(label)
          .arg(task.finalSenderUuid)
          .arg(task.finalTargetUuid)
          .arg(attempt)
          .arg(reason)
          .arg(task.failureCount)
          .arg(kMaxUwbFailureCount));
    return false;
  };

    auto reportTaskSuccess = [this, &rangeFeedback, &tunnelRanges, &tunnelRangeTimes, appendSummary, markMainTaskCompleted, removeFailedPair, makeFailedPair, successMeasureCount, sendGroupsInParallel, describeParallelTask, describeTaskTiming, appendParallelChannelProgress](RoundTaskState& task,
                                                                                                                               const QString& label) {
    if (task.reported) return;
    removeFailedPair(makeFailedPair(task));
    ++(*successMeasureCount);
    if (tunnelMeasuring_) {
      if (uwbViewDebugEnabled_)
        tracePosition("pair_result", {{"group", task.scheduleItem.group}, {"sender_ip", task.sender->ip},
            {"responder_ip", task.target->ip}, {"distance_m", task.distance}, {"result_ms", task.resultAtMs}});
      tunnelRanges.insert(task.scheduleItem.group, task.distance);
      tunnelRangeTimes.insert(task.scheduleItem.group, task.navigationReceivedMs);
    }
    if (rangeFeedback) {
      rangeFeedback(task.scheduleItem.group, QStringLiteral("成功 · %1 m").arg(task.distance, 0, 'f', 3));
    }
    appendAutoUwbFeedback(sendGroupsInParallel
      ? QStringLiteral("[UWB_AUTO] %1 完成，distance=%2，耗时拆解：%3")
          .arg(describeParallelTask(task))
        .arg(QString::number(task.distance, 'f', 6))
        .arg(describeTaskTiming(task))
      : QStringLiteral("[UWB_AUTO] %1 完成：%2 -> %3，distance=%4，耗时拆解：%5")
          .arg(label)
          .arg(task.finalSenderUuid)
          .arg(task.finalTargetUuid)
        .arg(QString::number(task.distance, 'f', 6))
        .arg(describeTaskTiming(task)));
    appendSummary(task.scheduleItem.group,
      task.finalSenderUuid,
      task.finalTargetUuid,
      QStringLiteral("distance=%1").arg(QString::number(task.distance, 'f', 6)));
    markMainTaskCompleted(task.scheduleItem);
    if (sendGroupsInParallel) appendParallelChannelProgress(task.scheduleItem);
    task.reported = true;
  };

  auto reportTaskSkipped = [this, &rangeFeedback, appendSummary, markMainTaskCompleted, upsertFailedPair, makeFailedPair, failedMeasureCount, sendGroupsInParallel, describeParallelTask, appendParallelChannelProgress](RoundTaskState& task,
                                                                                                           const QString& label,
                                                                                                           const QString& reason,
                                                                                                           bool enqueueForRetry = false) {
    if (task.reported) return;
    task.lastReason = reason;
    if (rangeFeedback) rangeFeedback(task.scheduleItem.group, QStringLiteral("跳过 · %1").arg(reason));
    appendAutoUwbFeedback(sendGroupsInParallel
      ? QStringLiteral("[UWB_AUTO] %1 跳过：%2")
          .arg(describeParallelTask(task))
          .arg(reason)
      : QStringLiteral("[UWB_AUTO] %1 跳过：%2 -> %3，原因：%4")
          .arg(label)
          .arg(task.finalSenderUuid)
          .arg(task.finalTargetUuid)
          .arg(reason));
    appendSummary(task.scheduleItem.group,
      task.finalSenderUuid,
      task.finalTargetUuid,
      QStringLiteral("跳过：%1").arg(reason));
    ++(*failedMeasureCount);
    if (enqueueForRetry && task.addressValid && task.primarySender && task.primaryTarget) {
      upsertFailedPair(makeFailedPair(task));
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] %1 已加入失败项补发队列，后续仍会在“一键补发”中再尝试 3 次")
        .arg(label));
    }
    markMainTaskCompleted(task.scheduleItem);
    if (sendGroupsInParallel) appendParallelChannelProgress(task.scheduleItem);
    task.reported = true;
  };

    auto reportTaskFailure = [this, &rangeFeedback, appendSummary, markMainTaskCompleted, upsertFailedPair, makeFailedPair, noteSenderTaskOutcome, failedMeasureCount, sendGroupsInParallel, describeParallelTask, describeTaskTiming, appendParallelChannelProgress](RoundTaskState& task,
                                                                                                           const QString& label) {
    if (task.reported) return;
    const QString failure = task.lastReason.isEmpty() ? QStringLiteral("重试后仍未拿到有效结果") : task.lastReason;
    if (rangeFeedback) rangeFeedback(task.scheduleItem.group, QStringLiteral("失败 · %1").arg(failure));
    appendAutoUwbFeedback(sendGroupsInParallel
      ? QStringLiteral("[UWB_AUTO] %1 失败：%2，耗时拆解：%3")
          .arg(describeParallelTask(task))
        .arg(task.lastReason.isEmpty() ? QStringLiteral("重试后仍未拿到有效结果") : task.lastReason)
        .arg(describeTaskTiming(task))
      : QStringLiteral("[UWB_AUTO] %1 结束：%2 -> %3，原因：%4，耗时拆解：%5")
          .arg(label)
          .arg(task.finalSenderUuid)
          .arg(task.finalTargetUuid)
        .arg(task.lastReason.isEmpty() ? QStringLiteral("重试后仍未拿到有效结果") : task.lastReason)
        .arg(describeTaskTiming(task)));
    appendSummary(task.scheduleItem.group,
      task.finalSenderUuid,
      task.finalTargetUuid,
      QStringLiteral("失败：%1").arg(task.lastReason.isEmpty() ? QStringLiteral("重试后仍未拿到有效结果") : task.lastReason));
    ++(*failedMeasureCount);
    markMainTaskCompleted(task.scheduleItem);
    if (sendGroupsInParallel) appendParallelChannelProgress(task.scheduleItem);
    noteSenderTaskOutcome(task, false);
    if (task.addressValid && task.sender && task.target) upsertFailedPair(makeFailedPair(task));
    task.reported = true;
  };

  auto executeFailedPairRetry = [this,
                                 appendSummary,
                                 upsertFailedPair,
                                 removeFailedPair,
                                 successMeasureCount,
                                 failedMeasureCount,
                                 updateMainProgress,
                                 completedTaskKeys,
                                 kMaxUwbAttempts,
                                 measureChannel,
                                 preparePairBeforeMeasure,
                                 resetSlaveAfterFailure,
                                 resetPairAfterMeasure,
                                 sendMeasureAttempt,
                                 waitMeasureAttempt,
                                 configureAttemptDirection](const FailedUwbPair& pair, int retryIndex) {
    appendAutoUwbFeedback(QStringLiteral("[UWB_RETRY] 第%1项开始：第%2轮 第%3组 %4 <-> %5")
      .arg(retryIndex)
      .arg(pair.round)
      .arg(pair.group)
      .arg(pair.senderUuid)
      .arg(pair.targetUuid));

    QString finalSenderUuid = pair.senderUuid;
    QString finalTargetUuid = pair.targetUuid;
    QString lastReason;
    double distance = -100.0;
    bool success = false;

    RoundTaskState task;
    task.scheduleItem.round = pair.round;
    task.scheduleItem.group = pair.group;
    task.scheduleItem.measureChannel = pair.measureChannel;
    UwbDeviceEntry sender{pair.senderIp, pair.senderUuid};
    UwbDeviceEntry target{pair.targetIp, pair.targetUuid};
    task.primarySender = &sender;
    task.primaryTarget = &target;
    task.primarySenderAddr = pair.senderAddr;
    task.primaryTargetAddr = pair.targetAddr;
    configureAttemptDirection(task, 1);
    task.addressValid = true;
    task.finalSenderUuid = pair.senderUuid;
    task.finalTargetUuid = pair.targetUuid;

    const QString label = QStringLiteral("补发任务%1：第%2轮 第%3组").arg(retryIndex).arg(pair.round).arg(pair.group);
    for (int attempt = 1; attempt <= kMaxUwbAttempts && !success && lastReason.isEmpty(); ++attempt) {
      if (uwbAutoCancelled_) break;

      configureAttemptDirection(task, attempt);
      finalSenderUuid = task.sender->uuid6;
      finalTargetUuid = task.target->uuid6;
      QString prepareReason;
      if (!preparePairBeforeMeasure(label, sender, target, &prepareReason)) {
        lastReason = prepareReason;
        break;
      }
      const quint8 retryMeasureChannel = pair.measureChannel > 0 ? pair.measureChannel : measureChannel;
      if (!sendMeasureAttempt(task, label, attempt, retryMeasureChannel)) {
        lastReason = task.lastReason;
      } else {
        const bool gotResult = waitMeasureAttempt(task, label, attempt);
        if (gotResult) {
          success = true;
          distance = task.distance;
          break;
        }
        if (uwbAutoCancelled_) break;
        lastReason = task.lastReason;
      }

      if (task.retryLimitReached) break;
      if (!resetSlaveAfterFailure(label, *task.target, attempt, &lastReason)) break;
    }

    clearAutoUwbRetryContexts();
    if (uwbAutoCancelled_) return;

    UwbDeviceEntry cleanupSender = resolveCurrentUwbDevice(sender);
    UwbDeviceEntry cleanupTarget = resolveCurrentUwbDevice(target);
    QElapsedTimer cleanupTimer;
    cleanupTimer.start();
    resetPairAfterMeasure(label, cleanupSender, cleanupTarget, &lastReason);
    task.lastCleanupPhaseMs = cleanupTimer.elapsed();

    if (success) {
      ++(*successMeasureCount);
      if (*failedMeasureCount > 0) --(*failedMeasureCount);
      appendAutoUwbFeedback(QStringLiteral("[UWB_RETRY] 第%1项完成：第%2轮 第%3组 %4 -> %5，distance=%6")
        .arg(retryIndex)
        .arg(pair.round)
        .arg(pair.group)
        .arg(finalSenderUuid)
        .arg(finalTargetUuid)
        .arg(QString::number(distance, 'f', 6)));
      appendSummary(pair.group, finalSenderUuid, finalTargetUuid,
        QStringLiteral("补发distance=%1").arg(QString::number(distance, 'f', 6)));
      removeFailedPair(pair);
      updateMainProgress(completedTaskKeys->size());
      return;
    }

    appendAutoUwbFeedback(QStringLiteral("[UWB_RETRY] 第%1项结束：第%2轮 第%3组 %4 -> %5，原因：%6")
      .arg(retryIndex)
      .arg(pair.round)
      .arg(pair.group)
      .arg(finalSenderUuid)
      .arg(finalTargetUuid)
      .arg(lastReason.isEmpty() ? QStringLiteral("重传后仍未拿到有效结果") : lastReason));
    appendSummary(pair.group,
      finalSenderUuid,
      finalTargetUuid,
      QStringLiteral("补发失败：%1").arg(lastReason.isEmpty() ? QStringLiteral("重传后仍未拿到有效结果") : lastReason));
    upsertFailedPair(pair);
  };

  auto buildHammerSupplementPairs = [this,
                                     &devices,
                                     schedule,
                                     measureChannel,
                                     stationUuidSet,
                                     hammerMeasuredTargetUuids](int pickCount,
                                                                 QVector<FailedUwbPair>* supplementPairsOut,
                                                                 QString* errorMessage) {
    if (supplementPairsOut) supplementPairsOut->clear();
    if (errorMessage) errorMessage->clear();
    if (pickCount <= 0) return true;

    if (schedule.isEmpty()) {
      if (errorMessage) *errorMessage = QStringLiteral("锤击模式补测上下文为空。");
      return false;
    }

    const int anchorIndex = schedule.constFirst().senderIndex;
    if (anchorIndex < 0 || anchorIndex >= devices.size()) {
      if (errorMessage) *errorMessage = QStringLiteral("锤击点索引无效，无法补测。");
      return false;
    }

    const UwbDeviceEntry& anchorDevice = devices[anchorIndex];
    const QString anchorUuid = normalizeUuid6(anchorDevice.uuid6);
    if (anchorUuid.size() != 6) {
      if (errorMessage) *errorMessage = QStringLiteral("锤击点 UUID 无效，无法补测。");
      return false;
    }

    quint32 anchorAddr = 0;
    if (!parseUuidAddr24(anchorUuid, &anchorAddr)) {
      if (errorMessage) *errorMessage = QStringLiteral("锤击点 UUID 地址解析失败，无法补测。");
      return false;
    }

    QVector<int> randomCandidates;
    randomCandidates.reserve(devices.size());
    for (int index = 0; index < devices.size(); ++index) {
      if (index == anchorIndex) continue;
      const QString candidateUuid = normalizeUuid6(devices[index].uuid6);
      if (candidateUuid.size() != 6) continue;
      if (stationUuidSet.contains(candidateUuid)) continue;
      if (hammerMeasuredTargetUuids->contains(candidateUuid)) continue;
      randomCandidates.push_back(index);
    }

    for (int index = randomCandidates.size() - 1; index > 0; --index) {
      const int swapIndex = QRandomGenerator::global()->bounded(index + 1);
      randomCandidates.swapItemsAt(index, swapIndex);
    }

    const int supplementCount = std::min(pickCount, static_cast<int>(randomCandidates.size()));
    for (int index = 0; index < supplementCount; ++index) {
      const int targetIndex = randomCandidates[index];
      const QString targetUuid = normalizeUuid6(devices[targetIndex].uuid6);
      quint32 targetAddr = 0;
      if (!parseUuidAddr24(targetUuid, &targetAddr)) continue;

      FailedUwbPair pair;
      pair.round = schedule.constLast().round + 1;
      pair.group = index + 1;
      pair.measureChannel = measureChannel;
      pair.senderIp = anchorDevice.ip;
      pair.senderUuid = anchorUuid;
      pair.senderAddr = anchorAddr;
      pair.targetIp = devices[targetIndex].ip;
      pair.targetUuid = targetUuid;
      pair.targetAddr = targetAddr;
      supplementPairsOut->push_back(pair);
      hammerMeasuredTargetUuids->insert(targetUuid);
    }

    if (supplementPairsOut->isEmpty() && errorMessage) {
      *errorMessage = QStringLiteral("没有可用于锤击补测的其他在线非基站设备。");
    }
    return !supplementPairsOut->isEmpty();
  };

  if (auto* resendButton = resendFailedBtnGuard.data()) {
    QObject::disconnect(resendButton, &QPushButton::clicked, this, nullptr);
  }
  QObject::connect(resendFailedBtnGuard.data(), &QPushButton::clicked, this,
    [this, currentUwbAutoSessionSerial, feedbackDialogGuard, failedPairs, retryRunning, cancelBtnGuard, closeBtnGuard, updateRetryButtonState, executeFailedPairRetry, buildHammerSupplementPairs, isHammerModeSession, setProgressVisualState, finishRunUi, successMeasureCount, sessionDeviceCount]() {
      if (currentUwbAutoSessionSerial != uwbAutoSessionSerial_) return;
      if (*retryRunning || failedPairs->isEmpty()) return;

      *retryRunning = true;
      uwbAutoCancelled_ = false;
      clearAutoUwbRetryContexts();
      auto* cancelBtn = cancelBtnGuard.data();
      auto* closeBtn = closeBtnGuard.data();
      if (cancelBtn) cancelBtn->setEnabled(true);
      if (closeBtn) closeBtn->setEnabled(false);
      setProgressVisualState(ProgressVisualState::Running);
      updateRetryButtonState();

      if (calibrationSessionActive_) {
        QJsonObject params;
        params.insert(QStringLiteral("active"), true);
        params.insert(QStringLiteral("ttl_ms"), 30 * 60 * 1000);
        QJsonObject req;
        req.insert(QStringLiteral("kind"), QStringLiteral("request"));
        req.insert(QStringLiteral("id"), QStringLiteral("ui-calibration-sampling-retry-resume"));
        req.insert(QStringLiteral("action"), QStringLiteral("set_uwb_calibration_mode"));
        req.insert(QStringLiteral("params"), params);
        sendJson(req);
        appendAutoUwbFeedback(QStringLiteral("[UWB_RETRY] 当前仍在标定会话中，补发前已重新请求 backend 进入标定采样模式。"));
      }

      const QVector<FailedUwbPair> retrySnapshot = *failedPairs;
      appendAutoUwbFeedback(QStringLiteral("[UWB_RETRY] 开始一键补发，共%1组失败项")
        .arg(retrySnapshot.size()));

      int retryIndex = 0;
      for (const auto& pair : retrySnapshot) {
        if (uwbAutoCancelled_ || feedbackDialogGuard.isNull()) break;
        ++retryIndex;
        executeFailedPairRetry(pair, retryIndex);
      }

      if (!uwbAutoCancelled_ && !feedbackDialogGuard.isNull() && isHammerModeSession && !retrySnapshot.isEmpty()) {
        QVector<FailedUwbPair> supplementPairs;
        QString supplementError;
        const int supplementCount = retrySnapshot.size();
        if (buildHammerSupplementPairs(supplementCount, &supplementPairs, &supplementError)) {
          appendAutoUwbFeedback(QStringLiteral("[HAMMER] 失败项补发后，继续补测 %1 台其他设备。")
            .arg(supplementPairs.size()));
          for (const auto& pair : supplementPairs) {
            if (uwbAutoCancelled_ || feedbackDialogGuard.isNull()) break;
            ++retryIndex;
            executeFailedPairRetry(pair, retryIndex);
          }
        } else if (!supplementError.isEmpty()) {
          appendAutoUwbFeedback(QStringLiteral("[HAMMER] 失败项补发后未能继续补测：%1").arg(supplementError));
        }
      }

      clearAutoUwbRetryContexts();
      if (uwbAutoCancelled_) {
        appendAutoUwbFeedback(QStringLiteral("[UWB_RETRY] 失败项一键补发已取消"));
      } else {
        appendAutoUwbFeedback(QStringLiteral("[UWB_RETRY] 失败项一键补发完成，剩余失败项 %1 组")
          .arg(failedPairs->size()));
      }
      ++uwbAutoRetryCompletionSerial_;

      sendUwbMeasureDoneNotification(!uwbAutoCancelled_ && failedPairs->isEmpty(),
        sessionDeviceCount,
        *successMeasureCount,
        QStringLiteral("ui-auto-uwb-measure-retry-finished"),
        QStringLiteral("UWB_AUTO"),
        QStringLiteral("一键测距补发结束"));

      *retryRunning = false;
      const ProgressVisualState finalState = uwbAutoCancelled_
        ? ProgressVisualState::Warning
        : (failedPairs->isEmpty() ? ProgressVisualState::Completed : ProgressVisualState::Warning);
      finishRunUi(finalState);
      uwbAutoCancelled_ = false;
    });

  appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 开始一键测距，流程：%1 -> B 设为测距接收端 -> A 设为测距发起端 -> %2；发送模式=%3")
    .arg(skipResetBefore ? QStringLiteral("跳过测距前 reset") : QStringLiteral("reset AB"))
    .arg(skipResetAfter ? QStringLiteral("跳过测距后 reset") : QStringLiteral("测距后双端 reset"))
    .arg(effectiveDescription));
  if (sendGroupsInParallel) {
    QSet<int> plannedChannels;
    for (const auto& item : schedule) {
      if (item.measureChannel > 0) plannedChannels.insert(static_cast<int>(item.measureChannel));
    }
    QStringList channelTexts;
    const QList<int> sortedChannels = plannedChannels.values();
    for (int channelValue : sortedChannels) channelTexts << QString::number(channelValue);
    appendAutoUwbFeedback(channelTexts.isEmpty()
      ? QStringLiteral("[UWB_AUTO] 并发模式未指定固定信道，将沿用当前测距信道配置。")
      : QStringLiteral("[UWB_AUTO] 并发模式信道策略：设备先固定分到各通道组，组内只做本组测距；每轮最多并发 %1 组，使用信道 %2。")
          .arg(channelTexts.size())
          .arg(channelTexts.join(QStringLiteral("/"))));
    for (int channelValue : sortedChannels) {
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 通道%1进度：0/%2")
        .arg(channelValue)
        .arg(channelTaskCounts->value(channelValue, 0)));
    }
  }

  if (!sendGroupsInParallel){
    appendAutoUwbFeedback(useCustomSchedule
      ? QStringLiteral("[UWB_AUTO] 定制模式：按预设顺序逐对测距。")
      : QStringLiteral("[UWB_AUTO] 串行模式：按组合顺序逐对测距，例如 a-b, a-c, a-d, b-c, b-d, c-d"));

    int serialIndex = 0;
    int currentSerialRound = 0;
    for (const auto& scheduleItem : schedule){
      if (uwbAutoCancelled_ || (serialControl && !serialControl->running())) break;
      if (currentSerialRound > 0 && scheduleItem.round != currentSerialRound) {
        if (!waitAtRoundBoundary(currentSerialRound)) break;
      }
      currentSerialRound = scheduleItem.round;
      ++serialIndex;

      if (serialIndex > 1) {
        appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 串行任务%1 开始前等待 %2ms，确保前后两组测距指令留出间隔")
          .arg(serialIndex)
          .arg(kGroupSendGapMs));
        waitMs(kGroupSendGapMs);
      }
      if (serialControl) {
        if (!serialControl->running()) break;
        if (!serialControl->stationAvailable(scheduleItem.group)) {
          if (rangeFeedback) rangeFeedback(scheduleItem.group, QStringLiteral("跳过 · 基站暂不可用"));
          continue;
        }
      }

      RoundTaskState task;
      task.scheduleItem = scheduleItem;
      task.primarySender = &devices[scheduleItem.senderIndex];
      task.primaryTarget = &devices[scheduleItem.targetIndex];
      task.finalSenderUuid = task.primarySender->uuid6;
      task.finalTargetUuid = task.primaryTarget->uuid6;

      bool senderAddrOk = false;
      bool targetAddrOk = false;
      task.primarySenderAddr = 0;
      task.primaryTargetAddr = 0;
      senderAddrOk = parseUuidAddr24(task.primarySender->uuid6, &task.primarySenderAddr);
      targetAddrOk = parseUuidAddr24(task.primaryTarget->uuid6, &task.primaryTargetAddr);
      task.addressValid = senderAddrOk && targetAddrOk;
      configureAttemptDirection(task, 1);

      if (!task.addressValid){
        task.lastReason = QStringLiteral("UUID 地址解析失败");
        appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 串行任务%1：第%2轮 第%3组失败，sender=%4 target=%5，原因：%6")
          .arg(serialIndex)
          .arg(task.scheduleItem.round)
          .arg(task.scheduleItem.group)
          .arg(task.primarySender->uuid6)
          .arg(task.primaryTarget->uuid6)
          .arg(task.lastReason));
        appendSummary(task.scheduleItem.group,
          task.finalSenderUuid,
          task.finalTargetUuid,
          QStringLiteral("失败：%1").arg(task.lastReason));
        ++(*failedMeasureCount);
        markMainTaskCompleted(task.scheduleItem);
        continue;
      }

      const QString label = QStringLiteral("串行任务%1：第%2组")
        .arg(serialIndex)
        .arg(task.scheduleItem.group)
        ;

      if (shouldSkipSenderTask(task)) {
        reportTaskSkipped(task,
          label,
          QStringLiteral("发送端连续 3 组失败，当前任务不含基站，主流程先跳过；该任务仍会进入失败项补发"),
          true);
        continue;
      }

      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] %1 开始：%2 <-> %3")
        .arg(label)
        .arg(task.primarySender->uuid6)
        .arg(task.primaryTarget->uuid6));

      for (int attempt = 1; attempt <= kMaxUwbAttempts && !task.success; ++attempt){
        if (uwbAutoCancelled_ || (serialControl && (!serialControl->running() ||
            !serialControl->stationAvailable(scheduleItem.group)))) break;
        QString prepareReason;
        if (!preparePairBeforeMeasure(label, *task.primarySender, *task.primaryTarget, &prepareReason)) {
          task.lastReason = prepareReason;
          break;
        }
        sendMeasureAttempt(task, label, attempt, measureChannel);
        const bool gotResult = waitMeasureAttempt(task, label, attempt);
        if (gotResult) break;
        if (uwbAutoCancelled_) break;
        if (task.retryLimitReached) break;
        if (serialControl && (!serialControl->running() || !serialControl->stationAvailable(scheduleItem.group))) break;
        if (!resetSlaveAfterFailure(label, *task.target, attempt, &task.lastReason)) break;
        ++task.slaveResetCount;
      }

      clearAutoUwbRetryContexts();
      if (uwbAutoCancelled_) break;

      if (task.addressValid) {
        UwbDeviceEntry cleanupSender = resolveCurrentUwbDevice(*task.primarySender);
        UwbDeviceEntry cleanupTarget = resolveCurrentUwbDevice(*task.primaryTarget);
        QElapsedTimer cleanupTimer;
        cleanupTimer.start();
        resetPairAfterMeasure(label, cleanupSender, cleanupTarget, &task.lastReason);
        task.lastCleanupPhaseMs = cleanupTimer.elapsed();
      }

      if (task.success){
        noteSenderTaskOutcome(task, true);
        reportTaskSuccess(task, label);
      } else {
        reportTaskFailure(task, label);
      }
    }

    clearAutoUwbRetryContexts();
    if (uwbAutoCancelled_) appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 已取消一键测距"));
    else appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 一键测距流程完成"));

    sendUwbMeasureDoneNotification(!uwbAutoCancelled_ && failedPairs->isEmpty(),
      sessionDeviceCount,
      *successMeasureCount,
      QStringLiteral("ui-auto-uwb-measure-serial-finished"),
      QStringLiteral("UWB_AUTO"),
      QStringLiteral("一键测距结束"));

    finishRunUi(uwbAutoCancelled_ ? ProgressVisualState::Warning : ProgressVisualState::Completed);
    finalizeRunReport(failedPairs->isEmpty() ? QString() : QStringLiteral("仍有 %1 组失败项待补发").arg(failedPairs->size()));
    uwbAutoCancelled_ = false;
    return;
  }

  const int totalRounds = schedule.isEmpty() ? 0 : schedule.constLast().round;
  for (int round = 1; round <= totalRounds; ++round){
    if (uwbAutoCancelled_) break;

    if (round > 1) {
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 第%1轮开始前等待 %2ms，确保前后两组测距指令留出间隔")
        .arg(round)
        .arg(kGroupSendGapMs));
      waitMs(kGroupSendGapMs);
    }

    QVector<RoundTaskState> roundTasks;
    for (const auto& scheduleItem : schedule){
      if (scheduleItem.round != round) continue;

      RoundTaskState task;
      task.scheduleItem = scheduleItem;
      task.primarySender = &devices[scheduleItem.senderIndex];
      task.primaryTarget = &devices[scheduleItem.targetIndex];

      bool senderAddrOk = false;
      bool targetAddrOk = false;
      task.primarySenderAddr = 0;
      task.primaryTargetAddr = 0;
      senderAddrOk = parseUuidAddr24(task.primarySender->uuid6, &task.primarySenderAddr);
      targetAddrOk = parseUuidAddr24(task.primaryTarget->uuid6, &task.primaryTargetAddr);
      task.addressValid = senderAddrOk && targetAddrOk;
      task.finalSenderUuid = task.primarySender->uuid6;
      task.finalTargetUuid = task.primaryTarget->uuid6;
      configureAttemptDirection(task, 1);
      if (!task.addressValid) task.lastReason = QStringLiteral("UUID 地址解析失败");
      roundTasks.push_back(task);
    }

    if (roundTasks.isEmpty()) continue;

    appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 第%1轮开始，共%2组%3，组间延时%4ms")
      .arg(round)
      .arg(roundTasks.size())
      .arg(sendGroupsInParallel ? QStringLiteral("并发发送") : QStringLiteral("顺序测距"))
      .arg(kGroupSendGapMs));

    QVector<int> pendingTasks;
    for (int taskIndex = 0; taskIndex < roundTasks.size(); ++taskIndex){
      auto& task = roundTasks[taskIndex];
      if (!task.addressValid){
        appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 第%1轮 第%2组失败：UUID 地址解析失败，sender=%3 target=%4")
          .arg(round)
          .arg(task.scheduleItem.group)
          .arg(task.primarySender->uuid6)
          .arg(task.primaryTarget->uuid6));
        continue;
      }

      if (shouldSkipSenderTask(task)) {
        const QString label = QStringLiteral("第%1轮 第%2组").arg(round).arg(task.scheduleItem.group);
        reportTaskSkipped(task,
          label,
          QStringLiteral("发送端连续 3 组失败，当前任务不含基站，主流程先跳过；该任务仍会进入失败项补发"),
          true);
        continue;
      }

      pendingTasks.push_back(taskIndex);
    }

    for (int attempt = 1; attempt <= kMaxUwbAttempts && !pendingTasks.isEmpty(); ++attempt){
      if (uwbAutoCancelled_) break;

      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 第%1轮开始第%2次%3，当前待处理%4组")
        .arg(round)
        .arg(attempt)
        .arg(sendGroupsInParallel ? QStringLiteral("并发发送") : QStringLiteral("顺序测距"))
        .arg(pendingTasks.size()));

      QVector<int> nextPendingTasks;
      QStringList pendingChannelTexts;
      for (int taskIndex : pendingTasks) {
        const auto& task = roundTasks[taskIndex];
        pendingChannelTexts << QString::number(task.scheduleItem.measureChannel > 0 ? task.scheduleItem.measureChannel : measureChannel);
      }
      appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 第%1轮 第%2次尝试，开始固定通道并发发送，共%3组，信道=%4")
        .arg(round)
        .arg(attempt)
        .arg(pendingTasks.size())
        .arg(pendingChannelTexts.join(QStringLiteral("/"))));

      QVector<int> currentBatchTasks;
      for (int pendingIndex = 0; pendingIndex < pendingTasks.size(); ++pendingIndex){
        if (uwbAutoCancelled_) break;
        auto& task = roundTasks[pendingTasks[pendingIndex]];
        const QString label = QStringLiteral("第%1轮 第%2组").arg(round).arg(task.scheduleItem.group);
        QString prepareReason;
        if (!preparePairBeforeMeasure(label, *task.primarySender, *task.primaryTarget, &prepareReason)) {
          task.lastReason = prepareReason;
          continue;
        }
        const quint8 taskChannel = task.scheduleItem.measureChannel > 0 ? task.scheduleItem.measureChannel : measureChannel;
        appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 现在在测的是通道%1的%2和%3")
          .arg(taskChannel)
          .arg(task.primarySender->uuid6)
          .arg(task.primaryTarget->uuid6));
        sendMeasureAttempt(task, label, attempt, taskChannel);
        currentBatchTasks.push_back(pendingTasks[pendingIndex]);
        if (pendingIndex + 1 < pendingTasks.size()) waitMs(kGroupSendGapMs);
      }

      if (uwbAutoCancelled_) break;

      for (int taskIndex : currentBatchTasks){
        if (uwbAutoCancelled_) break;
        auto& task = roundTasks[taskIndex];
        const QString label = QStringLiteral("第%1轮 第%2组").arg(round).arg(task.scheduleItem.group);
        const bool gotResult = waitMeasureAttempt(task, label, attempt);
        if (gotResult) {
          UwbDeviceEntry cleanupSender = resolveCurrentUwbDevice(*task.primarySender);
          UwbDeviceEntry cleanupTarget = resolveCurrentUwbDevice(*task.primaryTarget);
          QElapsedTimer cleanupTimer;
          cleanupTimer.start();
          resetPairAfterMeasure(label, cleanupSender, cleanupTarget, &task.lastReason);
          task.lastCleanupPhaseMs = cleanupTimer.elapsed();
          noteSenderTaskOutcome(task, true);
          reportTaskSuccess(task, label);
          continue;
        }
        if (uwbAutoCancelled_) break;
        if (task.retryLimitReached) continue;
        if (attempt < kMaxUwbAttempts && resetSlaveAfterFailure(label, *task.target, attempt, &task.lastReason)) {
          ++task.slaveResetCount;
          nextPendingTasks.push_back(taskIndex);
        }
      }

      pendingTasks = nextPendingTasks;
    }

    clearAutoUwbRetryContexts();
    if (uwbAutoCancelled_) break;

    for (auto& task : roundTasks){
      if (task.success){
        continue;
      }
      const QString label = QStringLiteral("第%1轮 第%2组").arg(round).arg(task.scheduleItem.group);
      if (task.addressValid) {
        UwbDeviceEntry cleanupSender = resolveCurrentUwbDevice(*task.primarySender);
        UwbDeviceEntry cleanupTarget = resolveCurrentUwbDevice(*task.primaryTarget);
        QElapsedTimer cleanupTimer;
        cleanupTimer.start();
        resetPairAfterMeasure(label, cleanupSender, cleanupTarget, &task.lastReason);
        task.lastCleanupPhaseMs = cleanupTimer.elapsed();
      }
      reportTaskFailure(task, label);
    }

    if (!waitAtRoundBoundary(round)) break;
  }

  clearAutoUwbRetryContexts();
  if (uwbAutoCancelled_) appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 已取消一键测距"));
  else appendAutoUwbFeedback(QStringLiteral("[UWB_AUTO] 一键测距流程完成"));

  sendUwbMeasureDoneNotification(!uwbAutoCancelled_ && failedPairs->isEmpty(),
    sessionDeviceCount,
    *successMeasureCount,
    QStringLiteral("ui-auto-uwb-measure-parallel-finished"),
    QStringLiteral("UWB_AUTO"),
    QStringLiteral("一键测距结束"));

  finishRunUi(uwbAutoCancelled_ ? ProgressVisualState::Warning : ProgressVisualState::Completed);
  finalizeRunReport(failedPairs->isEmpty() ? QString() : QStringLiteral("仍有 %1 组失败项待补发").arg(failedPairs->size()));
  uwbAutoCancelled_ = false;
}

void AppWindow::onSetSampleRateClicked(){
  // 弹窗选择 00-06 对应采样率，并将第9字节设置为对应值
  QStringList items;
  items << QStringLiteral("00 为 2000 SPS")
        << QStringLiteral("01 为 1200 SPS")
        << QStringLiteral("02 为 660 SPS")
        << QStringLiteral("03 为 350 SPS")
        << QStringLiteral("04 为 180 SPS")
        << QStringLiteral("05 为 90 SPS")
        << QStringLiteral("06 为 40 SPS");
  bool ok=false;
  QString sel = QInputDialog::getItem(this, QStringLiteral("设置采样率"),
                                      QStringLiteral("选择采样率:\n00=2000, 01=1200, 02=660, 03=350, 04=180, 05=90, 06=40"),
                                      items, 0, false, &ok);
  if (!ok) return;
  int idx = items.indexOf(sel);
  if (idx < 0 || idx > 6){ appendLog(QStringLiteral("无效的采样率选择")); return; }

  // 19字节 AT 帧：AT+SR，index8 设置为 0x00-0x06
  std::vector<uint8_t> pkt = {
    0x41,0x54,0x2B,0x00,
    0x53,0x52,0x00,0x00,
    0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,
    0x45,0x41,0x54
  };
  pkt[8] = static_cast<uint8_t>(idx & 0xFF);
  pkt[16] = 'E'; pkt[17] = 'A'; pkt[18] = 'T';
  auto resp = QMessageBox::question(this, QStringLiteral("是否群发"), QStringLiteral("是否将采样率设置群发到所有在线设备？"), QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  const bool groupSend = (resp == QMessageBox::Yes);

  const QStringList targets = resolveUiActionTargets(groupSend);
  if (targets.isEmpty()) return;
  if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+SR"), QString::number(idx), targets, groupSend, QStringLiteral("ui-send-sr"))) {
    return;
  }

  auto log_one = [this, idx](const QString& ip){
    const QString disp = ip_uuid_suffix_.value(ip, ip);
    static const int kSpsByCode[] = {2000, 1200, 660, 350, 180, 90, 40};
    const QString msg = QStringLiteral("[SR] 已请求设置采样率到 %1，code=%2，对应=%3 SPS")
      .arg(disp)
      .arg(idx, 2, 10, QLatin1Char('0'))
      .arg(kSpsByCode[idx]);
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  };

  for (const auto& ip : targets) log_one(ip);
  if (groupSend) {
    const QString msg = QStringLiteral("[SR] 群发请求完成，目标数=%1").arg(targets.size());
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  }
}

void AppWindow::onSetGainClicked(){
  QDialog dlg(this);
  dlg.setWindowTitle(QString::fromUtf8("设置增益"));
  QFormLayout form(&dlg);
  QComboBox modeCombo(&dlg);
  modeCombo.addItem(QString::fromUtf8("mode0: 1220 gain (0-7)"), 0);
  modeCombo.addItem(QString::fromUtf8("mode1: gain resistance (17-127)"), 1);
  modeCombo.addItem(QString::fromUtf8("mode2: offset resistance (0-127)"), 2);
  modeCombo.addItem(QString::fromUtf8("mode3: tpl1401 gain position (0-255)"), 3);
  modeCombo.addItem(QString::fromUtf8("mode4: tpl1401 offset position (0-255)"), 4);

  QLabel valueLabel(QString::fromUtf8("参数值 (0-7):"), &dlg);
  QSpinBox gainSpin(&dlg);

  auto updateModeRange = [&modeCombo, &gainSpin, &valueLabel]() {
    const int mode = modeCombo.currentData().toInt();
    switch (mode) {
      case 0:
        gainSpin.setRange(0, 7);
        if (gainSpin.value() < 0 || gainSpin.value() > 7) gainSpin.setValue(0);
        valueLabel.setText(QString::fromUtf8("参数值 (0-7):"));
        break;
      case 1:
        gainSpin.setRange(17, 127);
        if (gainSpin.value() < 17 || gainSpin.value() > 127) gainSpin.setValue(17);
        valueLabel.setText(QString::fromUtf8("参数值 (17-127):"));
        break;
      case 2:
        gainSpin.setRange(0, 127);
        if (gainSpin.value() < 0 || gainSpin.value() > 127) gainSpin.setValue(0);
        valueLabel.setText(QString::fromUtf8("参数值 (0-127):"));
        break;
      case 3:
      case 4:
        gainSpin.setRange(0, 255);
        if (gainSpin.value() < 0 || gainSpin.value() > 255) gainSpin.setValue(0);
        valueLabel.setText(QString::fromUtf8("参数值 (0-255):"));
        break;
      default:
        gainSpin.setRange(0, 7);
        gainSpin.setValue(0);
        valueLabel.setText(QString::fromUtf8("参数值:"));
        break;
    }
  };

  updateModeRange();
  QObject::connect(&modeCombo, &QComboBox::currentIndexChanged, &dlg, [updateModeRange](int) {
    updateModeRange();
  });

  form.addRow(QString::fromUtf8("模式:"), &modeCombo);
  form.addRow(&valueLabel, &gainSpin);
  QDialogButtonBox btns(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, Qt::Horizontal, &dlg);
  form.addRow(&btns);
  QObject::connect(&btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  QObject::connect(&btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  if (dlg.exec() != QDialog::Accepted) return;

  const quint32 mode = static_cast<quint32>(modeCombo.currentData().toUInt());
  const quint32 par = static_cast<quint32>(gainSpin.value());
  const quint64 para = (static_cast<quint64>(par) << 32) | static_cast<quint64>(mode);

  auto resp = QMessageBox::question(this, QStringLiteral("是否群发"), QStringLiteral("是否将增益设置群发到所有在线设备？"), QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  const bool groupSend = (resp == QMessageBox::Yes);

  const QStringList targets = resolveUiActionTargets(groupSend);
  if (targets.isEmpty()) return;
  if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+GAIN"), QStringLiteral("0x%1").arg(para, 0, 16).toUpper(), targets, groupSend, QStringLiteral("ui-send-gain"))) {
    return;
  }

  // mode3/model3 是设备二级增益；上位机主动下发成功请求后立即写入波形标签缓存，
  // 不等待设备再次回报状态。其它 mode 是电阻/偏置参数，不覆盖二级增益。
  if (mode == 3) {
    for (const auto& ip : targets) waveGainOverrideByIp_.insert(ip, static_cast<int>(par));
    scheduleWavePlotRefresh(true);
  }

  auto log_one = [this, mode, par](const QString& ip){
    const QString disp = ip_uuid_suffix_.value(ip, ip);
    const QString msg = QString::fromUtf8("[GAIN] 已请求设置参数到 %1，mode=%2, par=%3").arg(disp).arg(mode).arg(par);
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  };

  for (const auto& ip : targets) log_one(ip);
  if (groupSend) {
    const QString msg = QStringLiteral("[GAIN] 群发请求完成，目标数=%1").arg(targets.size());
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  }
}

void AppWindow::onSetSleepClicked(){
  QDialog dlg(this);
  dlg.setWindowTitle(QString::fromUtf8("设置持久化睡眠配置"));
  QFormLayout form(&dlg);

  QLineEdit waitEdit(&dlg);
  waitEdit.setPlaceholderText(QStringLiteral("0 或至少 60"));
  waitEdit.setText(QStringLiteral("60"));

  QLineEdit sleepEdit(&dlg);
  sleepEdit.setPlaceholderText(QStringLiteral("0 表示不使用 RTC 唤醒"));
  sleepEdit.setText(QStringLiteral("60"));

  form.addRow(QString::fromUtf8("自动睡眠倒计时(秒，0 或至少 60):"), &waitEdit);
  form.addRow(QString::fromUtf8("RTC 唤醒时间(秒，0 表示禁用):"), &sleepEdit);

  QDialogButtonBox btns(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, Qt::Horizontal, &dlg);
  form.addRow(&btns);
  QObject::connect(&btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  QObject::connect(&btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  if (dlg.exec() != QDialog::Accepted) return;

  bool waitOk = false;
  bool sleepOk = false;
  const qulonglong waitSecs = waitEdit.text().trimmed().toULongLong(&waitOk, 10);
  const qulonglong sleepSecs = sleepEdit.text().trimmed().toULongLong(&sleepOk, 10);
  const qulonglong maxUint32 = 0xFFFFFFFFULL;
  if (!waitOk || !sleepOk || waitSecs > maxUint32 || sleepSecs > maxUint32
      || (waitSecs != 0 && waitSecs < 60)) {
    QMessageBox::warning(this,
                         QStringLiteral("参数无效"),
                         QStringLiteral("自动睡眠倒计时只能为 0 或至少 60 秒；RTC 唤醒时间可为 0，两个参数最大为 4294967295。"));
    return;
  }

  const quint64 para = (static_cast<quint64>(waitSecs) << 32) | static_cast<quint64>(sleepSecs);

  auto resp = QMessageBox::question(this,
                                    QStringLiteral("是否群发"),
                                    QStringLiteral("是否将睡眠时间设置群发到所有在线设备？"),
                                    QMessageBox::Yes | QMessageBox::No,
                                    QMessageBox::No);
  const bool groupSend = (resp == QMessageBox::Yes);

  const QStringList targets = resolveUiActionTargets(groupSend);
  if (targets.isEmpty()) return;
  if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+SLPC"), QStringLiteral("0x%1").arg(para, 0, 16).toUpper(), targets, groupSend, QStringLiteral("ui-send-slpc"))) {
    return;
  }

  auto log_one = [this, waitSecs, sleepSecs, para](const QString& ip){
    const QString disp = ip_uuid_suffix_.value(ip, ip);
    const QString paraHex = QStringLiteral("0x") + QString::number(para, 16).rightJustified(16, QLatin1Char('0')).toUpper();
    const QString msg = QString::fromUtf8("[SLPC] 已请求设置到 %1，自动睡眠=%2秒，RTC唤醒=%3秒，para=%4，等待设备确认")
                            .arg(disp)
                            .arg(waitSecs)
                            .arg(sleepSecs)
                            .arg(paraHex);
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  };

  for (const auto& ip : targets) log_one(ip);
  if (groupSend) {
    const QString msg = QStringLiteral("[SLPC] 群发请求已发送，目标数=%1，正在等待设备确认").arg(targets.size());
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  }
}

void AppWindow::onSetOffsetClicked(){
  bool ok = false;
  const int offset = QInputDialog::getInt(this,
    QStringLiteral("设置偏移"),
    QStringLiteral("请输入偏移值:"),
    0,
    -2147483647,
    2147483647,
    1,
    &ok);
  if (!ok) return;

  const qint64 value = static_cast<qint64>(offset);
  const quint64 encodedValue = static_cast<quint64>(value);

  auto resp = QMessageBox::question(this, QStringLiteral("是否群发"), QStringLiteral("是否将偏移设置群发到所有在线设备？"), QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  const bool groupSend = (resp == QMessageBox::Yes);

  const QStringList targets = resolveUiActionTargets(groupSend);
  if (targets.isEmpty()) return;
  if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+OFF"), QStringLiteral("0x%1").arg(encodedValue, 0, 16).toUpper(), targets, groupSend, QStringLiteral("ui-send-offset"))) {
    return;
  }

  auto log_one = [this, offset](const QString& ip){
    const QString sfx = ip_uuid_suffix_.value(ip);
    const QString disp = sfx.isEmpty() ? ip : sfx;
    const QString msg = QString::fromUtf8("[OFFSET] 已请求设置偏移 %1 到 %2").arg(offset).arg(disp);
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  };

  for (const auto& ip : targets) log_one(ip);
  if (groupSend) {
    const QString msg = QString::fromUtf8("[OFFSET] 群发请求完成，目标数=%1").arg(targets.size());
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  }
}

  // —— WIFI 管理：修改触发阈值（change_para -> AT+ADS LE64 值，EAT） ——
  void AppWindow::onChangeParaClicked(){
    bool ok=false;
    const int value = QInputDialog::getInt(this,
                                           QStringLiteral("修改触发阈值"),
                                           QStringLiteral("请输入要修改的触发阈值 (0-4000):"),
                                           0, 0, 4000, 1, &ok);
    if (!ok){ if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[阈值] 已取消")); return; }

    // 询问是否群发
    auto resp = QMessageBox::question(this, QStringLiteral("是否群发"), QStringLiteral("是否将阈值设置群发到所有在线设备？"), QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    const bool groupSend = (resp == QMessageBox::Yes);

    const QStringList targets = resolveUiActionTargets(groupSend, true, QStringLiteral("缺少目标IP"), QStringLiteral("请先选择一个在线设备 IP"));
    if (targets.isEmpty()) return;
    if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+ADS"), QString::number(value), targets, groupSend, QStringLiteral("ui-ads-set"))) {
      return;
    }

    auto log_one = [this, value](const QString& ip){
      const QString disp = ip_uuid_suffix_.value(ip, ip);
      const QString msg = QStringLiteral("[阈值] 已请求设置到 %1 值=%2").arg(disp).arg(value);
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    };

    for (const auto& ip : targets) log_one(ip);
    if (groupSend) {
      const QString msg = QStringLiteral("[阈值] 群发完成，目标数=%1").arg(targets.size());
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    }
  }

  // —— WIFI 管理：请求版本（request_version -> AT+OTA 0） ——
  void AppWindow::onRequestVersionClicked(){
    const QStringList targets = resolveUiActionTargets(false, true, QStringLiteral("缺少目标IP"), QStringLiteral("请先选择一个在线设备 IP"));
    if (targets.isEmpty()) return;
    if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+OTA"), QStringLiteral("0"), targets, false, QStringLiteral("ui-ver-req"))) {
      return;
    }
    const QString disp = ip_uuid_suffix_.value(targets.first(), targets.first());
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[VER] 已请求版本查询 -> %1").arg(disp));
  }

  // —— WIFI 管理：NTP 时间同步群发（pushButton_6 -> AT+NTP 0） ——
  void AppWindow::onPushButton6Clicked(){
    const QStringList targets = resolveUiActionTargets(true, false);
    if (targets.isEmpty()) {
      appendLog(QStringLiteral("当前没有可执行 NTP 同步的在线设备"));
      return;
    }
    if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+NTP"), QStringLiteral("0"), targets, true, QStringLiteral("ui-ntp-broadcast"))) {
      return;
    }
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[NTP] 已请求后端群发时间同步"));
  }

  // —— WIFI 管理：PPS 时间同步（pps_time -> AT+PPS 0 单发） ——
  void AppWindow::onPpsTimeClicked(){
    const QStringList targets = resolveUiActionTargets(false, true, QStringLiteral("缺少目标IP"), QStringLiteral("请先选择一个在线设备 IP"));
    if (targets.isEmpty()) return;
    if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+PPS"), QStringLiteral("0"), targets, false, QStringLiteral("ui-pps"))) {
      return;
    }
    const QString disp = ip_uuid_suffix_.value(targets.first(), targets.first());
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[PPS] 已请求时间同步 -> %1").arg(disp));
  }

  // —— 自动调节：UI 开关与参数下发 ——
  void AppWindow::onAdjustmentModeClicked(){
    appendWaveDebug(QStringLiteral("ADJUST CLICK before=%1 socket=%2 stream=%3 rxBuffer=%4 received=%5 cached=%6")
      .arg(adjustment_mode_on_).arg(sock_ && sock_->state() == QAbstractSocket::ConnectedState)
      .arg(data_stream_enabled_).arg(rx_.size()).arg(waveDebugReceived_).arg(waveDebugCached_));
    if (!adjustment_mode_on_){
      // Keep the default cooldown.  A zero interval lets every incoming DAT
      // frame issue another GAIN command, which competes with live sampling.
      adjust_cooldown_ms_ = std::max(200, adjust_cooldown_ms_);
      QJsonObject p;
      p["ips"] = QString::fromLatin1("all");
      p["cooldown_ms"] = QString::number(adjust_cooldown_ms_);
      QJsonObject o; o["kind"]="request"; o["id"]="ui-adj-start"; o["action"]="adjust_mode_start"; o["params"]=p; sendJson(o);
      adjustment_mode_on_ = true;
      if (ui_.adjustment_mode) ui_.adjustment_mode->setText(QString::fromUtf8("关闭自动调节"));
      if (ui_.sys_status_texts_3) {
        ui_.sys_status_texts_3->append(
          QString::fromUtf8("[ADJ] 已请求开启自动调节（默认群发） 调节间隔=%1ms；先设最低灵敏度后测量；无震动不调，目标峰值为2/3满量程，复测达标或达到次数上限后停止该设备调节")
            .arg(adjust_cooldown_ms_));
      }
    } else {
      // 关闭：简化处理为全部关闭
      QJsonObject p; p["ips"] = QString::fromLatin1("all");
      QJsonObject o; o["kind"]="request"; o["id"]="ui-adj-stop"; o["action"]="adjust_mode_stop"; o["params"]=p; sendJson(o);
      adjustment_mode_on_ = false;
      if (ui_.adjustment_mode) ui_.adjustment_mode->setText(QString::fromUtf8("开启自动调节"));
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QString::fromUtf8("[ADJ] 已请求关闭自动调节"));
    }
  }

// —— WIFI 管理：LED 闪灯（对选中设备发送 AT+LED 19B）——
void AppWindow::onLedFlashClicked(){
  const QStringList targets = resolveUiActionTargets(false, true, QStringLiteral("缺少目标IP"), QStringLiteral("请先选择一个在线设备 IP"));
  if (targets.isEmpty()) return;
  if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+LED"), QStringLiteral("0"), targets, false, QStringLiteral("ui-led-flash"))) {
    return;
  }
  const QString disp = ip_uuid_suffix_.value(targets.first(), targets.first());
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[LED] 已请求闪烁 -> %1").arg(disp));
}

// —— WIFI 管理：发送 OTA 固件（参考 wave 的 OTA.cpp，UI -> 后端) ——
void AppWindow::resetOtaUploadSession(const QStringList& targets){
  uploadIdentities_.clear();
  for (const auto& ip : targets) uploadIdentities_.insert(ip, tunnelKeyForIp(ip));
  otaUploadTargets_ = targets;
  otaUploadCompletedTargets_.clear();
  otaPendingBatchTargets_ = targets;
  otaActiveBatchTargets_.clear();
  otaUploadCurrentBatchIndex_ = 0;
  otaUploadTotalBatchCount_ = targets.isEmpty()
    ? 0
    : ((targets.size() + otaUploadBatchSize_ - 1) / otaUploadBatchSize_);
  otaUploadTrackingActive_ = !targets.isEmpty();
  otaUploadFlashPromptShown_ = false;

  if (otaDlg_) {
    otaDlg_->resetSession();
    for (const auto& ip : targets) {
      const QString disp = ip_uuid_suffix_.value(ip, ip);
      otaDlg_->ensureTarget(ip, tr("%1 (%2)").arg(disp, ip));
      otaDlg_->setStatus(ip, tr("等待发送"));
    }
  }

  refreshOtaOverallProgress();
}

void AppWindow::refreshOtaOverallProgress(){
  if (!otaDlg_) return;
  otaDlg_->updateOverallProgress(
    otaUploadCompletedTargets_.size(),
    otaUploadTargets_.size(),
    otaUploadCurrentBatchIndex_,
    otaUploadTotalBatchCount_);
}

void AppWindow::startNextOtaUploadBatch(){
  if (!otaUploadTrackingActive_) {
    refreshOtaOverallProgress();
    return;
  }

  const int availableSlots = qMax(0, otaUploadBatchSize_ - otaActiveBatchTargets_.size());
  QStringList newlyStarted;
  while (newlyStarted.size() < availableSlots && !otaPendingBatchTargets_.isEmpty()) {
    const QString ip = otaPendingBatchTargets_.takeFirst();
    if (ip.isEmpty() || otaActiveBatchTargets_.contains(ip)) continue;
    if (!controlTargetValid(ip, uploadIdentities_.value(ip)) || tunnelOtaBusy(uploadIdentities_.value(ip))) {
      if (otaDlg_) otaDlg_->setStatus(ip, tr("已跳过：设备离线、身份改变或忙"));
      continue;
    }
    otaActiveBatchTargets_.append(ip);
    newlyStarted.append(ip);
  }

  const int startedCount = otaUploadTargets_.size() - otaPendingBatchTargets_.size();
  otaUploadCurrentBatchIndex_ = startedCount > 0
    ? qMin(otaUploadTotalBatchCount_, (startedCount + otaUploadBatchSize_ - 1) / otaUploadBatchSize_)
    : 0;
  refreshOtaOverallProgress();

  for (const auto& ip : newlyStarted) {
    setTunnelOtaState(ip, QStringLiteral("uploading"), QStringLiteral("开始上传"));
    QJsonObject p;
    p["ip"] = ip;
    p["firmware_b64"] = otaUploadFirmwareB64_;
    p["packet_size"] = QString::number(otaUploadPacketSize_);
    p["slot"] = QString::number(otaUploadSlot_);
    QJsonObject o;
    o["kind"] = "request";
    o["id"] = QStringLiteral("ui-ota-start-") + ip;
    o["action"] = "ota_start";
    o["params"] = p;
    sendJson(o);

    if (otaDlg_) {
      otaDlg_->appendNote(ip, QStringLiteral("开始发送，当前并发 %1/%2 台")
        .arg(otaActiveBatchTargets_.size())
        .arg(otaUploadBatchSize_));
    }
  }

  const QString msg = QStringLiteral("[OTA] 已补入 %1 台，当前并发 %2/%3 台，剩余待发送 %4 台")
    .arg(newlyStarted.size())
    .arg(otaActiveBatchTargets_.size())
    .arg(otaUploadBatchSize_)
    .arg(otaPendingBatchTargets_.size());
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
}

void AppWindow::onSendOtaClicked(){
  if (tunnelMeasuring_ || !otaActiveBatchTargets_.isEmpty()) return;
  // OTA 配置统一在一个窗口完成。结果码：1=单发，2=群发，0=取消。
  QSettings settings("dss","uwb_station_lite");
  QDialog config(this);
  config.setWindowTitle(QStringLiteral("发送 OTA 固件"));
  config.setMinimumWidth(640);

  auto *form = new QFormLayout(&config);
  auto *fileEdit = new QLineEdit(&config);
  fileEdit->setText(settings.value("ota/last_path").toString());
  fileEdit->setPlaceholderText(QStringLiteral("请选择 .bin 固件文件"));
  auto *browse = new QPushButton(QStringLiteral("浏览…"), &config);
  auto *fileRow = new QHBoxLayout;
  fileRow->addWidget(fileEdit, 1);
  fileRow->addWidget(browse);
  auto *fileWidget = new QWidget(&config);
  fileWidget->setLayout(fileRow);
  form->addRow(QStringLiteral("固件文件"), fileWidget);

  auto *slotSpin = new QSpinBox(&config);
  slotSpin->setRange(1, 5);
  slotSpin->setValue(settings.value("ota/last_slot", 1).toInt());
  form->addRow(QStringLiteral("保存槽位"), slotSpin);

  auto *packetSpin = new QSpinBox(&config);
  packetSpin->setRange(5 * 1024, 5 * 1024);
  packetSpin->setSuffix(QStringLiteral(" 字节"));
  form->addRow(QStringLiteral("包总长度"), packetSpin);

  const QStringList selected = selected_ips2_.isEmpty()
    ? (selected_ip2_.isEmpty() ? QStringList() : QStringList{selected_ip2_})
    : selected_ips2_;
  auto *targetHint = new QLabel(&config);
  targetHint->setWordWrap(true);
  targetHint->setText(QStringLiteral("上传至当前选中的 %1 台设备。").arg(selected.size()));
  form->addRow(QStringLiteral("发送范围"), targetHint);

  auto *error = new QLabel(&config);
  error->setStyleSheet(QStringLiteral("color:#B42318;"));
  error->setWordWrap(true);
  form->addRow(QString(), error);

  auto *buttons = new QHBoxLayout;
  buttons->addStretch(1);
  auto *cancel = new QPushButton(QStringLiteral("取消"), &config);
  auto *single = new QPushButton(QStringLiteral("上传到所选设备"), &config);
  auto *broadcast = new QPushButton(QStringLiteral("群发"), &config);
  single->setToolTip(selected.isEmpty() ? QStringLiteral("点击后选择单个目标设备") : QStringLiteral("发送到当前选中的设备"));
  buttons->addWidget(cancel);
  buttons->addWidget(single);
  broadcast->hide();
  form->addRow(QString(), buttons);

  connect(browse, &QPushButton::clicked, &config, [&, fileEdit]() {
    const QString chosen = QFileDialog::getOpenFileName(&config, QStringLiteral("选择 OTA 固件 bin 文件"),
      fileEdit->text(), QStringLiteral("固件 (*.bin);;所有文件 (*.*)"));
    if (!chosen.isEmpty()) fileEdit->setText(chosen);
  });
  const auto acceptConfig = [&](int result) {
    const QString path = fileEdit->text().trimmed();
    if (path.isEmpty()) { error->setText(QStringLiteral("请选择 OTA 固件文件。")); return; }
    const QFileInfo info(path);
    if (!info.isFile() || !info.isReadable()) { error->setText(QStringLiteral("固件文件不存在或不可读：%1").arg(path)); return; }
    config.done(result);
  };
  connect(cancel, &QPushButton::clicked, &config, &QDialog::reject);
  connect(single, &QPushButton::clicked, &config, [&, acceptConfig]() { acceptConfig(1); });
  connect(broadcast, &QPushButton::clicked, &config, [&, acceptConfig]() { acceptConfig(2); });

  const int action = config.exec();
  if (action == 0) { if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[OTA] 用户取消")); return; }
  const bool groupSend = (action == 2);
  const QString file = fileEdit->text().trimmed();
  const int slot = slotSpin->value();
  const size_t packetSize = static_cast<size_t>(packetSpin->value());
  QStringList targets;
  if (groupSend) {
    for (const auto& ip : lastSensors_) if (should_send_to_ip(ip)) targets << ip;
  } else {
    targets = selected;
    if (targets.isEmpty()) { const QString ip = pickTargetIp(); if (!ip.isEmpty()) targets << ip; }
  }
  targets.removeDuplicates();
  if (targets.isEmpty()){ QMessageBox::information(this, QStringLiteral("无匹配设备"), QStringLiteral("没有可发送的目标")); return; }

  startOtaUpload(targets, file, slot, static_cast<int>(packetSize));
}

void AppWindow::startOtaUpload(const QStringList& targets, const QString& file, int slot, int packetSize){
  if (targets.isEmpty() || tunnelMeasuring_ || !otaActiveBatchTargets_.isEmpty() || !otaPendingBatchTargets_.isEmpty() || !otaResendQueue_.isEmpty()) return;
  QSettings settings("dss", "uwb_station_lite");
  settings.setValue("ota/last_path", QFileInfo(file).absolutePath());
  settings.setValue("ota/last_slot", slot);
  settings.setValue("ota/last_packet_size", static_cast<int>(packetSize));
  settings.sync();

  QFile f(file);
  if (!f.open(QIODevice::ReadOnly)){ QMessageBox::warning(this, QString::fromUtf8("无法打开"), file); return; }
  const QByteArray bin = f.readAll();
  if (f.error() != QFileDevice::NoError || bin.size() != f.size()) { QMessageBox::warning(this, tr("固件读取不完整"), file); return; }
  f.close();
  if (bin.isEmpty()){ QMessageBox::warning(this, QString::fromUtf8("文件为空"), file); return; }

  const QString b64 = QString::fromLatin1(bin.toBase64());
  otaUploadSlot_ = slot;
  otaUploadFirmwareB64_ = b64;
  otaUploadPacketSize_ = static_cast<int>(packetSize);

  // 至此用户已完成是否群发等选择，再弹出 OTA 进度窗口
  if (!otaDlg_) {
    otaDlg_ = new OtaDialog(this);
    connect(otaDlg_, &OtaDialog::resendRequested, this, [this](const QString& ip) {
      resendOtaToTarget(ip);
    });
    connect(otaDlg_, &OtaDialog::resendIncompleteRequested, this, [this](const QStringList& ips) {
      if (ips.isEmpty()) {
        const QString msg = QStringLiteral("[OTA] 当前没有进度未到 100% 的设备，无需一键重发");
        if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
        return;
      }
      QStringList queuedTargets;
      for (const auto& ip : ips) {
        const QString normalizedIp = normalizeDeviceKey(ip).trimmed();
        if (normalizedIp.isEmpty()) continue;
        if (!queuedTargets.contains(normalizedIp)) queuedTargets.append(normalizedIp);
      }
      enqueueOtaResends(queuedTargets);
      const QString msg = QStringLiteral("[OTA] 已将 %1 台未完成设备加入重发队列，按间隔逐台发送").arg(queuedTargets.size());
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    });
    connect(otaDlg_, &OtaDialog::burnCompletedRequested, this, [this](const QStringList& ips) {
      if (ips.isEmpty()) {
        const QString msg = QStringLiteral("[OTA] 当前没有已完成固件发送的设备，暂不发送烧录指令");
        if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
        return;
      }
      if (QMessageBox::question(this, tr("确认烧录"), tr("对已完成发送的 %1 台设备烧录槽位 %2 并重启？")
          .arg(ips.size()).arg(otaUploadSlot_), QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) return;
      for (const auto& ip : ips) {
        if (!otaUploadCompletedTargets_.contains(ip) || !controlTargetValid(ip, uploadIdentities_.value(ip)) ||
            tunnelOtaPhases_.value(uploadIdentities_.value(ip)) != "staged") {
          QMessageBox::warning(this, tr("未烧录"), tr("%1 身份或升级状态已改变，请重新核对。").arg(ip));
          return;
        }
      }
      triggerOtaSdFlashForTargets(ips, otaUploadSlot_, true);
    });
  }
  otaDlg_->show(); otaDlg_->raise(); otaDlg_->activateWindow();

  resetOtaUploadSession(targets);
  const QString modeText = (targets.size() > otaUploadBatchSize_)
    ? QStringLiteral("最多 %1 台滚动并发发送").arg(otaUploadBatchSize_)
    : QStringLiteral("单组发送");
  const QString dispatchMsg = QStringLiteral("[OTA] 本次共 %1 台设备，%2，共 %3 组")
    .arg(targets.size())
    .arg(modeText)
    .arg(qMax(otaUploadTotalBatchCount_, 1));
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(dispatchMsg); else appendLog(dispatchMsg);
  startNextOtaUploadBatch();
}

void AppWindow::resendOtaToTarget(const QString& ip){
  if (tunnelMeasuring_) return;
  const QString normalizedIp = normalizeDeviceKey(ip).trimmed();
  if (normalizedIp.isEmpty()) return;
  if (!controlTargetValid(normalizedIp, uploadIdentities_.value(normalizedIp)) ||
      otaActiveBatchTargets_.contains(normalizedIp) || otaPendingBatchTargets_.contains(normalizedIp) ||
      tunnelOtaBusy(uploadIdentities_.value(normalizedIp))) {
    if (otaDlg_) otaDlg_->appendNote(normalizedIp, tr("未重发：离线、身份变化或设备忙"));
    return;
  }
  if (otaUploadFirmwareB64_.isEmpty() || otaUploadPacketSize_ <= 0 || otaUploadSlot_ <= 0) {
    const QString msg = QStringLiteral("[OTA] 无可重发的固件上下文，请重新选择一次 OTA 固件后再重发");
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    if (otaDlg_) otaDlg_->appendNote(normalizedIp, msg);
    return;
  }

  otaActiveBatchTargets_.append(normalizedIp);
  otaUploadCompletedTargets_.remove(normalizedIp);
  if (otaDlg_) otaDlg_->updateProgress(normalizedIp, 0, 0);
  otaUploadTrackingActive_ = !otaUploadTargets_.isEmpty();
  otaUploadFlashPromptShown_ = false;
  refreshOtaOverallProgress();

  QJsonObject p;
  p["ip"] = normalizedIp;
  p["firmware_b64"] = otaUploadFirmwareB64_;
  p["packet_size"] = QString::number(otaUploadPacketSize_);
  p["slot"] = QString::number(otaUploadSlot_);
  QJsonObject o;
  o["kind"] = "request";
  o["id"] = QStringLiteral("ui-ota-resend-") + normalizedIp;
  o["action"] = "ota_start";
  o["params"] = p;
  setTunnelOtaState(normalizedIp, QStringLiteral("uploading"), QStringLiteral("重新上传"));
  sendJson(o);

  const QString disp = ip_uuid_suffix_.value(normalizedIp, normalizedIp);
  const QString msg = QStringLiteral("[OTA] 已请求重发固件 -> %1，槽位=%2，包长=%3")
    .arg(disp)
    .arg(otaUploadSlot_)
    .arg(otaUploadPacketSize_);
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
  if (otaDlg_) {
    otaDlg_->ensureTarget(normalizedIp, disp);
    otaDlg_->appendNote(normalizedIp, QStringLiteral("已点击重发，重新下发 OTA 固件"));
  }
}

void AppWindow::enqueueOtaResends(const QStringList& ips){
  if (ips.isEmpty()) return;
  if (!otaResendTimer_) {
    otaResendTimer_ = new QTimer(this);
    otaResendTimer_->setInterval(80);
    connect(otaResendTimer_, &QTimer::timeout, this, &AppWindow::dispatchNextOtaResend);
  }
  for (const auto& ip : ips) {
    const QString normalized = normalizeDeviceKey(ip).trimmed();
    if (normalized.isEmpty() || otaResendQueue_.contains(normalized)) continue;
    otaResendQueue_.enqueue(normalized);
  }
  if (!otaResendQueue_.isEmpty() && !otaResendTimer_->isActive()) {
    dispatchNextOtaResend();
    if (!otaResendQueue_.isEmpty()) otaResendTimer_->start();
  }
}

void AppWindow::dispatchNextOtaResend(){
  if (otaResendQueue_.isEmpty()) {
    if (otaResendTimer_) otaResendTimer_->stop();
    return;
  }
  resendOtaToTarget(otaResendQueue_.dequeue());
  if (otaResendQueue_.isEmpty() && otaResendTimer_) otaResendTimer_->stop();
}

void AppWindow::triggerOtaSdFlashForTargets(const QStringList& targets, int slot, bool useBroadcastRequest){
  if (targets.isEmpty() || tunnelMeasuring_) return;
  for (const auto& ip : targets) {
    const auto key = tunnelKeyForIp(ip);
    const auto phase = tunnelOtaPhases_.value(key);
    if (!controlTargetValid(ip, key) || otaPendingBatchTargets_.contains(ip) || phase == "uploading" ||
        phase == "flashing" || phase == "version_check") {
      tunnelOtaStatus_->setText(tr("设备不可用或正在升级，本次未烧录。"));
      return;
    }
  }
  ++flashBatch_;
  for (int row = flashRows_->rowCount() - 1; row >= 0; --row) {
    const auto phase = tunnelOtaPhases_.value(flashRows_->item(row, 0)->text());
    if (phase != "flashing" && phase != "version_check") flashRows_->removeRow(row);
  }
  for (const auto& ip : targets) {
    const auto key = tunnelKeyForIp(ip);
    setTunnelOtaState(ip, QStringLiteral("flashing"), tr("已请求烧录槽位 %1，等待设备重连").arg(slot));
    const int row = flashRows_->rowCount();
    flashRows_->insertRow(row);
    flashRows_->setItem(row, 0, new QTableWidgetItem(key));
    flashRows_->setItem(row, 1, new QTableWidgetItem(ip));
    flashRows_->setItem(row, 2, new QTableWidgetItem(tunnelOtaMessages_.value(key)));
    if (otaDlg_ && uploadIdentities_.value(ip) == key) otaDlg_->setStaged(ip, false);
  }
  flashProgress_->show();
  flashProgress_->raise();

  // Project OTA must carry one verified identity per request.
  if (useBroadcastRequest && projectId_.isEmpty()) {
    QJsonArray targetArray;
    for (const auto& ip : targets) targetArray.push_back(ip);
    QJsonObject p;
    p["slot"] = QString::number(slot);
    p["retry_attempts"] = QStringLiteral("3");
    p["retry_delay_ms"] = QStringLiteral("50");
    p["targets"] = targetArray;
    QJsonObject o;
    o["kind"] = "request";
    const auto id = QStringLiteral("ui-ota-sd-group-%1").arg(flashBatch_);
    flashRequests_.insert(id, targets);
    o["id"] = id;
    o["action"] = "ota_sd_flash_broadcast";
    o["params"] = p;
    sendJson(o);
    if (ui_.sys_status_texts_3) {
      ui_.sys_status_texts_3->append(QStringLiteral("[OTA] 已对 %1 台设备群发烧录指令，槽位=%2 (对应烧录参数 0x%3)")
        .arg(targets.size())
        .arg(slot)
        .arg(QString::number(0x06 + std::max(0, slot - 1), 16).toUpper().rightJustified(2, QLatin1Char('0'))));
    }
    return;
  }

  int sent = 0;
  for (const auto& ip : targets) {
    QJsonObject p;
    p["ip"] = ip;
    p["slot"] = QString::number(slot);
    QJsonObject o;
    o["kind"] = "request";
    const auto id = QStringLiteral("ui-ota-sd-target-%1-%2").arg(flashBatch_).arg(ip);
    flashRequests_.insert(id, QStringList{ip});
    o["id"] = id;
    o["action"] = "ota_sd_flash";
    o["params"] = p;
    sendJson(o);
    ++sent;
  }
  if (ui_.sys_status_texts_3) {
    ui_.sys_status_texts_3->append(QStringLiteral("[OTA] 已下发烧录指令，共 %1 台，槽位=%2 (对应烧录参数 0x%3)")
      .arg(sent)
      .arg(slot)
      .arg(QString::number(0x06 + std::max(0, slot - 1), 16).toUpper().rightJustified(2, QLatin1Char('0'))));
  }
}

void AppWindow::maybePromptOtaFlashAfterUpload(){
  if (!otaUploadTrackingActive_ || otaUploadFlashPromptShown_ || otaUploadTargets_.isEmpty()) return;

  for (const auto& ip : otaUploadTargets_) {
    if (!otaUploadCompletedTargets_.contains(ip)) return;
  }

  otaUploadFlashPromptShown_ = true;
  otaUploadTrackingActive_ = false;
  for (const auto& ip : otaUploadTargets_) {
    const auto key = uploadIdentities_.value(ip);
    if (tunnelOtaPhases_.value(key) != "staged" || stagedSlot_.value(key) != otaUploadSlot_) {
      appendLog(tr("[OTA] 本批有设备未确认写入，已跳过自动烧录提示。"));
      return;
    }
  }

  const auto answer = QMessageBox::question(this,
    QStringLiteral("OTA 发送完成"),
    QStringLiteral("OTA 固件已发送完成，是否仅对本批上传设备烧录并重启？\n保存位置=%1，对应烧录参数=0x%2")
      .arg(otaUploadSlot_)
      .arg(QString::number(0x06 + std::max(0, otaUploadSlot_ - 1), 16).toUpper().rightJustified(2, QLatin1Char('0'))),
    QMessageBox::Yes | QMessageBox::No,
    QMessageBox::No);

  if (answer == QMessageBox::Yes) {
    for (const auto& ip : otaUploadTargets_) {
      if (!controlTargetValid(ip, uploadIdentities_.value(ip)) || tunnelOtaPhases_.value(uploadIdentities_.value(ip)) != "staged") {
        QMessageBox::warning(this, tr("未烧录"), tr("%1 身份或升级状态已改变，请重新核对。").arg(ip));
        return;
      }
    }
    triggerOtaSdFlashForTargets(otaUploadTargets_, otaUploadSlot_, true);
  } else if (ui_.sys_status_texts_3) {
    ui_.sys_status_texts_3->append(QStringLiteral("[OTA] 固件发送完成，用户取消自动群发烧录指令。"));
  }
}

// —— WIFI 管理：OTA 烧录触发（从 SD 槽位，UI -> 后端）——
void AppWindow::onOtaFlashClicked(){
  if (lastSensors_.isEmpty()){ if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[OTA] 无在线设备，正在获取列表...")); requestList(); return; }
  bool ok=false; int slot = QInputDialog::getInt(this, QStringLiteral("选择 SD 卡槽"), QStringLiteral("请输入 SD 卡槽号 (1-5):"), 1, 1, 5, 1, &ok);
  if (!ok) return;
  auto q = QMessageBox::question(this, QStringLiteral("是否群发"), QStringLiteral("是否对所有在线设备群发 SD 烧录触发？"), QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  QStringList targets;
  if (q == QMessageBox::Yes){ for (const auto& ip : lastSensors_){ if (should_send_to_ip(ip)) targets << ip; } }
  else {
    if (!selected_ips2_.isEmpty()) targets = selected_ips2_;
    else if (!selected_ip2_.isEmpty()) targets << selected_ip2_;
    else { const QString ip = pickTargetIp(); if (!ip.isEmpty()) targets << ip; }
  }
  if (targets.isEmpty()){ QMessageBox::information(this, QStringLiteral("无匹配设备"), QStringLiteral("没有可发送的目标")); return; }
  triggerOtaSdFlashForTargets(targets, slot, q == QMessageBox::Yes);
}

// —— 保存历史 DAT 数据（一次性写入 data 目录，每设备一个文件） ——
void AppWindow::onSaveDataClicked(){
  QJsonObject p; // 无需参数，后端遍历所有设备写入 data
  QJsonObject o; o["kind"]="request"; o["id"]="ui-save-data"; o["action"]="save_data"; o["params"]=p; sendJson(o);
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QStringLiteral("[保存数据] 正在将历史数据写入 data 目录..."));
}

void AppWindow::onSetCsvClicked(){
  SetCsvDialog dlg(this);
  if (dlg.exec() == QDialog::Accepted){
    const QString msg = QStringLiteral("[set_csv] 坐标 CSV 已导出");
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg);
    else appendLog(msg);
  }
}

void AppWindow::appendSensorStatusCsvRow(const QJsonObject& data){
  const QString ip = normalizeDeviceKey(data.value("ip").toString());
  QString uuid6 = normalizeUuid6(data.value("uuid_suffix").toString());
  if (uuid6.isEmpty() && !ip.isEmpty()) uuid6 = normalizeUuid6(ip_uuid_suffix_.value(ip));
  const QString timeText = data.value("time").toString(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
  const QStringList cells = {
    uuid6,
    timeText,
    ip,
    QString::number(data.value("is_sampling").toInt()),
    QString::number(data.value("is_ntp").toInt()),
    QString::number(data.value("is_pps").toInt()),
    QString::number(data.value("is_uploading").toInt()),
    QString::number(data.value("is_writing_sdcard").toInt()),
    formatBatteryVoltageFromStatusRaw(static_cast<qint64>(data.value("battery_mv").toDouble())),
    formatSdcardFreeKb(data.value("sdcard_free_bytes").toString()),
    QString::number(data.value("gain").toInt()),
    formatStartupBeijingTime(data.value("startup_time_us").toString()),
    data.value("last_pps_time_us").toString(),
    data.value("protocol").toString(),
    data.value("frame_bytes").toString(),
    data.value("battery_raw").toString(),
    data.value("battery_percent").toString(),
    data.value("estimated_runtime_text").toString(),
    data.value("ads1220_pga_gain").toString(),
    data.value("tpl0401_gain_wiper").toString(),
    data.value("tpl1401_gain_position").toString(),
    data.value("tpl0401_offset_wiper").toString(),
    data.value("tpl1401_offset_position").toString(),
    data.value("state_word_hex").toString(),
    data.value("phase").toString(),
    data.value("acquisition").toString(),
    data.value("network").toString(),
    data.value("time_sync").toString(),
    data.value("storage").toString(),
    data.value("ota").toString(),
    data.value("power").toString(),
    data.value("uwb").toString(),
    data.value("output_sd").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
    data.value("output_tcp").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
    data.value("fault_adc").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
    data.value("fault_sd").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
    data.value("fault_uwb").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("fault_ota").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("request_id").toVariant().toString(),
     data.value("valid_mask").toVariant().toString(),
     data.value("firmware_version").toString(),
     data.value("last_sync_source_name").toString(),
     data.value("last_sync_time_us").toString(),
     data.value("sleep_phase_name").toString(),
     data.value("sleep_timer_active").toVariant().toString(),
     data.value("sleep_after_s").toVariant().toString(),
     data.value("wakeup_after_s").toVariant().toString(),
     data.value("sleep_remaining_s").toVariant().toString(),
     data.value("snapshot_mono_us").toString(),
     data.value("timer_trigger_at_us").toString(),
     data.value("timer_created_at_us").toString(),
     data.value("nvs_sleep_after_s").toString(),
     data.value("nvs_wakeup_after_s").toString(),
     data.value("sd_total_bytes").toString(),
     data.value("sd_used_bytes").toString(),
     data.value("uuid_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("firmware_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("battery_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("sync_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("sleep_timer_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("nvs_sleep_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("sd_capacity_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("gains_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("crc32").toString(),
     data.value("gps_status_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("gps_state_name").toString(),
     data.value("gps_reason_name").toString(),
     data.value("gps_flags").toVariant().toString(),
     data.value("time_source_filter_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("time_source_mask").toVariant().toString(),
     data.value("rmt_status_valid").toBool() ? QStringLiteral("1") : QStringLiteral("0"),
     data.value("rmt_state_name").toString()
  };

  QString serializedRow;
  serializedRow.reserve(256);
  for (int index = 0; index < cells.size(); ++index) {
    if (index > 0) serializedRow += QLatin1Char(',');
    serializedRow += csvEscapeCell(cells[index]);
  }
  pendingSensorStatusCsvRows_.append(serializedRow);
  if (sensorStatusCsvFlushTimer_ && !sensorStatusCsvFlushTimer_->isActive()) sensorStatusCsvFlushTimer_->start();
  if (sensorStatusXlsxExportTimer_ && !sensorStatusXlsxExportDisabled_) sensorStatusXlsxExportTimer_->start();
}

void AppWindow::flushPendingSensorStatusCsvRows()
{
  if (pendingSensorStatusCsvRows_.isEmpty()) return;

   static const QString desiredHeader = QStringLiteral("UUID,记录时间,IP,是否在采样,是否NTP,是否PPS,是否正在上传,是否正在写SD卡,电池电压,SD卡剩余容量(KB),增益,开机时间(北京时间),上次授时时间,协议,帧长度,电池原始值,电池百分比,预计剩余运行时间,ADS1220 PGA,TPL0401增益,TPL1401增益,TPL0401偏置,TPL1401偏置,状态字,生命周期,采集状态,网络状态,时间同步,存储状态,OTA状态,电源状态,UWB状态,SD输出,TCP输出,ADC故障,SD故障,UWB故障,OTA故障,STS3请求编号,STS3有效位,固件版本,上次授时来源,上次授时时间,睡眠阶段,睡眠定时器活动,当前入睡延迟秒,当前唤醒间隔秒,睡眠剩余秒,睡眠快照单调时刻,定时器触发时刻,定时器创建时刻,NVS入睡延迟秒,NVS唤醒间隔秒,SD总字节数,SD已用字节数,UUID有效,固件版本有效,电池有效,授时有效,睡眠快照有效,NVS睡眠有效,SD容量有效,增益有效,STS3 CRC32,GPS状态字段有效,GPS状态,GPS原因,GPS标志,授时开关有效,授时来源掩码,RMT状态有效,RMT状态");
  const QString baseDir = SessionArchive::instance()
      ? SessionArchive::instance()->dataDirectory(QStringLiteral("sensor_status"))
      : QCoreApplication::applicationDirPath() + "/xls";
  QDir().mkpath(baseDir);
  const QString csvPath = baseDir + "/sensor_status_log.csv";

  if (!sensorStatusCsvHeaderChecked_) {
    QFile existing(csvPath);
    if (existing.exists() && existing.open(QIODevice::ReadOnly | QIODevice::Text)) {
      QTextStream in(&existing);
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
      in.setCodec("UTF-8");
#endif
      const QString firstLine = in.readLine().trimmed();
      existing.close();
      if (!firstLine.isEmpty() && firstLine != desiredHeader && !sensorStatusCsvLegacyRenamed_) {
        const QString legacyPath = baseDir + QStringLiteral("/sensor_status_log_legacy_%1.csv").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
        if (QFile::rename(csvPath, legacyPath)) sensorStatusCsvLegacyRenamed_ = true;
      }
    }
    sensorStatusCsvHeaderChecked_ = true;
  }

  QFile file(csvPath);
  const bool needHeader = !file.exists() || file.size() == 0;
  if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
    const QString message = QStringLiteral("[STA] 状态 CSV 写入失败：%1").arg(csvPath);
    if (ui_.sys_status_texts_2) ui_.sys_status_texts_2->append(message);
    else appendLog(message);
    return;
  }

  QTextStream out(&file);
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
  out.setCodec("UTF-8");
#endif

  if (needHeader) {
    file.write("\xEF\xBB\xBF", 3);
    out << desiredHeader << '\n';
  }

  const QStringList rows = pendingSensorStatusCsvRows_;
  pendingSensorStatusCsvRows_.clear();
  for (const QString& row : rows) {
    out << row << '\n';
  }
  file.close();
}

void AppWindow::exportPendingSensorStatusXlsx()
{
  if (sensorStatusXlsxExportDisabled_) return;
  if (sensorStatusXlsxExportInProgress_) {
    sensorStatusXlsxExportPending_ = true;
    return;
  }
  const QString baseDir = SessionArchive::instance()
      ? SessionArchive::instance()->dataDirectory(QStringLiteral("sensor_status"))
      : QCoreApplication::applicationDirPath() + "/xls";
  const QString csvPath = baseDir + "/sensor_status_log.csv";
  const QString xlsxPath = baseDir + "/sensor_status_log.xlsx";
  flushPendingSensorStatusCsvRows();
  if (!QFileInfo::exists(csvPath)) return;

  const QString snapshotPath = QDir(QDir::tempPath()).filePath(
    QStringLiteral("dss-sensor-status-%1.csv").arg(QCoreApplication::applicationPid()));
  QFile::remove(snapshotPath);
  if (!QFile::copy(csvPath, snapshotPath)) {
    const QString msg = QStringLiteral("[STA] 无法创建 xlsx 导出快照，CSV 记录不受影响：%1").arg(csvPath);
    if (ui_.sys_status_texts_2) ui_.sys_status_texts_2->append(msg);
    else appendLog(msg);
    return;
  }

  sensorStatusXlsxExportInProgress_ = true;
  sensorStatusXlsxExportPending_ = false;
  auto* watcher = new QFutureWatcher<QPair<bool, QString>>(this);
  connect(watcher, &QFutureWatcher<QPair<bool, QString>>::finished, this, [this, watcher]() {
    const QPair<bool, QString> result = watcher->result();
    watcher->deleteLater();
    sensorStatusXlsxExportInProgress_ = false;
    if (!result.first) {
      sensorStatusXlsxExportDisabled_ = true;
      const QString msg = QStringLiteral("[STA] xlsx 自动镜像已停用（CSV 继续正常记录）：%1")
        .arg(result.second.isEmpty() ? QStringLiteral("当前电脑未安装或无法调用 Excel") : result.second);
      if (ui_.sys_status_texts_2) ui_.sys_status_texts_2->append(msg);
      else appendLog(msg);
      return;
    }
    if (sensorStatusXlsxExportPending_ && sensorStatusXlsxExportTimer_) {
      sensorStatusXlsxExportPending_ = false;
      sensorStatusXlsxExportTimer_->start();
    }
  });
  watcher->setFuture(QtConcurrent::run([snapshotPath, xlsxPath]() {
    QString error;
    const bool ok = exportCsvToAutofitXlsxViaExcel(snapshotPath, xlsxPath, &error);
    QFile::remove(snapshotPath);
    return qMakePair(ok, error);
  }));
}

// —— WIFI 管理：修改触发模式（Modify_trigger -> 弹窗选择 + 参数输入 -> 后端群发） ——
void AppWindow::onModifyTriggerClicked(){
  // 1) 选择触发模式
  QStringList modes;
  modes << QString::fromUtf8("数字触发") << QString::fromUtf8("模拟触发") << QString::fromUtf8("不触发");
  bool ok=false;
  QString sel = QInputDialog::getItem(this,
                                      QString::fromUtf8("请选择触发模式"),
                                      QString::fromUtf8("请选择触发模式：\n- 数字触发\n- 模拟触发\n- 不触发"),
                                      modes, 0, false, &ok);
  if (!ok){ if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QString::fromUtf8("[触发模式] 已取消")); return; }

  // 2) 根据选择获取参数并组帧
  quint32 mode = 0; // 0=数字触发，1=模拟触发
  quint32 value = 0;
  if (sel == modes[0]){ // 数字触发
    bool ok2=false;
    int v = QInputDialog::getInt(this,
                                 QString::fromUtf8("数字触发参数"),
                                 QString::fromUtf8("请输入数字触发阈值 (0-1000):"),
                                 0, 0, 1000, 1, &ok2);
    if (!ok2) return;
    mode = 0; value = static_cast<quint32>(v);
  } else if (sel == modes[1]){ // 模拟触发
    bool ok2=false;
    int v = QInputDialog::getInt(this,
                                 QString::fromUtf8("模拟触发参数"),
                                 QString::fromUtf8("请输入模拟触发参数 (0-255):"),
                                 0, 0, 255, 1, &ok2);
    if (!ok2) return;
    mode = 1; value = static_cast<quint32>(v);
  } else { // 不触发：等同数字触发参数0
    mode = 0; value = 0;
  }

  // 3) 构造 19B AT 帧：AT+TRIG | LE32(value) + LE32(mode) | EAT
  std::vector<uint8_t> pkt(19, 0);
  pkt[0] = 'A'; pkt[1] = 'T'; pkt[2] = '+'; pkt[3] = 0x00;
  pkt[4] = 'T'; pkt[5] = 'R'; pkt[6] = 'I'; pkt[7] = 'G';
  for (int i=0;i<4;++i) pkt[8+i]  = static_cast<uint8_t>((value >> (8*i)) & 0xFF); // value LE32
  for (int i=0;i<4;++i) pkt[12+i] = static_cast<uint8_t>((mode  >> (8*i)) & 0xFF); // mode  LE32（示例为后32位）
  pkt[16] = 'E'; pkt[17] = 'A'; pkt[18] = 'T';

  // 4) 后端群发（UI -> 后端 -> 设备群发）
  const QByteArray payload(reinterpret_cast<const char*>(pkt.data()), (int)pkt.size());
  // 同步将具体指令字节写入 textEdit_3 和日志
  QString hexStr; hexStr.reserve(pkt.size()*3);
  for (size_t i=0;i<pkt.size();++i){ hexStr += QString("%1 ").arg((unsigned char)pkt[i], 2, 16, QLatin1Char('0')).toUpper(); }
  hexStr = hexStr.trimmed();
  if (ui_.textEdit_3){ ui_.textEdit_3->setText(hexStr); }
  if (ui_.sys_status_texts_3){ ui_.sys_status_texts_3->append(QString::fromUtf8("[TRIG] 指令字节: ") + hexStr); }
  QJsonObject p; p["mode"] = (sel == modes[2]) ? QStringLiteral("off") : (mode == 0 ? QStringLiteral("digital") : QStringLiteral("analog")); p["value"] = QString::number(value); p["applyToAll"] = true;
  QJsonObject o; o["kind"]="request"; o["id"]="ui-trigger-mode-broadcast"; o["action"]="set_sensor_trigger_mode"; o["params"]=p;
  sendJson(o);

  // 5) UI 反馈
  QString modeDisp;
  if (sel == modes[2]) modeDisp = QString::fromUtf8("不触发(数字触发参数0)");
  else modeDisp = (mode==0? QString::fromUtf8("数字触发") : QString::fromUtf8("模拟触发"));
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QString::fromUtf8("[触发模式] 已请求后端群发：%1, 参数=%2")
                                                             .arg(modeDisp)
                                                             .arg(QString::number(value)));
}

void AppWindow::updateAlarmUnreadBadge(){
  if (!alarmUnreadBadge_) return;
  if (alarmUnreadCount_ <= 0){
    alarmUnreadBadge_->hide();
    updateAlarmOverview();
    return;
  }
  const QString text = (alarmUnreadCount_ > 99) ? QStringLiteral("99+") : QString::number(alarmUnreadCount_);
  alarmUnreadBadge_->setText(text);
  alarmUnreadBadge_->adjustSize();
  alarmUnreadBadge_->show();
  updateAlarmOverview();
}

void AppWindow::markAlarmUnread(){
  if (alarmTabIndex_ < 0 || !ui_.tabWidget) return;
  if (ui_.tabWidget->currentIndex() == alarmTabIndex_) return;
  if (alarmUnreadCount_ < 9999) ++alarmUnreadCount_;
  updateAlarmUnreadBadge();
}

void AppWindow::clearAlarmUnread(){
  if (alarmUnreadCount_ == 0) return;
  alarmUnreadCount_ = 0;
  updateAlarmUnreadBadge();
}

void AppWindow::flushPendingMainLog() {
  if (!ui_.sys_status_texts || pendingMainLogLines_.isEmpty()) return;

  const QString chunk = pendingMainLogLines_.join(QLatin1Char('\n')) + QLatin1Char('\n');
  pendingMainLogLines_.clear();

  QTextCursor cursor = ui_.sys_status_texts->textCursor();
  cursor.movePosition(QTextCursor::End);
  ui_.sys_status_texts->setTextCursor(cursor);
  ui_.sys_status_texts->insertPlainText(chunk);
  if (ui_.sys_status_texts->verticalScrollBar()) {
    ui_.sys_status_texts->verticalScrollBar()->setValue(ui_.sys_status_texts->verticalScrollBar()->maximum());
  }
}

void AppWindow::appendLog(const QString& s){
  if (!ui_.sys_status_texts) return;
  mirrorAgentFeedbackLine(s);
  pendingMainLogLines_.append(QStringLiteral("[%1] %2").arg(QDateTime::currentDateTime().toString("HH:mm:ss"), s));
  if (pendingMainLogLines_.size() >= 50) {
    flushPendingMainLog();
    return;
  }
  if (mainLogFlushTimer_ && !mainLogFlushTimer_->isActive()) mainLogFlushTimer_->start();
}

void AppWindow::appendWaveDebug(const QString& s){
  if (!waveDebugEnabled_ || waveDebugPath_.isEmpty()) return;
  QFile file(waveDebugPath_);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) return;
  file.write(QStringLiteral("%1 [WAVE_DEBUG] %2\n")
    .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")), s).toUtf8());
}

void AppWindow::enqueueStatusLineForUi(const QString& line) {
  if (line.trimmed().isEmpty()) return;
  // SD Manifest uploads can contain hundreds of reliable per-packet
  // diagnostics per device. Keep enough room for two simultaneous uploads
  // so the UI does not silently discard the middle of a transfer.
  constexpr int kMaxPendingStatusLines = 4096;
  if (pendingStatusLineUi_.size() >= kMaxPendingStatusLines) {
    ++droppedStatusLineUi_;
    return;
  }
  pendingStatusLineUi_.append(line);
  if (statusLineUiFlushTimer_ && !statusLineUiFlushTimer_->isActive()) statusLineUiFlushTimer_->start();
}

void AppWindow::flushStatusLinesForUi() {
  if (!ui_.sys_status_texts_3) return;
  constexpr int kLinesPerFlush = 24;
  int count = 0;
  while (count < kLinesPerFlush && !pendingStatusLineUi_.isEmpty()) {
    ui_.sys_status_texts_3->append(pendingStatusLineUi_.takeFirst());
    ++count;
  }
  if (pendingStatusLineUi_.isEmpty() && droppedStatusLineUi_ > 0) {
    ui_.sys_status_texts_3->append(QStringLiteral("[日志节流] 电压/状态日志过于集中，已合并 %1 条显示日志").arg(droppedStatusLineUi_));
    droppedStatusLineUi_ = 0;
  }
  if (!pendingStatusLineUi_.isEmpty() && statusLineUiFlushTimer_) statusLineUiFlushTimer_->start();
}

void AppWindow::recordDeviceEventLog(const QString& eventType, const QString& displayText) {
  const QString key = eventType.trimmed();
  if (key.isEmpty()) return;
  pendingDeviceEventCounts_[key] = pendingDeviceEventCounts_.value(key) + 1;
  QStringList& examples = pendingDeviceEventExamples_[key];
  const QString normalizedDisplay = displayText.trimmed();
  if (!normalizedDisplay.isEmpty() && examples.size() < 8 && !examples.contains(normalizedDisplay)) {
    examples << normalizedDisplay;
  }
  if (deviceEventLogFlushTimer_ && !deviceEventLogFlushTimer_->isActive()) {
    deviceEventLogFlushTimer_->start();
  }
}

void AppWindow::flushDeviceEventLogs() {
  if (pendingDeviceEventCounts_.isEmpty()) return;
  const QHash<QString, int> counts = pendingDeviceEventCounts_;
  const QHash<QString, QStringList> examples = pendingDeviceEventExamples_;
  pendingDeviceEventCounts_.clear();
  pendingDeviceEventExamples_.clear();

  const auto appendSummary = [this, &counts, &examples](const QString& key, const QString& label) {
    const int count = counts.value(key, 0);
    if (count <= 0) return;
    const QStringList sample = examples.value(key);
    QString msg = QStringLiteral("[设备] %1：%2 台").arg(label).arg(count);
    if (!sample.isEmpty()) {
      msg += QStringLiteral("，示例：%1").arg(sample.join(QStringLiteral(", ")));
      if (count > sample.size()) msg += QStringLiteral(" 等");
    }
    appendLog(msg);
  };

  appendSummary(QStringLiteral("connected"), QStringLiteral("已连接"));
  appendSummary(QStringLiteral("disconnected"), QStringLiteral("已断开"));
  appendSummary(QStringLiteral("state"), QStringLiteral("状态变化"));
  appendSummary(QStringLiteral("uuid"), QStringLiteral("UUID已登记"));
}

void AppWindow::appendUwbLog(const QString& s, bool withTimestamp){
  const QString text = withTimestamp
    ? QStringLiteral("[%1] %2").arg(QDateTime::currentDateTime().toString("HH:mm:ss"), s)
    : s;
  mirrorAgentFeedbackLine(text);
  if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(text);
  else appendLog(s);
}

void AppWindow::appendUwbAutoScopedLog(const QString& s, bool withTimestamp){
  const QString text = withTimestamp
    ? QStringLiteral("[%1] %2").arg(QDateTime::currentDateTime().toString("HH:mm:ss"), s)
    : s;
  mirrorAgentFeedbackLine(text);
  if (uwbAutoSessionActive_ && uwbAutoFeedbackText_) {
    appendAutoUwbFeedback(text);
    return;
  }
  appendUwbLog(s, withTimestamp);
}

void AppWindow::extendAgentFeedbackMirrorWindow(int ms) {
  const qint64 untilMs = QDateTime::currentMSecsSinceEpoch() + qMax(1000, ms);
  if (untilMs > agentFeedbackMirrorUntilMs_) agentFeedbackMirrorUntilMs_ = untilMs;
}

void AppWindow::mirrorAgentFeedbackLine(const QString& text, bool force) {
  if (!agentDockWidget_) return;
  QString line = text.trimmed();
  if (line.isEmpty()) return;

  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  if (!force && nowMs > agentFeedbackMirrorUntilMs_) return;

  QString dedupeKey = line;
  dedupeKey.remove(QRegularExpression(QStringLiteral("^\\[\\d{2}:\\d{2}:\\d{2}\\]\\s*")));
  if (dedupeKey == lastAgentFeedbackMirrorKey_ && (nowMs - lastAgentFeedbackMirrorMs_) < 1200) return;

  lastAgentFeedbackMirrorKey_ = dedupeKey;
  lastAgentFeedbackMirrorMs_ = nowMs;
  extendAgentFeedbackMirrorWindow(5000);
  agentDockWidget_->appendToolMessage(QStringLiteral("[反馈] %1").arg(line));
}

void AppWindow::scheduleAlarmUiRefresh() {
  if (alarmUiRefreshTimer_ && !alarmUiRefreshTimer_->isActive()) alarmUiRefreshTimer_->start();
}

void AppWindow::scheduleDeviceStatsUiRefresh() {
  if (deviceStatsUiRefreshTimer_ && !deviceStatsUiRefreshTimer_->isActive()) deviceStatsUiRefreshTimer_->start();
}

void AppWindow::updateDeviceStatsOverview(int totalDeviceCount, int onlineDeviceCount, int registeredUuidCount, qint64 packetCount, qint64 rxBytes) {
  if (configDeviceCountValue_) configDeviceCountValue_->setText(QString::number(onlineDeviceCount));
  if (configUuidCountValue_) configUuidCountValue_->setText(QString::number(registeredUuidCount));
  if (configPacketCountValue_) configPacketCountValue_->setText(QString::number(packetCount));

  QString bytesText;
  if (rxBytes >= 1024LL * 1024LL) {
    bytesText = QStringLiteral("%1 MB").arg(QString::number(static_cast<double>(rxBytes) / (1024.0 * 1024.0), 'f', 1));
  } else if (rxBytes >= 1024LL) {
    bytesText = QStringLiteral("%1 KB").arg(QString::number(static_cast<double>(rxBytes) / 1024.0, 'f', 1));
  } else {
    bytesText = QStringLiteral("%1 B").arg(rxBytes);
  }

  if (configBytesCountValue_) configBytesCountValue_->setText(bytesText);
  if (configOverviewBadge_) {
    configOverviewBadge_->setText(onlineDeviceCount > 0 ? QStringLiteral("统计已同步") : QStringLiteral("等待设备活跃"));
  }
  if (configOverviewFooter_) {
    configOverviewFooter_->setText(QStringLiteral("当前共有 %1 台设备进入状态列表，其中 %2 台在线；累计采样 %3 包，累计流量 %4。")
      .arg(totalDeviceCount)
      .arg(onlineDeviceCount)
      .arg(packetCount)
      .arg(bytesText));
  }
}

void AppWindow::updateAlarmOverview() {
  const int alarmCount = alarmRecords_.size();
  QSet<QString> devices;
  QString latestTime = QStringLiteral("--");
  for (const auto& record : alarmRecords_) {
    if (!record.uuidOrDevice.trimmed().isEmpty()) devices.insert(record.uuidOrDevice.trimmed());
  }
  if (!alarmRecords_.isEmpty() && !alarmRecords_.constFirst().timeText.trimmed().isEmpty()) {
    latestTime = alarmRecords_.constFirst().timeText;
  }

  if (alarmCountValue_) alarmCountValue_->setText(QString::number(alarmCount));
  if (alarmDeviceCountValue_) alarmDeviceCountValue_->setText(QString::number(devices.size()));
  if (alarmLatestTimeValue_) alarmLatestTimeValue_->setText(latestTime);
  if (alarmUnreadValue_) alarmUnreadValue_->setText(QString::number(alarmUnreadCount_));
  if (alarmOverviewBadge_) {
    alarmOverviewBadge_->setText(alarmCount > 0 ? QStringLiteral("告警持续更新") : QStringLiteral("当前无告警"));
  }
  if (alarmOverviewFooter_) {
    alarmOverviewFooter_->setText(alarmCount > 0
      ? QStringLiteral("当前累计记录 %1 条告警，涉及 %2 台设备；最近告警时间 %3，未读 %4 条。")
          .arg(alarmCount)
          .arg(devices.size())
          .arg(latestTime)
          .arg(alarmUnreadCount_)
      : QStringLiteral("当前尚未收到任何告警。"));
  }
}

void AppWindow::renderAlarmDetail() {
  if (!alarmTable_ || !alarmEmptyLabel_) return;

  alarmTable_->clearContents();
  alarmTable_->setRowCount(alarmRecords_.size());
  alarmEmptyLabel_->setVisible(alarmRecords_.isEmpty());
  alarmTable_->setVisible(!alarmRecords_.isEmpty());

  const auto alarmColorForMessage = [](const QString& message) {
    const QString normalized = message.trimmed().toUpper();
    if (normalized.startsWith(QStringLiteral("[DAT ZERO]"))) return QColor(QStringLiteral("#C2410C"));
    if (normalized.contains(QStringLiteral("重启")) || normalized.contains(QStringLiteral("TCP重连"))) return QColor(QStringLiteral("#B91C1C"));
    if (normalized.contains(QStringLiteral("PPS")) || normalized.contains(QStringLiteral("同步"))) return QColor(QStringLiteral("#1D4ED8"));
    return QColor(QStringLiteral("#7C3AED"));
  };

  const auto makeItem = [](const QString& text, const QColor& color, bool bold = false) {
    auto* item = new QTableWidgetItem(text);
    item->setTextAlignment(Qt::AlignCenter);
    item->setForeground(QBrush(color));
    if (bold) {
      QFont font = item->font();
      font.setBold(true);
      item->setFont(font);
    }
    return item;
  };

  for (int row = 0; row < alarmRecords_.size(); ++row) {
    const auto& record = alarmRecords_[row];
    const QColor alarmColor = alarmColorForMessage(record.message);
    alarmTable_->setItem(row, 0, makeItem(record.uuidOrDevice, alarmColor, true));
    alarmTable_->setItem(row, 1, makeItem(record.timeText, alarmColor));

    auto* msgItem = new QTableWidgetItem(record.message);
    msgItem->setTextAlignment(Qt::AlignCenter);
    msgItem->setForeground(QBrush(alarmColor));
    QFont msgFont = msgItem->font();
    msgFont.setBold(true);
    msgItem->setFont(msgFont);
    alarmTable_->setItem(row, 2, msgItem);
  }
}

void AppWindow::appendAlarmRecord(const QString& uuidOrDevice, const QString& time, const QString& message) {
  AlarmRecord record;
  record.uuidOrDevice = uuidOrDevice.trimmed().isEmpty() ? QStringLiteral("未登记设备") : uuidOrDevice.trimmed();
  record.timeText = time.trimmed().isEmpty() ? QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) : time.trimmed();
  record.message = message.trimmed();
  alarmRecords_.prepend(record);
  if (alarmRecords_.size() > 500) alarmRecords_.removeLast();
  scheduleAlarmUiRefresh();
}

QString AppWindow::deviceStatsStableKey(const QString& ip, const QString& uuid6) const {
  const QString normalizedUuid = normalizeUuid6(uuid6);
  if (!normalizedUuid.isEmpty()) return QStringLiteral("uuid:%1").arg(normalizedUuid);

  const QString normalizedIp = normalizeDeviceKey(ip).trimmed();
  if (!normalizedIp.isEmpty()) return QStringLiteral("ip:%1").arg(normalizedIp);
  return QString();
}

AppWindow::CachedDeviceStatsRow& AppWindow::upsertCachedDeviceStatsRow(const QString& ip, const QString& uuid6) {
  const QString normalizedIp = normalizeDeviceKey(ip).trimmed();
  const QString normalizedUuid = normalizeUuid6(uuid6);
  const QString targetKey = deviceStatsStableKey(normalizedIp, normalizedUuid);

  if (!targetKey.isEmpty() && !normalizedUuid.isEmpty()) {
    const QString ipKey = deviceStatsStableKey(normalizedIp, QString());
    if (!ipKey.isEmpty() && ipKey != targetKey && cachedDeviceStatsRows_.contains(ipKey)) {
      CachedDeviceStatsRow source = cachedDeviceStatsRows_.take(ipKey);
      auto& target = cachedDeviceStatsRows_[targetKey];
      if (target.uuid6.isEmpty()) target.uuid6 = source.uuid6;
      if (target.connectedAtText.isEmpty()) target.connectedAtText = source.connectedAtText;
      if (target.ip.isEmpty()) target.ip = source.ip;
      target.onlineDurationSec = std::max(target.onlineDurationSec, source.onlineDurationSec);
      target.datPackets = std::max(target.datPackets, source.datPackets);
      target.rxBytes = std::max(target.rxBytes, source.rxBytes);
      if (target.batteryMv < 0) target.batteryMv = source.batteryMv;
      if (target.estimatedRuntimeHours < 0.0) target.estimatedRuntimeHours = source.estimatedRuntimeHours;
      target.connected = target.connected || source.connected;
    }

    QStringList duplicateKeys;
    for (auto it = cachedDeviceStatsRows_.cbegin(); it != cachedDeviceStatsRows_.cend(); ++it) {
      if (it.key() == targetKey) continue;
      const bool sameUuid = normalizeUuid6(it.value().uuid6) == normalizedUuid;
      const bool sameIp = !normalizedIp.isEmpty() && normalizeDeviceKey(it.value().ip).trimmed() == normalizedIp;
      if (sameUuid || sameIp) duplicateKeys.push_back(it.key());
    }

    for (const QString& duplicateKey : duplicateKeys) {
      CachedDeviceStatsRow source = cachedDeviceStatsRows_.take(duplicateKey);
      auto& target = cachedDeviceStatsRows_[targetKey];
      if (target.uuid6.isEmpty()) target.uuid6 = source.uuid6;
      if (target.connectedAtText.isEmpty()) target.connectedAtText = source.connectedAtText;
      if (target.ip.isEmpty()) target.ip = source.ip;
      target.onlineDurationSec = std::max(target.onlineDurationSec, source.onlineDurationSec);
      target.datPackets = std::max(target.datPackets, source.datPackets);
      target.rxBytes = std::max(target.rxBytes, source.rxBytes);
      if (target.batteryMv < 0) target.batteryMv = source.batteryMv;
      if (target.estimatedRuntimeHours < 0.0) target.estimatedRuntimeHours = source.estimatedRuntimeHours;
      target.connected = target.connected || source.connected;
    }
  }

  auto& row = cachedDeviceStatsRows_[targetKey.isEmpty() ? deviceStatsStableKey(normalizedIp, QString()) : targetKey];
  if (!normalizedIp.isEmpty()) row.ip = normalizedIp;
  if (!normalizedUuid.isEmpty()) row.uuid6 = normalizedUuid;
  return row;
}

void AppWindow::refreshDeviceStatsLiveDuration() {
  const QDateTime now = QDateTime::currentDateTime();
  bool changed = false;

  for (auto it = cachedDeviceStatsRows_.begin(); it != cachedDeviceStatsRows_.end(); ++it) {
    CachedDeviceStatsRow& row = it.value();
    if (!row.connected) continue;

    if (row.connectedAtText.trimmed().isEmpty()) {
      row.connectedAtText = now.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
      changed = true;
      continue;
    }

    const QString normalized = row.connectedAtText.trimmed();
    QDateTime connectedAt = QDateTime::fromString(normalized, QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    if (!connectedAt.isValid()) connectedAt = QDateTime::fromString(normalized, Qt::ISODate);
    if (!connectedAt.isValid()) continue;

    const double elapsedSec = connectedAt.msecsTo(now) / 1000.0;
    if (elapsedSec < 0.0) continue;

    // Keep the backend value as the lower bound, while allowing the display
    // to advance between device_stats/list_devices responses.
    if (elapsedSec > row.onlineDurationSec + 0.25) {
      row.onlineDurationSec = elapsedSec;
      changed = true;
    }
  }

  if (changed) renderDeviceStatsDetail();
}

void AppWindow::renderDeviceStatsDetail() {
  if (!ui_.sys_status_texts_2) return;

  QVector<CachedDeviceStatsRow> rows;
  rows.reserve(cachedDeviceStatsRows_.size());
  for (auto it = cachedDeviceStatsRows_.cbegin(); it != cachedDeviceStatsRows_.cend(); ++it) {
    rows.push_back(it.value());
  }

  std::sort(rows.begin(), rows.end(), [](const CachedDeviceStatsRow& lhs, const CachedDeviceStatsRow& rhs) {
    if (lhs.connected != rhs.connected) return lhs.connected && !rhs.connected;
    if (lhs.uuid6 != rhs.uuid6) return lhs.uuid6 < rhs.uuid6;
    return lhs.ip < rhs.ip;
  });

  if (deviceStatsLeftTable_ && deviceStatsRightTable_ && deviceStatsTablesHost_ && deviceStatsEmptyLabel_) {
    const auto formatConnectedAtDisplay = [](const QString& rawText) {
      if (rawText.trimmed().isEmpty()) return QStringLiteral("未记录");

      const QString normalized = rawText.trimmed();
      const QStringList formats = {
        QStringLiteral("yyyy-MM-dd HH:mm:ss"),
        QStringLiteral("yyyy/MM/dd HH:mm:ss"),
        QStringLiteral("yyyy-MM-ddTHH:mm:ss"),
        QStringLiteral("yyyy-MM-ddTHH:mm:ss.zzz")
      };
      for (const QString& format : formats) {
        const QDateTime parsed = QDateTime::fromString(normalized, format);
        if (parsed.isValid()) return parsed.toString(QStringLiteral("MM-dd HH:mm:ss"));
      }

      const QDateTime isoParsed = QDateTime::fromString(normalized, Qt::ISODate);
      if (isoParsed.isValid()) return isoParsed.toString(QStringLiteral("MM-dd HH:mm:ss"));

      if (normalized.size() >= 14) return normalized.right(14);
      return normalized;
    };

    struct IndexedRow {
      int serial = 0;
      CachedDeviceStatsRow row;
    };

    QVector<IndexedRow> leftRows;
    QVector<IndexedRow> rightRows;
    leftRows.reserve((rows.size() + 1) / 2);
    rightRows.reserve(rows.size() / 2);
    for (int index = 0; index < rows.size(); ++index) {
      IndexedRow entry;
      entry.serial = index + 1;
      entry.row = rows[index];
      if ((index % 2) == 0) leftRows.push_back(entry);
      else rightRows.push_back(entry);
    }

    const int rowCount = std::max(leftRows.size(), rightRows.size());
    const auto ensureCellItem = [](QTableWidget* table, int rowIndex, int colIndex, QTableWidgetItem*& item) {
      if (!item) {
        item = new QTableWidgetItem();
        item->setTextAlignment(Qt::AlignCenter);
        item->setFlags(item->flags() & ~Qt::ItemIsEditable);
        table->setItem(rowIndex, colIndex, item);
      }
    };
    const auto assignCellItem = [&ensureCellItem](QTableWidget* table,
                                                  int rowIndex,
                                                  int colIndex,
                                                  QTableWidgetItem*& item,
                                                  const QString& text,
                                                  const QColor& color,
                                                  bool bold = true) {
      ensureCellItem(table, rowIndex, colIndex, item);
      item->setText(text);
      item->setForeground(QBrush(color));
      QFont font = item->font();
      font.setBold(bold);
      item->setFont(font);
    };
    const auto ensureSampleCell = [](QTableWidget* table, int rowIndex, DeviceStatsRowWidgets& widgets) {
      if (widgets.sampleCell) return;
      widgets.sampleCell = new QWidget(table);
      auto* sampleLayout = new QVBoxLayout(widgets.sampleCell);
      sampleLayout->setContentsMargins(4, 4, 4, 4);
      sampleLayout->setSpacing(2);

      widgets.sampleLabel = new QLabel(widgets.sampleCell);
      widgets.sampleLabel->setAlignment(Qt::AlignCenter);
      widgets.sampleLabel->setWordWrap(true);
      widgets.sampleLabel->setTextFormat(Qt::PlainText);
      widgets.sampleLabel->setStyleSheet(QStringLiteral("QLabel { color:#33485C; font-weight:700; }"));
      sampleLayout->addWidget(widgets.sampleLabel);

      widgets.historyButton = new QPushButton(QStringLiteral("历史数据"), widgets.sampleCell);
      widgets.historyButton->setFlat(true);
      widgets.historyButton->setCursor(Qt::PointingHandCursor);
      sampleLayout->addWidget(widgets.historyButton, 0, Qt::AlignHCenter);

      table->setCellWidget(rowIndex, 7, widgets.sampleCell);
    };
    const auto ensureBatteryCell = [](QTableWidget* table, int rowIndex, DeviceStatsRowWidgets& widgets) {
      if (widgets.batteryCell) return;
      widgets.batteryCell = new QWidget(table);
      auto* batteryLayout = new QVBoxLayout(widgets.batteryCell);
      batteryLayout->setContentsMargins(8, 8, 8, 8);
      batteryLayout->setSpacing(4);

      widgets.batteryBar = new QProgressBar(widgets.batteryCell);
      widgets.batteryBar->setRange(0, 100);
      widgets.batteryBar->setTextVisible(false);
      widgets.batteryBar->setFixedHeight(12);
      widgets.batteryBar->setMinimumWidth(112);
      batteryLayout->addWidget(widgets.batteryBar);

      widgets.batteryLabel = new QLabel(widgets.batteryCell);
      widgets.batteryLabel->setAlignment(Qt::AlignCenter);
      widgets.batteryLabel->setStyleSheet(QStringLiteral("QLabel { color:#33485C; font-size:12px; font-weight:700; }"));
      batteryLayout->addWidget(widgets.batteryLabel);
      table->setCellWidget(rowIndex, 6, widgets.batteryCell);
    };
    const auto updateBatteryCell = [&ensureBatteryCell](QTableWidget* table,
                                                        int rowIndex,
                                                        DeviceStatsRowWidgets& widgets,
                                                        qint64 batteryMv,
                                                        double estimatedRuntimeHours) {
      ensureBatteryCell(table, rowIndex, widgets);
      const bool known = batteryMv >= 0;
      const double volts = known ? static_cast<double>(batteryMv) / 1000.0 : 0.0;
      const int percent = known ? batteryPercentFromVoltage(volts) : 0;
      const bool low = known && percent < 20;
      if (widgets.batteryBar) {
        widgets.batteryBar->setValue(percent);
        widgets.batteryBar->setEnabled(known);
        widgets.batteryBar->setStyleSheet(QStringLiteral(
          "QProgressBar { border:1px solid #D5E0EA; border-radius:6px; background:#F1F5F9; }"
          "QProgressBar::chunk { border-radius:5px; background:%1; }")
          .arg(known ? (low ? QStringLiteral("#DC2626") : QStringLiteral("#16A34A"))
                    : QStringLiteral("#CBD5E1")));
      }
      if (widgets.batteryLabel) {
        const QString runtimeText = estimatedRuntimeHours >= 0.0
          ? QStringLiteral(" · 预计%1").arg(estimatedRuntimeHours < 0.05
              ? QStringLiteral("即将耗尽")
              : QStringLiteral("%1小时").arg(QString::number(estimatedRuntimeHours, 'f', 1)))
          : QString();
        widgets.batteryLabel->setText(known
          ? QStringLiteral("%1 V · %2%").arg(QString::number(volts, 'f', 3)).arg(percent) + runtimeText
          : QStringLiteral("未查询"));
        widgets.batteryLabel->setStyleSheet(QStringLiteral("QLabel { color:%1; font-size:12px; font-weight:700; }")
          .arg(known ? (low ? QStringLiteral("#B91C1C") : QStringLiteral("#166534"))
                    : QStringLiteral("#94A3B8")));
      }
    };
    const auto syncTable = [this, &formatConnectedAtDisplay, &assignCellItem, &ensureBatteryCell, &updateBatteryCell, &ensureSampleCell](
                             QTableWidget* table,
                             QVector<DeviceStatsRowWidgets>& widgetCache,
                             const QVector<IndexedRow>& tableRows,
                             int rowCount) {
      if (table->rowCount() < rowCount) table->setRowCount(rowCount);
      if (widgetCache.size() < rowCount) widgetCache.resize(rowCount);

      for (int rowIndex = 0; rowIndex < rowCount; ++rowIndex) {
        table->setRowHidden(rowIndex, rowIndex >= tableRows.size());
        DeviceStatsRowWidgets& widgets = widgetCache[rowIndex];

        if (rowIndex >= tableRows.size()) {
          assignCellItem(table, rowIndex, 0, widgets.serialItem, QString(), QColor("#5B7086"));
          assignCellItem(table, rowIndex, 1, widgets.statusItem, QString(), QColor("#15803D"));
          assignCellItem(table, rowIndex, 2, widgets.uuidItem, QString(), QColor("#16324A"));
          assignCellItem(table, rowIndex, 3, widgets.ipItem, QString(), QColor("#1F2A37"));
          assignCellItem(table, rowIndex, 4, widgets.connectedAtItem, QString(), QColor("#33485C"), false);
          assignCellItem(table, rowIndex, 5, widgets.durationItem, QString(), QColor("#33485C"), false);
          updateBatteryCell(table, rowIndex, widgets, -1, -1.0);
          ensureSampleCell(table, rowIndex, widgets);
          if (widgets.sampleLabel) widgets.sampleLabel->clear();
          if (widgets.historyButton) {
            QObject::disconnect(widgets.historyButton, &QPushButton::clicked, nullptr, nullptr);
            widgets.historyButton->setEnabled(false);
            widgets.historyButton->setStyleSheet(QStringLiteral("QPushButton { border:none; background:transparent; color:#94A3B8; font-weight:700; padding:0; min-height:0px; }"));
          }
          continue;
        }

        const IndexedRow& entry = tableRows[rowIndex];
        const QString uuidText = entry.row.uuid6.isEmpty() ? QStringLiteral("未登记") : entry.row.uuid6;
        const QString statusText = entry.row.connected ? QStringLiteral("连接中") : QStringLiteral("断开连接");
        const QString connectedAtRawText = formatConnectedAtDisplay(entry.row.connectedAtText);
        QString connectedAtText = connectedAtRawText;
        connectedAtText.replace(QLatin1Char(' '), QLatin1Char('\n'));
        const QStringList ipParts = entry.row.ip.split(QLatin1Char('.'));
        const QString ipText = ipParts.size() == 4
          ? QStringLiteral("%1.%2.\n%3.%4").arg(ipParts[0], ipParts[1], ipParts[2], ipParts[3])
          : entry.row.ip;
        const int totalOnlineSec = std::max(0, static_cast<int>(std::llround(entry.row.onlineDurationSec)));
        const QString durationText = totalOnlineSec >= 60
          ? QStringLiteral("%1分%2秒").arg(totalOnlineSec / 60).arg(totalOnlineSec % 60)
          : QStringLiteral("%1 秒").arg(totalOnlineSec);
        const QString packetText = QStringLiteral("%1 包").arg(entry.row.datPackets);
        const QString bytesText = QStringLiteral("%1 字节").arg(entry.row.rxBytes);
        const bool hasHistory = !entry.row.uuid6.isEmpty();

        assignCellItem(table, rowIndex, 0, widgets.serialItem, QString::number(entry.serial), QColor("#5B7086"));
        assignCellItem(table, rowIndex, 1, widgets.statusItem, statusText, entry.row.connected ? QColor("#15803D") : QColor("#B91C1C"));
        assignCellItem(table, rowIndex, 2, widgets.uuidItem, uuidText, QColor("#16324A"));
        assignCellItem(table, rowIndex, 3, widgets.ipItem, ipText, QColor("#1F2A37"));
        assignCellItem(table, rowIndex, 4, widgets.connectedAtItem, connectedAtText, QColor("#33485C"), false);
        assignCellItem(table, rowIndex, 5, widgets.durationItem, durationText, QColor("#33485C"), false);
        updateBatteryCell(table, rowIndex, widgets, entry.row.batteryMv, entry.row.estimatedRuntimeHours);

        ensureSampleCell(table, rowIndex, widgets);
        if (widgets.sampleLabel) widgets.sampleLabel->setText(QStringLiteral("%1\n%2").arg(packetText, bytesText));
        if (widgets.historyButton) {
          QObject::disconnect(widgets.historyButton, &QPushButton::clicked, nullptr, nullptr);
          widgets.historyButton->setEnabled(hasHistory);
          if (hasHistory) {
            widgets.historyButton->setStyleSheet(QStringLiteral("QPushButton { border:none; background:transparent; color:#0f6cbd; font-weight:700; padding:0; min-height:0px; } QPushButton:hover { color:#0b5cab; text-decoration: underline; }"));
            const QString rowIp = entry.row.ip;
            const QString rowUuid = entry.row.uuid6;
            QObject::connect(widgets.historyButton, &QPushButton::clicked, table, [this, rowIp, rowUuid]() {
              showDeviceWaveHistory(rowIp, rowUuid);
            });
          } else {
            widgets.historyButton->setStyleSheet(QStringLiteral("QPushButton { border:none; background:transparent; color:#94A3B8; font-weight:700; padding:0; min-height:0px; }"));
          }
        }
      }
    };

    const bool hasRows = !rows.isEmpty();
    deviceStatsEmptyLabel_->setVisible(!hasRows);
    deviceStatsTablesHost_->setVisible(hasRows);
    if (!hasRows) {
      for (int rowIndex = 0; rowIndex < deviceStatsLeftTable_->rowCount(); ++rowIndex) deviceStatsLeftTable_->setRowHidden(rowIndex, true);
      for (int rowIndex = 0; rowIndex < deviceStatsRightTable_->rowCount(); ++rowIndex) deviceStatsRightTable_->setRowHidden(rowIndex, true);
      return;
    }

    syncTable(deviceStatsLeftTable_, deviceStatsLeftRowWidgets_, leftRows, rowCount);
    syncTable(deviceStatsRightTable_, deviceStatsRightRowWidgets_, rightRows, rowCount);
    return;
  }

  if (rows.isEmpty()) {
    ui_.sys_status_texts_2->setHtml(QStringLiteral(
      "<div style='color:#64748b;font-size:15px;font-weight:600;padding:26px 18px;text-align:center;'>"
      "当前没有在线设备。设备连接后，这里会自动登记其 UUID、连接时间、运行状态和历史记录入口。"
      "</div>"));
    return;
  }

  const auto formatConnectedAtDisplay = [](const QString& rawText) {
    if (rawText.trimmed().isEmpty()) return QStringLiteral("未记录");

    const QString normalized = rawText.trimmed();
    const QStringList formats = {
      QStringLiteral("yyyy-MM-dd HH:mm:ss"),
      QStringLiteral("yyyy/MM/dd HH:mm:ss"),
      QStringLiteral("yyyy-MM-ddTHH:mm:ss"),
      QStringLiteral("yyyy-MM-ddTHH:mm:ss.zzz")
    };
    for (const QString& format : formats) {
      const QDateTime parsed = QDateTime::fromString(normalized, format);
      if (parsed.isValid()) return parsed.toString(QStringLiteral("MM-dd HH:mm:ss"));
    }

    const QDateTime isoParsed = QDateTime::fromString(normalized, Qt::ISODate);
    if (isoParsed.isValid()) return isoParsed.toString(QStringLiteral("MM-dd HH:mm:ss"));

    if (normalized.size() >= 14) return normalized.right(14);
    return normalized;
  };

  const auto buildDeviceCells = [&formatConnectedAtDisplay](int serialNumber, const CachedDeviceStatsRow& row, bool rightColumn) {
    const QString uuidText = row.uuid6.isEmpty() ? QStringLiteral("未登记") : row.uuid6;
    const QString statusText = row.connected ? QStringLiteral("连接中") : QStringLiteral("断开连接");
    const QString statusBg = row.connected ? QStringLiteral("#DCFCE7") : QStringLiteral("#FEE2E2");
    const QString statusFg = row.connected ? QStringLiteral("#166534") : QStringLiteral("#B91C1C");
    const QString connectedAtText = formatConnectedAtDisplay(row.connectedAtText);
    const int totalOnlineSec = std::max(0, static_cast<int>(std::llround(row.onlineDurationSec)));
    const QString durationText = totalOnlineSec >= 60
      ? QStringLiteral("%1分%2秒").arg(totalOnlineSec / 60).arg(totalOnlineSec % 60)
      : QStringLiteral("%1 秒").arg(totalOnlineSec);
    const QString sampleText = QStringLiteral("%1 包 / %2 字节").arg(row.datPackets).arg(row.rxBytes);
    const QString historyLink = row.uuid6.isEmpty()
      ? QStringLiteral("<span style='color:#94A3B8;font-size:12px;font-weight:700;'>历史数据</span>")
      : QStringLiteral("<a href='history:%1' style='color:#0f6cbd;font-size:12px;font-weight:700;text-decoration:none;'>历史数据</a>")
          .arg(row.uuid6.toHtmlEscaped());
    const QString firstCellExtraBorder = rightColumn
      ? QStringLiteral("border-left:1px solid #D9E2EC;")
      : QString();
    const auto fontSizeForText = [](const QString& text, int basePx) {
      const int len = text.trimmed().size();
      if (len > 18) return QString::number(std::max(11, basePx - 2));
      if (len > 12) return QString::number(std::max(12, basePx - 1));
      return QString::number(basePx);
    };
    const QString uuidFontPx = fontSizeForText(uuidText, 15);
    const QString ipFontPx = fontSizeForText(row.ip, 15);
    const QString connectedFontPx = fontSizeForText(connectedAtText, 14);
    const QString durationFontPx = fontSizeForText(durationText, 14);
    const QString sampleFontPx = fontSizeForText(sampleText, 14);

    return QStringLiteral(
      "<td style='padding:14px 4px;border-top:1px solid #E7EEF5;%1border-right:1px solid #E7EEF5;vertical-align:middle;text-align:center;white-space:nowrap;color:#5B7086;font-weight:800;font-size:13px;'>%2</td>"
      "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;%1border-right:1px solid #E7EEF5;vertical-align:middle;text-align:center;white-space:nowrap;'>"
      "<span style='display:inline-block;padding:5px 10px;border-radius:999px;background:%3;color:%4;font-size:12px;font-weight:800;'>%5</span>"
      "</td>"
      "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;border-right:1px solid #E7EEF5;color:#16324A;font-weight:800;font-size:%6px;vertical-align:middle;text-align:center;white-space:nowrap;'>%7</td>"
      "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;border-right:1px solid #E7EEF5;color:#1F2A37;font-weight:700;font-size:%8px;vertical-align:middle;text-align:center;white-space:nowrap;'>%9</td>"
      "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;border-right:1px solid #E7EEF5;color:#33485C;font-weight:600;font-size:%10px;vertical-align:middle;text-align:center;white-space:nowrap;'>%11</td>"
      "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;border-right:1px solid #E7EEF5;color:#33485C;font-weight:600;font-size:%12px;vertical-align:middle;text-align:center;white-space:nowrap;'>%13</td>"
      "<td style='padding:12px 6px;border-top:1px solid #E7EEF5;vertical-align:middle;text-align:center;'>"
      "<div style='color:#33485C;font-weight:700;font-size:%14px;white-space:nowrap;'>%15</div>"
      "<div style='margin-top:4px;'>%16</div>"
      "</td>")
      .arg(firstCellExtraBorder)
      .arg(serialNumber)
      .arg(statusBg)
      .arg(statusFg)
      .arg(statusText)
      .arg(uuidFontPx)
      .arg(uuidText.toHtmlEscaped())
      .arg(ipFontPx)
      .arg(row.ip.toHtmlEscaped())
      .arg(connectedFontPx)
      .arg(connectedAtText.toHtmlEscaped())
      .arg(durationFontPx)
      .arg(durationText.toHtmlEscaped())
      .arg(sampleFontPx)
      .arg(sampleText.toHtmlEscaped())
      .arg(historyLink);
  };

  const int viewportWidth = ui_.sys_status_texts_2->viewport() ? ui_.sys_status_texts_2->viewport()->width() : ui_.sys_status_texts_2->width();
  const int tableWidthPx = std::max(980, viewportWidth);
  const int groupWidthPx = tableWidthPx / 2;
  const int serialWidthPx = std::max(40, groupWidthPx * 7 / 100);
  const int statusWidthPx = std::max(60, groupWidthPx * 10 / 100);
  const int uuidWidthPx = std::max(74, groupWidthPx * 11 / 100);
  const int ipWidthPx = std::max(150, groupWidthPx * 21 / 100);
  const int connectedWidthPx = std::max(134, groupWidthPx * 19 / 100);
  const int durationWidthPx = std::max(92, groupWidthPx * 11 / 100);
  const int sampleWidthPx = std::max(160, groupWidthPx - serialWidthPx - statusWidthPx - uuidWidthPx - ipWidthPx - connectedWidthPx - durationWidthPx);

  QString html;
  html += QStringLiteral(
    "<div style='width:%1px;min-width:%1px;max-width:%1px;margin:0;padding:0;font-family:Microsoft YaHei UI, Segoe UI;'>"
    "<table cellspacing='0' cellpadding='0' style='width:%1px;min-width:%1px;max-width:%1px;margin:0;border-collapse:collapse;table-layout:fixed;background:#FFFFFF;'>"
    "<colgroup>"
    "<col style='width:%2px;'><col style='width:%3px;'><col style='width:%4px;'><col style='width:%5px;'><col style='width:%6px;'><col style='width:%7px;'><col style='width:%8px;'>"
    "<col style='width:%2px;'><col style='width:%3px;'><col style='width:%4px;'><col style='width:%5px;'><col style='width:%6px;'><col style='width:%7px;'><col style='width:%8px;'>"
    "</colgroup>"
    "<tr style='background:#EEF4FB;'>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>序号</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>状态</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>UUID</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>设备IP</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>上次连接</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>在线时长</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>采样统计</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>序号</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>状态</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>UUID</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>设备IP</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>上次连接</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>在线时长</th>"
    "<th style='padding:12px 6px;text-align:center;color:#294761;font-size:13px;font-weight:800;border:1px solid #E7EEF5;white-space:nowrap;'>采样统计</th>"
    "</tr>")
    .arg(tableWidthPx)
    .arg(serialWidthPx)
    .arg(statusWidthPx)
    .arg(uuidWidthPx)
    .arg(ipWidthPx)
    .arg(connectedWidthPx)
    .arg(durationWidthPx)
    .arg(sampleWidthPx);
  for (int index = 0; index < rows.size(); index += 2) {
    html += QStringLiteral("<tr>");
    html += buildDeviceCells(index + 1, rows[index], false);
    if (index + 1 < rows.size()) {
      html += buildDeviceCells(index + 2, rows[index + 1], true);
    } else {
      html += QStringLiteral(
        "<td style='padding:14px 4px;border-top:1px solid #E7EEF5;border-left:1px solid #D9E2EC;border-right:1px solid #E7EEF5;'></td>"
        "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;border-left:1px solid #D9E2EC;border-right:1px solid #E7EEF5;'></td>"
        "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;border-right:1px solid #E7EEF5;'></td>"
        "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;border-right:1px solid #E7EEF5;'></td>"
        "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;border-right:1px solid #E7EEF5;'></td>"
        "<td style='padding:14px 6px;border-top:1px solid #E7EEF5;border-right:1px solid #E7EEF5;'></td>"
        "<td style='padding:12px 6px;border-top:1px solid #E7EEF5;'></td>");
    }
    html += QStringLiteral("</tr>");
  }
  html += QStringLiteral("</table></div>");
  ui_.sys_status_texts_2->setHtml(html);
}

bool AppWindow::eventFilter(QObject* watched, QEvent* event)
{
  if (watched == this && event && (event->type() == QEvent::WindowDeactivate || event->type() == QEvent::Hide)) {
    hidePositionStatusTooltip();
    positionStatusPopupDismissedUuid_.clear();
  }
  if (watched == positionStatusPopupCloseButton_ && event && event->type() == QEvent::MouseButtonPress) {
    positionStatusPopupDismissedUuid_ = normalizeUuid6(hoveredPositionUuid_);
    hidePositionStatusTooltip();
    return true;
  }
  if ((watched == ui_.sys_status_texts_2 || (ui_.sys_status_texts_2 && watched == ui_.sys_status_texts_2->viewport()))
      && event
      && (event->type() == QEvent::Resize || event->type() == QEvent::Show)) {
    scheduleDeviceStatsUiRefresh();
  }
  if ((watched == positionStatusPopup_ || watched == positionStatusPopupLabel_ || watched == positionStatusPopupHistoryButton_ || watched == positionStatusPopupCloseButton_)
      && event
      && (event->type() == QEvent::Enter || event->type() == QEvent::MouseMove || event->type() == QEvent::HoverEnter)) {
      schedulePositionStatusPopupHide();
  }
  if ((watched == positionStatusPopup_ || watched == positionStatusPopupLabel_ || watched == positionStatusPopupHistoryButton_ || watched == positionStatusPopupCloseButton_)
      && event
      && event->type() == QEvent::Leave) {
    schedulePositionStatusPopupHide();
  }
  if (xyPositionPlot_ && watched == xyPositionPlot_ && event
      && (event->type() == QEvent::Enter || event->type() == QEvent::MouseMove || event->type() == QEvent::HoverEnter)) {
    schedulePositionStatusPopupHide();
  }
  if (xyPositionPlot_ && watched == xyPositionPlot_ && event && event->type() == QEvent::Leave) {
    schedulePositionStatusPopupHide();
  }
  return QMainWindow::eventFilter(watched, event);
}

void AppWindow::onToggleDataIncoming(){
  data_stream_enabled_ = !data_stream_enabled_;
  if (ui_.data_imcoming){
    ui_.data_imcoming->setText(data_stream_enabled_ ? QString::fromUtf8("停止接收拷贝")
                                                   : QString::fromUtf8("开始接收拷贝"));
  }
  // 同步绘图暂停状态：暂停接收时也冻结波形窗口；恢复时强制跳到最新
  if (ui_.multi_channel_wave){
    if (!data_stream_enabled_){
      ui_.multi_channel_wave->setProperty("paused", true);
      const auto xr = ui_.multi_channel_wave->xAxis->range();
      ui_.multi_channel_wave->setProperty("hold_left", xr.lower);
      ui_.multi_channel_wave->setProperty("hold_right", xr.upper);
    } else {
      ui_.multi_channel_wave->setProperty("paused", false);
      ui_.multi_channel_wave->setProperty("force_refresh", true);
    }
  }
  {
    const QString plain = data_stream_enabled_ ? QString::fromUtf8("已恢复从后端接收数据")
                                               : QString::fromUtf8("已暂停从后端接收数据");
    if (ui_.sys_status_texts_3){
      const QString withTs = "["+QDateTime::currentDateTime().toString("HH:mm:ss")+"] "+plain;
      ui_.sys_status_texts_3->append(withTs);
    } else {
      appendLog(plain);
    }
  }
}

void AppWindow::onSelectAllParaClicked(){
  // 若当前还没有在线列表，先请求一次列表，延后执行
  if (lastSensors_.isEmpty()) {
    pending_select_all_para_ = true;
    requestList();
    const QString msg = QStringLiteral("[状态查看] 正在获取在线设备列表..."); if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    return;
  }
  // 1) 准备在线设备与标志
  paramStates_.clear(); paramFlags_.clear();
  for (const auto& ip : lastSensors_){ if (!should_send_to_ip(ip)) continue; paramStates_.insert(ip, ParamState{}); paramFlags_.insert(ip, ParamFlags{}); }
  if (paramStates_.isEmpty()){ const QString msg = QStringLiteral("[状态查看] 群发取消：无匹配设备"); if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg); return; }

  // 2) 构造查询帧：CFG0 / UUID0 / BAT0 / GAIN 0x05 / PPS 0x01
  auto build_at0 = [](const char k4[4]){
    std::vector<uint8_t> pkt(19, 0);
    pkt[0]='A'; pkt[1]='T'; pkt[2]='+'; pkt[3]=0x00;
    pkt[4]=k4[0]; pkt[5]=k4[1]; pkt[6]=k4[2]; pkt[7]=k4[3];
    pkt[16]='E'; pkt[17]='A'; pkt[18]='T';
    return pkt;
  };
  const auto pkt_cfg = build_at0("CFG");
  const auto pkt_uuid= build_at0("UUID");
  const auto pkt_bat = build_at0("BAT");
  std::vector<uint8_t> pkt_gain(19,0); // GAIN 05 查询
  pkt_gain[0]='A'; pkt_gain[1]='T'; pkt_gain[2]='+'; pkt_gain[3]=0x00;
  pkt_gain[4]='G'; pkt_gain[5]='A'; pkt_gain[6]='I'; pkt_gain[7]='N'; pkt_gain[8]=0x05; pkt_gain[16]='E'; pkt_gain[17]='A'; pkt_gain[18]='T';
  std::vector<uint8_t> pkt_pps(19,0); // PPS 01 查询
  pkt_pps[0]='A'; pkt_pps[1]='T'; pkt_pps[2]='+'; pkt_pps[3]=0x00;
  pkt_pps[4]='P'; pkt_pps[5]='P'; pkt_pps[6]='S'; pkt_pps[7]=0x00; pkt_pps[8]=0x01; pkt_pps[16]='E'; pkt_pps[17]='A'; pkt_pps[18]='T';

  auto send_pkt = [this](const QString& ip, const std::vector<uint8_t>& pkt, const QString& tag){
    const QByteArray payload(reinterpret_cast<const char*>(pkt.data()), (int)pkt.size());
    QJsonObject p; p["channel"]="sensors"; p["ip"]=ip; p["payload"]=QString::fromLatin1(payload.toBase64());
    QJsonObject o; o["kind"]="request"; o["id"]=QString("ui-send-%1").arg(tag); o["action"]="send_raw"; o["params"]=p;
    sendJson(o);
  };

  // 逐 IP 顺序发送，间隔 300ms；先只发一次
  int stepMs = 300;
  int wave = 0;
  for (const auto& ip : paramStates_.keys()){
    int delay = wave*stepMs; // 错开少量避免拥塞
    QTimer::singleShot(delay, this, [=](){ send_pkt(ip, pkt_cfg,  "cfg0"); }); delay += stepMs;
    QTimer::singleShot(delay, this, [=](){ send_pkt(ip, pkt_uuid, "uuid0"); }); delay += stepMs;
    QTimer::singleShot(delay, this, [=](){ send_pkt(ip, pkt_bat,  "bat0"); }); delay += stepMs;
    QTimer::singleShot(delay, this, [=](){ send_pkt(ip, pkt_gain, "gain05"); }); delay += stepMs;
    QTimer::singleShot(delay, this, [=](){ send_pkt(ip, pkt_pps,  "pps01"); });
    ++wave;
  }

  // 3) 开始收集 15 秒日志
  collectingParams_ = true;
  if (!paramsTimer_) paramsTimer_ = new QTimer(this);
  paramsTimer_->setSingleShot(true);
  connect(paramsTimer_, &QTimer::timeout, this, &AppWindow::finishParamExport);
  paramsTimer_->start(15000);
  // 2.5 秒后检查缺失项，按“未成功的项目”仅补发一次
  QTimer::singleShot(2500, this, &AppWindow::doSecondChanceRetry);
  const QString msg = QStringLiteral("[状态查看] 已下发查询，开始收集 15 秒..."); if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
}

void AppWindow::doSecondChanceRetry(){
  if (!collectingParams_) return;
  // 构造各类查询包
  auto build_at0 = [](const char k4[4]){
    std::vector<uint8_t> pkt(19, 0);
    pkt[0]='A'; pkt[1]='T'; pkt[2]='+'; pkt[3]=0x00;
    pkt[4]=k4[0]; pkt[5]=k4[1]; pkt[6]=k4[2]; pkt[7]=k4[3];
    pkt[16]='E'; pkt[17]='A'; pkt[18]='T';
    return pkt;
  };
  const auto pkt_cfg = build_at0("CFG");
  const auto pkt_uuid= build_at0("UUID");
  const auto pkt_bat = build_at0("BAT");
  std::vector<uint8_t> pkt_gain(19,0);
  pkt_gain[0]='A'; pkt_gain[1]='T'; pkt_gain[2]='+'; pkt_gain[3]=0x00;
  pkt_gain[4]='G'; pkt_gain[5]='A'; pkt_gain[6]='I'; pkt_gain[7]='N'; pkt_gain[8]=0x05; pkt_gain[16]='E'; pkt_gain[17]='A'; pkt_gain[18]='T';
  std::vector<uint8_t> pkt_pps(19,0);
  pkt_pps[0]='A'; pkt_pps[1]='T'; pkt_pps[2]='+'; pkt_pps[3]=0x00;
  pkt_pps[4]='P'; pkt_pps[5]='P'; pkt_pps[6]='S'; pkt_pps[7]=0x00; pkt_pps[8]=0x01; pkt_pps[16]='E'; pkt_pps[17]='A'; pkt_pps[18]='T';
  auto send_pkt = [this](const QString& ip, const std::vector<uint8_t>& pkt, const QString& tag){
    const QByteArray payload(reinterpret_cast<const char*>(pkt.data()), (int)pkt.size());
    QJsonObject p; p["channel"]="sensors"; p["ip"]=ip; p["payload"]=QString::fromLatin1(payload.toBase64());
    QJsonObject o; o["kind"]="request"; o["id"]=QString("ui-retry-%1").arg(tag); o["action"]="send_raw"; o["params"]=p;
    sendJson(o);
  };
  int retryCnt = 0;
  for (auto it = paramFlags_.cbegin(); it != paramFlags_.cend(); ++it){
    const QString ip = it.key(); const ParamFlags& f = it.value(); if (!should_send_to_ip(ip)) continue;
    if (!f.cfg)  { send_pkt(ip, pkt_cfg,  "cfg0");  ++retryCnt; }
    if (!f.uuid) { send_pkt(ip, pkt_uuid, "uuid0"); ++retryCnt; }
    if (!f.bat)  { send_pkt(ip, pkt_bat,  "bat0");  ++retryCnt; }
    if (!f.gain) { send_pkt(ip, pkt_gain, "gain05");++retryCnt; }
    if (!f.pps)  { send_pkt(ip, pkt_pps,  "pps01"); ++retryCnt; }
  }
  if (retryCnt>0){ const QString msg = QStringLiteral("[状态查看] 已对未成功的项目补发一次（共%1条）").arg(retryCnt); if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg); }
}

void AppWindow::collectParamLine(const QString& line){
  // [CFG] / [BAT] / [PPS] / [GAIN] / 以及 [RX] UUID 提示
  auto resolveIp = [&](const QString& token)->QString{
    if (paramStates_.contains(token)) return token;
    // 通过 UUID 后缀反查 IP
    for (auto it = ip_uuid_suffix_.cbegin(); it != ip_uuid_suffix_.cend(); ++it){ if (it.value()==token) return it.key(); }
    return token;
  };
  if (line.contains("[CFG]")){
    // 头部一般形如: "[CFG] 122001" 或 IP；取 [CFG] 之后的第一个 token
    QString ipQ;
    int tag = line.indexOf("[CFG]");
    if (tag>=0){ int s = tag + 5; while (s<line.size() && line[s].isSpace()) ++s; int e=s; while (e<line.size() && !line[e].isSpace()) ++e; QString token=line.mid(s, e-s).trimmed(); ipQ = resolveIp(token); }
    if (!ipQ.isEmpty() && paramStates_.contains(ipQ)){
      auto &st = paramStates_[ipQ]; auto &fl = paramFlags_[ipQ]; fl.cfg=true;
      const QStringList lines = line.split('\n', Qt::SkipEmptyParts);
      for (int i=1;i<lines.size();++i){ const QString l=lines[i].trimmed(); int p=l.indexOf(QLatin1Char(':')); if (p>0){ st.cfgKV.insert(l.left(p).trimmed(), l.mid(p+1).trimmed()); } }
    }
  }
  if (line.contains("[BAT]")){
    int p=line.indexOf("电压:"); if (p>=0){ int s=p+QStringLiteral("电压:").size(); int e=line.indexOf(" mV", s); if (e>s){ bool ok=false; qint64 mv=line.mid(s,e-s).trimmed().toLongLong(&ok); if (ok){
      // 末尾 token 可能是 UUID6 或 IP（如: ... ) 122001）
      QString token;
      int ipPos=line.indexOf("IP=");
      if (ipPos>=0){ int s2=ipPos+3; int e2=line.indexOf(' ', s2); if (e2<0) e2=line.size(); token=line.mid(s2, e2-s2).trimmed(); }
      else { // 取最后一个非空 token
        QString t = line; t = t.simplified(); const QStringList parts = t.split(' '); if (!parts.isEmpty()) token = parts.last();
      }
      QString ipQ = resolveIp(token);
      if (paramStates_.contains(ipQ)){ paramStates_[ipQ].batteryMv=mv; paramFlags_[ipQ].bat=true; }
    } } }
  }
  if (line.contains("[PPS]")){
    QString token; int ipPos=line.indexOf("IP="); if (ipPos>=0){ int s2=ipPos+3; int e2=line.indexOf(' ', s2); if (e2<0) e2=line.size(); token=line.mid(s2, e2-s2).trimmed(); }
    QString ipQ = resolveIp(token);
    if (paramStates_.contains(ipQ)){
      bool has = line.contains(QStringLiteral("已PPS"));
      if (!has && line.contains(QStringLiteral("raw="))){ int rPos=line.indexOf("raw="); int rs=rPos+4; int re=line.indexOf(' ', rs); if (re<0) re=line.size(); bool ok=false; quint64 raw=line.mid(rs,re-rs).toULongLong(&ok); if (ok) has=(raw==1ULL); }
      paramStates_[ipQ].hasPps = has; paramFlags_[ipQ].pps = true;
    }
  }
  if (line.contains("[GAIN]")){
    int gPos = line.indexOf(QStringLiteral("当前二级增益="));
    if (gPos < 0) gPos = line.indexOf(QStringLiteral("gain_position="));
    if (gPos>=0){
      const QString key = line.contains(QStringLiteral("当前二级增益=")) ? QStringLiteral("当前二级增益=") : QStringLiteral("gain_position=");
      int s=gPos+key.size(); int e=line.indexOf(' ', s); if (e<0) e=line.size(); bool ok=false; int gainValue=line.mid(s,e-s).trimmed().toInt(&ok);
      if (ok){ QString token; int ipPos=line.indexOf("IP="); if (ipPos>=0){ int s2=ipPos+3; int e2=line.indexOf(' ', s2); if (e2<0) e2=line.size(); token=line.mid(s2,e2-s2).trimmed(); }
        QString ipQ=resolveIp(token); if (paramStates_.contains(ipQ)){ paramStates_[ipQ].secondaryGainValue=gainValue; paramFlags_[ipQ].gain=true; }
      }
    }
  }
  if (line.contains("[RX]") && line.contains("UUID:")){
    int ipPos=line.indexOf("from "); if (ipPos>=0){ int s=ipPos+5; int e=line.indexOf(' ', s); if (e<0) e=line.indexOf(')', s); QString ipTok=line.mid(s,(e>s?e:s)-s).trimmed(); int uPos=line.indexOf("UUID:", e); if (uPos>=0){ int us=uPos+5; int ue=line.indexOf(')', us); QString suf=line.mid(us,(ue>us?ue:line.size())-us).trimmed(); const QString displaySuffix = normalizeUuid6(suf); const QString displayText = normalizeUuidDisplayText(suf); if(!ipTok.isEmpty()&&!displaySuffix.isEmpty()){ ip_uuid_suffix_.insert(ipTok, displaySuffix); if (!displayText.isEmpty()) ip_uuid_display_.insert(ipTok, displayText); QString ipQ=resolveIp(ipTok); if (paramStates_.contains(ipQ)) { paramStates_[ipQ].uuid=displaySuffix; paramFlags_[ipQ].uuid=true; } } } }
  }
}

void AppWindow::updateBatteryCacheFromLogLine(const QString& line) {
  if (!line.contains(QStringLiteral("[BAT]"))) return;
  const int p = line.indexOf(QStringLiteral("电压:"));
  if (p < 0) return;
  const int s = p + QStringLiteral("电压:").size();
  const int e = line.indexOf(QStringLiteral(" mV"), s);
  if (e <= s) return;

  bool ok = false;
  const qint64 mv = line.mid(s, e - s).trimmed().toLongLong(&ok);
  if (!ok) return;

  QString token;
  const int ipPos = line.indexOf(QStringLiteral("IP="));
  if (ipPos >= 0) {
    const int start = ipPos + 3;
    int end = line.indexOf(' ', start);
    if (end < 0) end = line.size();
    token = line.mid(start, end - start).trimmed();
  } else {
    const QString simplified = line.simplified();
    const QStringList parts = simplified.split(' ');
    if (!parts.isEmpty()) token = parts.last();
  }

  QString ip = token;
  if (!lastSensors_.contains(ip)) {
    const QString uuid6 = normalizeUuid6(token);
    if (uuid6.size() == 6) {
      for (auto it = ip_uuid_suffix_.cbegin(); it != ip_uuid_suffix_.cend(); ++it) {
        if (normalizeUuid6(it.value()) == uuid6) {
          ip = it.key();
          break;
        }
      }
    }
  }
  if (ip.trimmed().isEmpty()) return;

  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  latestBatteryMvByIp_.insert(ip, mv);
  latestBatteryUpdatedMsByIp_.insert(ip, nowMs);

  const QString uuid6 = normalizeUuid6(ip_uuid_suffix_.value(ip));
  auto& cached = upsertCachedDeviceStatsRow(ip, uuid6);
  cached.batteryMv = mv;
  scheduleDeviceStatsUiRefresh();

  if (!uuid6.isEmpty()) {
    PositionStatusSnapshot snapshot = latestPositionStatusByUuid_.value(uuid6);
    snapshot.ip = ip;
    snapshot.uuid6 = uuid6;
    snapshot.batteryMv = mv;
    snapshot.timeText = QDateTime::fromMSecsSinceEpoch(nowMs).toString(QStringLiteral("MM-dd HH:mm:ss"));
    latestPositionStatusByUuid_.insert(uuid6, snapshot);
  }
}

void AppWindow::finishParamExport(){
  if (paramsTimer_){ paramsTimer_->stop(); disconnect(paramsTimer_, nullptr, this, nullptr); }
  collectingParams_ = false;
  // 导出为 CSV（通用），若启用 QXlsx 可额外导出 xlsx
  const QString ts = QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss");
  QString baseDir = QCoreApplication::applicationDirPath() + "/xls"; QDir().mkpath(baseDir);
  int okCnt=0, total=paramStates_.size();
  for (auto it = paramStates_.cbegin(); it != paramStates_.cend(); ++it){
    const QString ip = it.key(); ParamState st = it.value();
    QString suffix = st.uuid; if (suffix.isEmpty()) suffix = ip_uuid_suffix_.value(ip); if (suffix.size()>=6) suffix = suffix.right(6);
    if (suffix.isEmpty()) suffix = ip;
    const QString csv = baseDir + QString("/sensor_params_%1_%2.csv").arg(suffix, ts);
    QFile f(csv); if (f.open(QIODevice::WriteOnly|QIODevice::Truncate|QIODevice::Text)){
      QTextStream os(&f);
#if QT_VERSION < QT_VERSION_CHECK(6,0,0)
      os.setCodec("UTF-8");
#endif
      os << "Parameter,Value,Description\n";
      os << "uuid," << suffix << ",后6位或IP\n";
      if (st.batteryMv>=0) os << "battery_mV," << st.batteryMv << ",STA0/BAT0/EST\n";
      if (st.secondaryGainValue>=0) os << "secondary_gain," << st.secondaryGainValue << ",当前二级增益值\n";
      os << "pps," << (st.hasPps?"1":"0") << ",PPS状态\n";
      for (auto kv = st.cfgKV.cbegin(); kv != st.cfgKV.cend(); ++kv){ QString v = kv.value(); v.replace(","," "); os << kv.key() << "," << v << ",CFG\n"; }
      f.close(); ++okCnt;
    }
#if HAS_QXLSX
    // 可选：写 xlsx（简单表 3 列）
    {
      QXlsx::Document xlsx; xlsx.addSheet("Sheet1");
      xlsx.write(1,1,"Parameter"); xlsx.write(1,2,"Value"); xlsx.write(1,3,"Description");
      int r=2; xlsx.write(r,1,"uuid"); xlsx.write(r,2,suffix); xlsx.write(r++,3,QStringLiteral("后6位或IP"));
      if (st.batteryMv>=0){ xlsx.write(r,1,"battery_mV"); xlsx.write(r,2,st.batteryMv); xlsx.write(r++,3,"STA0/BAT0/EST"); }
      if (st.secondaryGainValue>=0){ xlsx.write(r,1,"secondary_gain"); xlsx.write(r,2,st.secondaryGainValue); xlsx.write(r++,3,QStringLiteral("当前二级增益值")); }
      xlsx.write(r,1,"pps"); xlsx.write(r,2, st.hasPps?1:0); xlsx.write(r++,3,QStringLiteral("PPS状态"));
      for (auto kv = st.cfgKV.cbegin(); kv != st.cfgKV.cend(); ++kv){ xlsx.write(r,1,kv.key()); xlsx.write(r,2,kv.value()); xlsx.write(r++,3,"CFG"); }
      const QString xlf = baseDir + QString("/sensor_params_%1_%2.xlsx").arg(suffix, ts);
      xlsx.saveAs(xlf);
    }
#endif
  }
  const QString msg = QStringLiteral("[导出汇总] 成功%1 / 共%2台（CSV，若有QXlsx则同时生成xlsx）").arg(okCnt).arg(total);
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
}

void AppWindow::onSelectConditionClicked(){
  // 选择多个 xlsx 文件（若无 QXlsx，将提示不支持预览）
  QSettings settings("dss", "uwb_station_lite");
  QString lastPath = settings.value("condition/last_path").toString();
  QStringList files = QFileDialog::getOpenFileNames(this, QString::fromUtf8("选择设备状态 xlsx 文件(可多选)"), lastPath, "Excel (*.xlsx);;所有文件 (*.*)");
  if (files.isEmpty()){ const QString msg = QStringLiteral("[状态查看] 已取消：未选择文件"); if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg); return; }
  settings.setValue("condition/last_path", QFileInfo(files.first()).absolutePath()); settings.sync();
  conditionFiles_ = files; conditionIndex_ = 0;
#if HAS_QXLSX
  if (!conditionView_){
    conditionView_ = new QWidget(nullptr); conditionView_->setWindowTitle(QString::fromUtf8("设备状态查看")); conditionView_->setAttribute(Qt::WA_DeleteOnClose, false);
    auto* layout = new QVBoxLayout(conditionView_);
    conditionTable_ = new QTableWidget(conditionView_);
    conditionTable_->setColumnCount(3);
    conditionTable_->setHorizontalHeaderLabels({"Parameter","Value","Description"});
    conditionTable_->horizontalHeader()->setStretchLastSection(true);
    conditionTable_->verticalHeader()->setVisible(false);
    conditionTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(conditionTable_);
    auto* btnLayout = new QHBoxLayout(); auto* prevBtn = new QPushButton(QString::fromUtf8("上一张"), conditionView_); auto* nextBtn = new QPushButton(QString::fromUtf8("下一张"), conditionView_);
    btnLayout->addWidget(prevBtn); btnLayout->addWidget(nextBtn); layout->addLayout(btnLayout);
    connect(prevBtn, &QPushButton::clicked, this, &AppWindow::onConditionPrevClicked);
    connect(nextBtn, &QPushButton::clicked, this, &AppWindow::onConditionNextClicked);
  }
  renderCurrentCondition(); conditionView_->resize(900,600); conditionView_->show(); conditionView_->raise();
#else
  const QString msg = QStringLiteral("[状态查看] 当前构建未启用QXlsx，无法预览xlsx（已记录文件路径）\n%1").arg(files.join("\n"));
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
#endif
}

void AppWindow::handleAppAboutToQuit()
{
  if (remeasureDialog_ && remeasureDialog_->isVisible()) remeasureDialog_->reject();
  if (tunnelTrackingTimer_) tunnelTrackingTimer_->stop();
  uwbAutoCancelled_ = true;
  if (uwbWaitLoop_) uwbWaitLoop_->quit();
  if (uwbViewRangeFlushTimer_) uwbViewRangeFlushTimer_->stop();
  clearUwbViewRuntimeBuffers();
  if (systemFilePlotHostPage_) {
    systemFilePlotHostPage_->shutdown();
  }
  stopUwbIsolatedProcess();
  if (uwbPlugin_) {
    if (uwbPluginScrollArea_) {
      uwbPluginScrollArea_->takeWidget();
    }
    uwbPlugin_->destroyView();
    uwbPlugin_ = nullptr;
    uwbPluginView_ = nullptr;
  }
  flushPendingMainLog();
  flushPendingSensorStatusCsvRows();
  if (sock_) {
    disconnect(sock_, nullptr, this, nullptr);
    if (sock_->state() != QAbstractSocket::UnconnectedState) {
      sock_->disconnectFromHost();
      if (sock_->state() != QAbstractSocket::UnconnectedState) {
        sock_->waitForDisconnected(300);
      }
      if (sock_->state() != QAbstractSocket::UnconnectedState) {
        sock_->abort();
      }
    }
  }
  clearUiRuntimeWaveCache(false);
}

void AppWindow::onConditionPrevClicked(){ if (conditionFiles_.isEmpty()) return; if (conditionIndex_>0){ --conditionIndex_; renderCurrentCondition(); } }
void AppWindow::onConditionNextClicked(){ if (conditionFiles_.isEmpty()) return; if (conditionIndex_+1<conditionFiles_.size()){ ++conditionIndex_; renderCurrentCondition(); } }

void AppWindow::renderCurrentCondition(){
#if HAS_QXLSX
  if (!conditionTable_ || conditionFiles_.isEmpty() || conditionIndex_<0 || conditionIndex_>=conditionFiles_.size()) return;
  const QString file = conditionFiles_.at(conditionIndex_);
  QXlsx::Document xlsx(file);
  if (!xlsx.isLoadPackage()){ const QString msg = QStringLiteral("[状态查看] 打开失败: %1").arg(file); if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg); return; }
  QVector<QList<QString>> rows;
  for (int r=1; r<=100; ++r){
    const auto a = xlsx.read(r,1).toString(); const auto b = xlsx.read(r,2).toString(); const auto c = xlsx.read(r,3).toString();
    if (a.isEmpty() && b.isEmpty() && c.isEmpty()){ if (r>5) break; }
    rows.push_back({a,b,c});
  }
  conditionTable_->clearContents(); conditionTable_->setRowCount(rows.size()); conditionTable_->setHorizontalHeaderLabels({"Parameter","Value","Description"});
  for (int i=0;i<rows.size();++i){ const auto& row=rows[i]; conditionTable_->setItem(i,0,new QTableWidgetItem(row.value(0))); conditionTable_->setItem(i,1,new QTableWidgetItem(row.value(1))); conditionTable_->setItem(i,2,new QTableWidgetItem(row.value(2))); }
  conditionTable_->resizeColumnsToContents(); conditionTable_->setSortingEnabled(false);
  const QString msg = QStringLiteral("[状态查看] 显示 %1/%2 -> %3").arg(conditionIndex_+1).arg(conditionFiles_.size()).arg(QFileInfo(file).fileName()); if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
#else
  Q_UNUSED(this);
#endif
}

void AppWindow::doConnect(){
  const QString host = cloud_gateway_mode_
    ? cloud_gateway_host_.trimmed()
    : (current_backend_host_.trimmed().isEmpty() ? QStringLiteral("127.0.0.1") : current_backend_host_.trimmed());
  const quint16 port = cloud_gateway_mode_ ? cloud_gateway_port_ : control_port_;
  appendLog(cloud_gateway_mode_
    ? QString("Connecting cloud gateway %1:%2 board=%3...").arg(host).arg(port).arg(cloud_gateway_board_id_)
    : QString("Connecting %1:%2...").arg(host).arg(port));
  updateConnectionBadges(QStringLiteral("连接中..."), QStringLiteral("failed"));
  cloud_gateway_logged_in_ = false;
  rx_.clear(); sock_->abort(); sock_->connectToHost(host, port);
}

void AppWindow::onConnected(){
  if(!cloud_gateway_mode_)syncProject();
  updateConnectionBadges(cloud_gateway_mode_ ? QStringLiteral("云端已连接") : QStringLiteral("已连接"), QStringLiteral("listening"));
  appendLog(cloud_gateway_mode_ ? QStringLiteral("Cloud gateway TCP connected.") : QStringLiteral("Connected."));
  appendLog(QStringLiteral("[auto] UUID后自动查询电压=%1（列表补偿已启用）")
    .arg(autoBatteryAfterUuid_ ? QStringLiteral("开启") : QStringLiteral("关闭")));
  if (cloud_gateway_mode_) {
    sendCloudLogin();
    return;
  }
  sendHello();
  // Synchronize the Launcher-selected automatic UUID/NTP options with an
  // already-running backend. Previously these values were only inherited
  // when the backend process was created.
  {
    QJsonObject options;
    if (qEnvironmentVariableIsSet("UI_AUTO_UUID_ON_CONNECT")) {
      options.insert(QStringLiteral("auto_uuid"),
                     qEnvironmentVariable("UI_AUTO_UUID_ON_CONNECT") == QByteArrayLiteral("1"));
    }
    if (qEnvironmentVariableIsSet("UI_AUTO_NTP_AFTER_UUID")) {
      options.insert(QStringLiteral("auto_ntp"),
                     qEnvironmentVariable("UI_AUTO_NTP_AFTER_UUID") == QByteArrayLiteral("1"));
    }
    options.insert(QStringLiteral("ui_raw_sensor_bytes"),
                   (rawHexBytesCheck_ && rawHexBytesCheck_->isChecked()) ||
                   (rawByteDecodeCheck_ && rawByteDecodeCheck_->isChecked()));
    // Declare this control connection as an interactive waveform consumer.
    // Complete DAT frames are only needed by the headless cloud archive and
    // would otherwise duplicate the high-rate stream over localhost.
    options.insert(QStringLiteral("ui_wave_samples"), true);
    options.insert(QStringLiteral("sensor_dat_frames"), false);
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("request"));
    request.insert(QStringLiteral("id"), QStringLiteral("ui-sync-auto-options"));
    request.insert(QStringLiteral("action"), QStringLiteral("set_options"));
    request.insert(QStringLiteral("params"), options);
    sendJson(request);
  }
  requestList();
}
// Session IDs are scoped to a backend and an IP. Do not apply queued events
// from a retired connection to its replacement, including the general UI path.
bool AppWindow::acceptDeviceEvent(const QString& event, const QJsonObject& data) {
  const auto ip = data["ip"].toString();
  const auto session = data["session_id"].toString();
  const auto generation = session.toULongLong();
  if (ip.isEmpty() || !generation) return true; // Legacy events without an ID.
  const auto previous = lastSensorGeneration_.value(ip);
  if (generation < previous) return false;
  const bool lifecycle = event == "sensors_count_changed";
  const bool opening = lifecycle && data["state"].toString() == "connected";
  if (previous == generation && !fastSessions_.contains(ip)) return false;
  if (opening || (generation > previous && !lifecycle)) {
    const auto key = tunnelKeysByIp_.value(ip);
    if (generation > previous && previous && !key.isEmpty()) {
      robotImu_.remove(key);
      auto nav = navigation_.find(key);
      if (nav != navigation_.end()) nav->interrupt(tr("设备重新连接，请核对安装与航向"), navigationNow());
    }
    lastSensorGeneration_[ip] = generation;
    fastSessions_[ip] = session;
  } else if (lifecycle) {
    lastSensorGeneration_[ip] = generation;
  }
  return true;
}

void AppWindow::onDisconnected(){
  lastSensorGeneration_.clear();
  otaFlashSession_.clear();
  for (auto& nav : navigation_) nav.interrupt(tr("后端连接中断"), navigationNow());
  fastSessions_.clear();fastCapable_.clear();
  if(!fastParticipants_.isEmpty()) {uwbAutoCancelled_=true;if(uwbWaitLoop_)uwbWaitLoop_->quit();}
  projectReady_=false;projectEpoch_.clear();
  if (deviceSettingsPanel_) deviceSettingsPanel_->setBackendConnected(false);
  autoBatteryRequestQueue_.clear();
  autoBatteryQueuedIps_.clear();
  autoBatteryRequestedIps_.clear();
  autoBatteryForcedIps_.clear();
  udpReconnectFollowUpActive_ = false;
  updateConnectionBadges(QStringLiteral("已断开连接"), QStringLiteral("disconnected"));
  for (auto it = cachedDeviceStatsRows_.begin(); it != cachedDeviceStatsRows_.end(); ++it) {
    it->connected = false;
  }
  scheduleDeviceStatsUiRefresh();
  appendLog("Disconnected.");
}
void AppWindow::onErrorOccurred(QAbstractSocket::SocketError){ updateConnectionBadges(QStringLiteral("连接异常"), QStringLiteral("failed")); appendLog("Socket error: "+sock_->errorString()); }

void AppWindow::resetConnectionRuntimeState(const QString& reason){
  if (deviceSettingsPanel_) deviceSettingsPanel_->reset();
  rx_.clear();
  processingSocketMessages_ = false;
  socketMessagePumpScheduled_ = false;
  cloud_gateway_logged_in_ = false;
  recentRequestMsByKey_.clear();
  pendingUwbHostControlRequests_.clear();
  pendingSingleUwbCommandResponses_.clear();
  uwbPendingResults_.clear();
  uwbAutoRetryContexts_.clear();
  singleUwbMeasureWait_ = SingleUwbMeasureWaitContext{};
  calibrationAckReceived_ = false;
  calibrationChannelAckReceived_ = false;
  calibrationMeasureEndPending_ = false;
  calibrationMeasureEndSent_ = false;

  lastSensors_.clear();
  selected_ip2_.clear();
  selected_ips2_.clear();
  selectedPollingIps_.clear();
  pending_open_ip_picker2_ = false;
  pending_select_all_para_ = false;
  autoBatteryRequestQueue_.clear();
  autoBatteryQueuedIps_.clear();
  autoBatteryRequestedIps_.clear();
  autoBatteryForcedIps_.clear();
  udpReconnectFollowUpActive_ = false;
  ip_uuid_suffix_.clear();
  ip_uuid_display_.clear();
  cachedDeviceStatsRows_.clear();
  latestBatteryMvByIp_.clear();
  latestBatteryUpdatedMsByIp_.clear();
  latestPositionStatusByUuid_.clear();
  latestUwbTagCoordinatesByUuid_.clear();
  multiWaveCache_.clear();
  waveEffectiveSamplesByIp_.clear();
  wavePacketMsByIp_.clear();
  wavePlotDirty_ = false;
  clearUwbViewRuntimeBuffers();

  if (ui_.lcdNumber_2) ui_.lcdNumber_2->display(0);
  if (ui_.ip_combo_2) ui_.ip_combo_2->setText(QStringLiteral("请选择设备"));
  updateDeviceStatsOverview(0, 0, 0, 0, 0);
  scheduleDeviceStatsUiRefresh();
  scheduleWavePlotRefresh(true);
  appendLog(QStringLiteral("[connection] 已清空旧连接运行态：%1").arg(reason));
}

void AppWindow::updateConnectionBadges(const QString& text, const QString& state){
  if (deviceSettingsPanel_) deviceSettingsPanel_->setBackendConnected(
      sock_ && sock_->state() == QAbstractSocket::ConnectedState &&
      (!cloud_gateway_mode_ || cloud_gateway_logged_in_));
  const QString displayText = connectionModeStatusText(text);
  applyBadgeState(ui_.listen_status_badge, displayText, state);
}

QString AppWindow::connectionModeStatusText(const QString& statusText) const {
  const QString normalized = statusText.trimmed();
  const QString mode = cloud_gateway_mode_ ? QStringLiteral("云端") : QStringLiteral("本地");
  if (normalized == QStringLiteral("已连接") || normalized == QStringLiteral("云端已连接") || normalized == QStringLiteral("云端已登录")) {
    return mode + QStringLiteral("连接");
  }
  if (normalized == QStringLiteral("连接中...")) {
    return mode + QStringLiteral("连接中...");
  }
  if (normalized == QStringLiteral("已断开连接")) {
    return mode + QStringLiteral("断开");
  }
  if (normalized == QStringLiteral("连接异常")) {
    return mode + QStringLiteral("异常");
  }
  if (normalized == QStringLiteral("云端登录失败")) {
    return QStringLiteral("云端登录失败");
  }
  return mode + QStringLiteral(" ") + normalized;
}

void AppWindow::rememberBackendHost(const QString& host){
  const QString normalized = host.trimmed();
  if (normalized.isEmpty()) return;
  current_backend_host_ = normalized;
  backend_host_history_.removeAll(normalized);
  backend_host_history_.push_front(normalized);
  while (backend_host_history_.size() > 8) backend_host_history_.removeLast();
}

void AppWindow::configureCloudGatewayModeFromArguments(){
  QSettings settings(QStringLiteral("dss"), QStringLiteral("uwb_station_lite"));
  cloud_gateway_mode_ = settings.value(QStringLiteral("cloud/enabled"), cloud_gateway_mode_).toBool();
  current_backend_host_ = settings.value(QStringLiteral("backend/host"), current_backend_host_).toString();
  control_port_ = static_cast<quint16>(settings.value(QStringLiteral("backend/port"), control_port_).toInt());
  cloud_gateway_host_ = settings.value(QStringLiteral("cloud/host"), cloud_gateway_host_).toString();
  cloud_gateway_port_ = static_cast<quint16>(settings.value(QStringLiteral("cloud/port"), cloud_gateway_port_).toInt());
  cloud_gateway_username_ = settings.value(QStringLiteral("cloud/username"), cloud_gateway_username_).toString();
  cloud_gateway_password_ = settings.value(QStringLiteral("cloud/password"), cloud_gateway_password_).toString();
  cloud_gateway_token_ = settings.value(QStringLiteral("cloud/token"), cloud_gateway_token_).toString();
  cloud_gateway_board_id_ = settings.value(QStringLiteral("cloud/boardId"), cloud_gateway_board_id_).toString();
  cloud_gateway_client_id_ = settings.value(QStringLiteral("cloud/clientId"), cloud_gateway_client_id_).toString().trimmed();
  if (cloud_gateway_client_id_.isEmpty() || cloud_gateway_client_id_.startsWith(QStringLiteral("ui-"))) {
    cloud_gateway_client_id_ = QStringLiteral("uwb-host-01");
  }

  const QStringList args = QCoreApplication::arguments();
  if (commandLineHasFlag(args, QStringLiteral("--cloud-gateway"))
      || commandLineHasFlag(args, QStringLiteral("--cloud-mode"))) {
    cloud_gateway_mode_ = true;
  }
  if (!cloud_gateway_mode_) return;

  cloud_gateway_host_ = commandLineOptionValue(args, QStringLiteral("--cloud-host"), cloud_gateway_host_);
  QString portText = commandLineOptionValue(args, QStringLiteral("--cloud-port"), QString::number(cloud_gateway_port_));
  bool portOk = false;
  const int parsedPort = portText.toInt(&portOk);
  if (portOk && parsedPort > 0 && parsedPort <= 65535) cloud_gateway_port_ = static_cast<quint16>(parsedPort);
  cloud_gateway_username_ = commandLineOptionValue(args, QStringLiteral("--cloud-user"), cloud_gateway_username_);
  cloud_gateway_password_ = commandLineOptionValue(args, QStringLiteral("--cloud-password"), cloud_gateway_password_);
  cloud_gateway_token_ = commandLineOptionValue(args, QStringLiteral("--cloud-token"), cloud_gateway_token_);
  cloud_gateway_board_id_ = commandLineOptionValue(args, QStringLiteral("--cloud-board"), cloud_gateway_board_id_);
  cloud_gateway_client_id_ = commandLineOptionValue(args, QStringLiteral("--cloud-client-id"), cloud_gateway_client_id_).trimmed();
  if (cloud_gateway_client_id_.isEmpty()) cloud_gateway_client_id_ = QStringLiteral("uwb-host-01");
}

void AppWindow::sendCloudLogin(){
  if (!sock_) return;
  if (cloud_gateway_token_.trimmed().isEmpty() &&
      (cloud_gateway_username_.trimmed().isEmpty() || cloud_gateway_password_.isEmpty())) {
    cloud_gateway_logged_in_ = false;
    updateConnectionBadges(QStringLiteral("云端未配置账号"), QStringLiteral("error"));
    appendLog(QStringLiteral("[cloud] 请在服务器连接设置中填写云端用户名/密码或 token 后再连接。"));
    return;
  }
  QJsonObject login;
  login.insert(QStringLiteral("type"), QStringLiteral("login"));
  login.insert(QStringLiteral("clientId"), cloud_gateway_client_id_);
  if (!cloud_gateway_token_.trimmed().isEmpty()) {
    login.insert(QStringLiteral("token"), cloud_gateway_token_.trimmed());
  } else {
    login.insert(QStringLiteral("username"), cloud_gateway_username_);
    login.insert(QStringLiteral("password"), cloud_gateway_password_);
  }
  writeSocketFrame(QStringLiteral("ui_to_cloud_gateway"), packFrame(login));
}

void AppWindow::handleCloudEnvelope(const QJsonObject& envelope, bool* consumed){
  if (consumed) *consumed = true;
  if (envelope.value(QStringLiteral("requiresAck")).toBool(false)) {
    sendCloudDeliveryAck(envelope, envelope.value(QStringLiteral("deliveryHop")).toString(
      QStringLiteral("gateway_to_ui")));
  }
  const QString type = envelope.value(QStringLiteral("type")).toString();
  if (type == QStringLiteral("login_result")) {
    cloud_gateway_logged_in_ = envelope.value(QStringLiteral("ok")).toBool(false);
    if (cloud_gateway_logged_in_) {
      const QString assignedClientId = envelope.value(QStringLiteral("clientId")).toString();
      if (!assignedClientId.isEmpty()) cloud_gateway_client_id_ = assignedClientId;
      updateConnectionBadges(QStringLiteral("云端已登录"), QStringLiteral("listening"));
      appendLog(QStringLiteral("[cloud] gateway login ok: %1:%2 board=%3 clientId=%4")
        .arg(cloud_gateway_host_)
        .arg(cloud_gateway_port_)
        .arg(cloud_gateway_board_id_)
        .arg(cloud_gateway_client_id_));
      requestCloudBoardList();
      requestCloudStatusReport(true);
      // Cloud mode must select the same backend stream role as local mode.
      // Without this request the headless default remains DAT-archive-only,
      // so the cloud UI receives device metadata but no realtime waveform.
      QJsonObject streamOptions;
      streamOptions.insert(QStringLiteral("ui_raw_sensor_bytes"),
        (rawHexBytesCheck_ && rawHexBytesCheck_->isChecked()) ||
        (rawByteDecodeCheck_ && rawByteDecodeCheck_->isChecked()));
      streamOptions.insert(QStringLiteral("ui_wave_samples"), true);
      streamOptions.insert(QStringLiteral("sensor_dat_frames"), false);
      QJsonObject streamRequest;
      streamRequest.insert(QStringLiteral("kind"), QStringLiteral("request"));
      streamRequest.insert(QStringLiteral("id"), QStringLiteral("ui-cloud-stream-options"));
      streamRequest.insert(QStringLiteral("action"), QStringLiteral("set_options"));
      streamRequest.insert(QStringLiteral("params"), streamOptions);
      sendJson(streamRequest);
      sendHello();
      requestList();
      if (uwbCloudConfigPending_) {
        sendUwbConfigToCloud(false);
      }
    } else {
      updateConnectionBadges(QStringLiteral("云端登录失败"), QStringLiteral("failed"));
      appendLog(QStringLiteral("[cloud] login failed: %1").arg(envelope.value(QStringLiteral("message")).toString()));
    }
    return;
  }
  if (type == QStringLiteral("backend_message")) {
    const QString boardId = envelope.value(QStringLiteral("boardId")).toString().trimmed();
    if (!boardId.isEmpty() && !cloud_gateway_board_id_.trimmed().isEmpty() && boardId != cloud_gateway_board_id_) {
      return;
    }
    if (!boardId.isEmpty() && cloud_gateway_board_id_.trimmed().isEmpty()) {
      selectCloudBoard(boardId, false);
    }
    const QJsonObject payload = envelope.value(QStringLiteral("payload")).toObject();
    if (!payload.isEmpty()) {
      if (handleUwbCloudControlPayload(envelope, payload)) {
        return;
      }
      QByteArray frame = packFrame(payload);
      rx_.prepend(frame);
      if (consumed) *consumed = false;
    }
    return;
  }
  if (type == QStringLiteral("boards")) {
    updateCloudBoardList(envelope.value(QStringLiteral("boards")).toArray(), true);
    appendLog(QStringLiteral("[cloud] boards: %1").arg(QString::fromUtf8(QJsonDocument(envelope).toJson(QJsonDocument::Compact))));
    return;
  }
  if (type == QStringLiteral("server_status")) {
    showServerStatusDialog(envelope);
    return;
  }
  if (type == QStringLiteral("status_report_snapshot")) {
    handleCloudStatusReportSnapshot(envelope);
    return;
  }
  if (type == QStringLiteral("sensor_data_files")) {
    handleServerDataFiles(envelope);
    return;
  }
  if (type == QStringLiteral("sensor_data_chunk")) {
    handleServerDataChunk(envelope);
    return;
  }
  if (type == QStringLiteral("gateway_log")) {
    showServerLogsDialog(envelope);
    return;
  }
  if (type == QStringLiteral("gateway_alarm")) {
    const QString deliveryId = envelope.value(QStringLiteral("deliveryId")).toString();
    if (!deliveryId.isEmpty() && cloud_alarm_delivery_ids_.contains(deliveryId)) return;
    if (!deliveryId.isEmpty()) {
      cloud_alarm_delivery_ids_.insert(deliveryId);
      if (cloud_alarm_delivery_ids_.size() > 2000) cloud_alarm_delivery_ids_.clear();
    }
    const QString source = envelope.value(QStringLiteral("source")).toString(QStringLiteral("cloud_gateway"));
    const QString event = envelope.value(QStringLiteral("event")).toString(QStringLiteral("unknown"));
    const QString message = envelope.value(QStringLiteral("message")).toString(QStringLiteral("未提供异常详情"));
    const qint64 occurredAtMs = static_cast<qint64>(envelope.value(QStringLiteral("occurredAtMs")).toDouble(
      QDateTime::currentMSecsSinceEpoch()));
    const QString time = QDateTime::fromMSecsSinceEpoch(occurredAtMs).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    const QString alarmText = QStringLiteral("[%1] [%2] %3：%4").arg(time, source, event, message);
    if (ui_.sys_status_texts_7) ui_.sys_status_texts_7->append(alarmText);
    appendAlarmRecord(source, time, QStringLiteral("[%1] %2").arg(event, message));
    return;
  }
  if (type == QStringLiteral("service_action_result")) {
    showServiceActionResult(envelope);
    return;
  }
  if (!type.isEmpty()) {
    appendLog(QStringLiteral("[cloud] %1: %2").arg(type, QString::fromUtf8(QJsonDocument(envelope).toJson(QJsonDocument::Compact))));
    return;
  }
  if (consumed) *consumed = false;
}

bool AppWindow::handleUwbCloudControlPayload(const QJsonObject& envelope, const QJsonObject& payload) {
  Q_UNUSED(envelope);
  const QString kind = payload.value(QStringLiteral("kind")).toString();
  if (kind == QStringLiteral("ack")) {
    const QString ackId = payload.value(QStringLiteral("ackMessageId")).toString(
      payload.value(QStringLiteral("messageId")).toString());
    if (!ackId.isEmpty()) {
      const bool removed = pendingUwbCloudMessages_.remove(ackId) > 0;
      if (removed) {
        appendUwbLog(QStringLiteral("[UWB_CLOUD] 云端已确认：%1 id=%2")
          .arg(payload.value(QStringLiteral("ackKind")).toString(QStringLiteral("message")), ackId), true);
      }
    }
    return true;
  }
  if (kind == QStringLiteral("error")) {
    const QString relatedId = payload.value(QStringLiteral("ackMessageId")).toString(
      payload.value(QStringLiteral("messageId")).toString());
    const QString code = payload.value(QStringLiteral("code")).toString(QStringLiteral("unknown"));
    if (code == QStringLiteral("config_required")) {
      auto it = pendingUwbCloudMessages_.find(relatedId);
      if (it != pendingUwbCloudMessages_.end()) {
        it.value().nextSendMs = QDateTime::currentMSecsSinceEpoch() + 2500;
      }
      uwbCloudConfigPending_ = true;
      sendUwbConfigToCloud(false);
    } else if (!relatedId.isEmpty()) {
      pendingUwbCloudMessages_.remove(relatedId);
    }
    appendUwbLog(QStringLiteral("[UWB_CLOUD] 云端返回错误：%1 %2 id=%3")
      .arg(code)
      .arg(payload.value(QStringLiteral("message")).toString())
      .arg(relatedId), true);
    return true;
  }
  return false;
}

QString AppWindow::requestDebounceKey(const QJsonObject& o) const {
  if (o.value(QStringLiteral("kind")).toString() != QStringLiteral("request")) return QString();
  const QString action = o.value(QStringLiteral("action")).toString();
  if (action != QStringLiteral("send_raw") &&
      action != QStringLiteral("broadcast_raw") &&
      action != QStringLiteral("adjust_mode_start") &&
      action != QStringLiteral("adjust_mode_stop") &&
      action != QStringLiteral("udp_brod") &&
      action != QStringLiteral("list_devices")) {
    return QString();
  }
  if (o.value("id").toString().startsWith("ufst-")) return {};
  // Consecutive network rounds and targeted repeats can send identical
  // reset, responder and poll packets inside the button debounce window.
  if (!debugNetworkBatch_.isEmpty() && uwbAutoSessionActive_ &&
      action == QStringLiteral("send_raw") && o.value("id") == QStringLiteral("ui-send-uwb")) return {};
  QJsonObject normalized = o;
  normalized.remove(QStringLiteral("id"));
  return action + QStringLiteral("|") + QString::fromUtf8(QJsonDocument(normalized).toJson(QJsonDocument::Compact));
}

bool AppWindow::shouldDisplayStatusLine(const QString& text) {
  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  const int debounceMs = text.startsWith(QStringLiteral("[auto-flow]")) ? 2500 : 800;
  if (text == lastStatusLineText_ && (nowMs - lastStatusLineMs_) < debounceMs) return false;
  lastStatusLineText_ = text;
  lastStatusLineMs_ = nowMs;
  return true;
}

void AppWindow::recoverControlStream(const QString& reason, const QByteArray& sample) {
  QString message = QStringLiteral("[control] %1，已清空控制缓冲并准备重连").arg(reason);
  if (!sample.isEmpty()) {
    const QByteArray preview = sample.left(64).toHex(' ').toUpper();
    message += QStringLiteral(" | HEX=%1").arg(QString::fromLatin1(preview));
  }
  appendLog(message);

  rx_.clear();
  processingSocketMessages_ = false;
  socketMessagePumpScheduled_ = false;
  if (!sock_) return;

  QTimer::singleShot(0, this, [this]() {
    if (!sock_) return;
    sock_->abort();
    doConnect();
  });
}

void AppWindow::enqueueAutoBatteryRequest(const QString& ip, bool force){
  if ((!autoBatteryAfterUuid_ && !force) || ip.isEmpty() || autoBatteryRequestedIps_.contains(ip) ||
      autoBatteryQueuedIps_.contains(ip)) return;
  constexpr int kMaxQueuedBatteryRequests = 512;
  if (autoBatteryRequestQueue_.size() >= kMaxQueuedBatteryRequests) {
    const QString dropped = autoBatteryRequestQueue_.dequeue();
    autoBatteryQueuedIps_.remove(dropped);
    autoBatteryForcedIps_.remove(dropped);
    appendLog(QStringLiteral("[BAT] 自动查询队列已满，暂缓设备 %1").arg(dropped));
  }
  if (force) autoBatteryForcedIps_.insert(ip);
  autoBatteryQueuedIps_.insert(ip);
  autoBatteryRequestQueue_.enqueue(ip);
  if (autoBatteryRequestTimer_ && !autoBatteryRequestTimer_->isActive()) autoBatteryRequestTimer_->start();
}

void AppWindow::sendJson(const QJsonObject& original){
  QJsonObject o=original;
  const auto action=o["action"].toString();
  if(!projectRoot_.isEmpty() && !projectReady_ && action!="set_project_scope" && action!="hello" && action!="list_devices" && action!="status_snapshot" && action!="set_options")return;
  if (!projectId_.isEmpty() && (action == "ota_start" || action == "ota_sd_flash")) {
    auto params = o["params"].toObject();
    const auto ip = params["ip"].toString();
    params["target_identity"] = action == "ota_start" ? uploadIdentities_.value(ip) : tunnelKeyForIp(ip);
    o["params"] = params;
  }
  if(!projectEpoch_.isEmpty())o["scope_epoch"]=projectEpoch_;
  if (!sock_) return;
  const QString debounceKey = requestDebounceKey(o);
  if (!debounceKey.isEmpty()) {
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 lastMs = recentRequestMsByKey_.value(debounceKey, 0);
    if (lastMs > 0 && (nowMs - lastMs) < 700) return;
    recentRequestMsByKey_.insert(debounceKey, nowMs);
    if (recentRequestMsByKey_.size() > 512) {
      for (auto it = recentRequestMsByKey_.begin(); it != recentRequestMsByKey_.end(); ) {
        if (nowMs - it.value() > 5000) it = recentRequestMsByKey_.erase(it);
        else ++it;
      }
    }
  }
  if (cloud_gateway_mode_) {
    if (!cloud_gateway_logged_in_) {
      appendLog(QStringLiteral("[cloud] request skipped before login: %1").arg(o.value(QStringLiteral("action")).toString()));
      return;
    }
    QJsonObject wrapped;
    wrapped.insert(QStringLiteral("type"), QStringLiteral("backend_request"));
    wrapped.insert(QStringLiteral("boardId"), cloud_gateway_board_id_);
    wrapped.insert(QStringLiteral("clientId"), cloud_gateway_client_id_);
    wrapped.insert(QStringLiteral("id"), o.value(QStringLiteral("id")).toString(QStringLiteral("ui-cloud-request")));
    wrapped.insert(QStringLiteral("payload"), o);
    writeSocketFrame(QStringLiteral("ui_to_cloud_gateway"), packFrame(wrapped));
    return;
  }
  writeSocketFrame(QStringLiteral("ui_to_backend"), packFrame(o));
}

void AppWindow::sendCloudGatewayEnvelope(const QJsonObject& envelope){
  if (!cloud_gateway_mode_) {
    QMessageBox::information(this, QStringLiteral("服务器功能"), QStringLiteral("请先切换到云端 gateway 模式。"));
    return;
  }
  if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState || !cloud_gateway_logged_in_) {
    QMessageBox::warning(this, QStringLiteral("服务器功能"), QStringLiteral("云端 gateway 尚未连接或登录。"));
    return;
  }
  writeSocketFrame(QStringLiteral("ui_to_cloud_gateway"), packFrame(envelope));
}

void AppWindow::sendCloudDeliveryAck(const QJsonObject& envelope, const QString& defaultHop){
  if (!cloud_gateway_mode_ || !cloud_gateway_logged_in_ || !sock_ ||
      sock_->state() != QAbstractSocket::ConnectedState) return;
  const QString deliveryId = envelope.value(QStringLiteral("deliveryId")).toString().trimmed();
  if (deliveryId.isEmpty()) return;
  QJsonObject ack;
  ack.insert(QStringLiteral("type"), QStringLiteral("delivery_ack"));
  ack.insert(QStringLiteral("deliveryId"), deliveryId);
  ack.insert(QStringLiteral("hop"), defaultHop);
  ack.insert(QStringLiteral("status"), QStringLiteral("OK"));
  ack.insert(QStringLiteral("clientId"), cloud_gateway_client_id_);
  ack.insert(QStringLiteral("timestampMs"), QDateTime::currentMSecsSinceEpoch());
  writeSocketFrame(QStringLiteral("ui_to_cloud_gateway"), packFrame(ack));
  sock_->flush();
}

void AppWindow::sendLocalBackendDeliveryAck(const QJsonObject& payload){
  if (cloud_gateway_mode_ || !sock_ || sock_->state() != QAbstractSocket::ConnectedState ||
      !payload.value(QStringLiteral("requires_ack")).toBool(false)) return;
  const QString deliveryId = payload.value(QStringLiteral("delivery_id")).toString().trimmed();
  if (deliveryId.isEmpty()) return;
  QJsonObject request;
  request.insert(QStringLiteral("kind"), QStringLiteral("request"));
  request.insert(QStringLiteral("id"), QStringLiteral("ui-delivery-ack-%1").arg(deliveryId));
  request.insert(QStringLiteral("action"), QStringLiteral("delivery_ack"));
  request.insert(QStringLiteral("params"), QJsonObject{
    {QStringLiteral("delivery_id"), deliveryId},
    {QStringLiteral("hop"), QStringLiteral("backend_to_local_ui")},
    {QStringLiteral("status"), QStringLiteral("OK")}
  });
  writeSocketFrame(QStringLiteral("ui_to_backend"), packFrame(request));
  sock_->flush();
}

void AppWindow::requestCloudBoardList(){
  if (!cloud_gateway_mode_ || !cloud_gateway_logged_in_) return;
  QJsonObject req;
  req.insert(QStringLiteral("type"), QStringLiteral("list_boards"));
  sendCloudGatewayEnvelope(req);
}

void AppWindow::requestCloudStatusReport(bool quiet){
  if (!cloud_gateway_mode_ || !cloud_gateway_logged_in_) return;
  QJsonObject req;
  req.insert(QStringLiteral("type"), QStringLiteral("get_status_report"));
  req.insert(QStringLiteral("boardId"), cloud_gateway_board_id_);
  sendCloudGatewayEnvelope(req);
  if (!quiet) appendLog(QStringLiteral("[cloud] 已请求开发板状态快照：%1").arg(cloud_gateway_board_id_));
}

void AppWindow::handleCloudStatusReportSnapshot(const QJsonObject& envelope){
  const QString boardId = envelope.value(QStringLiteral("boardId")).toString(cloud_gateway_board_id_);
  const bool boardOnline = envelope.value(QStringLiteral("boardOnline")).toBool(false);
  const bool hasReport = envelope.value(QStringLiteral("hasReport")).toBool(false);
  const bool refreshRequested = envelope.value(QStringLiteral("refreshRequested")).toBool(false);
  QString summary = QStringLiteral("[cloud] 状态快照 board=%1 online=%2 cached=%3 refresh=%4")
    .arg(boardId.isEmpty() ? QStringLiteral("<all>") : boardId)
    .arg(boardOnline ? QStringLiteral("yes") : QStringLiteral("no"))
    .arg(hasReport ? QStringLiteral("yes") : QStringLiteral("no"))
    .arg(refreshRequested ? QStringLiteral("requested") : QStringLiteral("no"));

  const QJsonObject report = envelope.value(QStringLiteral("report")).toObject();
  if (!report.isEmpty()) {
    const qint64 ts = static_cast<qint64>(report.value(QStringLiteral("timestampMs")).toDouble());
    const QJsonObject detail = report.value(QStringLiteral("detail")).toObject();
    const bool proxyConnected = detail.value(QStringLiteral("backendProxyConnected")).toBool(false);
    const QString mode = detail.value(QStringLiteral("backendStatusMode")).toString();
    if (ts > 0) summary += QStringLiteral(" ts=%1").arg(QDateTime::fromMSecsSinceEpoch(ts).toString(QStringLiteral("HH:mm:ss")));
    if (proxyConnected) summary += QStringLiteral(" backendProxy=connected");
    if (!mode.isEmpty()) summary += QStringLiteral(" mode=%1").arg(mode);
  }
  appendLog(summary);
}

void AppWindow::updateCloudBoardList(const QJsonArray& boards, bool allowAutoSelect){
  cloud_gateway_boards_ = boards;
  if (boards.isEmpty()) return;

  bool currentExists = false;
  QString firstOnline;
  QString firstAny;
  for (const QJsonValue& value : boards) {
    const QJsonObject board = value.toObject();
    const QString boardId = board.value(QStringLiteral("boardId")).toString().trimmed();
    if (boardId.isEmpty()) continue;
    if (firstAny.isEmpty()) firstAny = boardId;
    if (board.value(QStringLiteral("online")).toBool(false) && firstOnline.isEmpty()) firstOnline = boardId;
    if (boardId == cloud_gateway_board_id_) currentExists = true;
  }

  if (!allowAutoSelect || currentExists) return;
  const QString fallback = firstOnline.isEmpty() ? firstAny : firstOnline;
  if (!fallback.isEmpty()) {
    selectCloudBoard(fallback, false);
    appendLog(QStringLiteral("[cloud] 当前保存的 boardId 不在列表中，已自动切换到 %1").arg(fallback));
  }
}

bool AppWindow::selectCloudBoard(const QString& boardId, bool notify){
  const QString normalized = boardId.trimmed();
  if (normalized.isEmpty()) return false;
  if (normalized == cloud_gateway_board_id_) return true;
  const bool wasCloudLoggedIn = cloud_gateway_mode_ && cloud_gateway_logged_in_;
  resetConnectionRuntimeState(QStringLiteral("切换云端开发板"));
  cloud_gateway_logged_in_ = wasCloudLoggedIn;
  cloud_gateway_board_id_ = normalized;
  QSettings settings(QStringLiteral("dss"), QStringLiteral("uwb_station_lite"));
  settings.setValue(QStringLiteral("cloud/boardId"), cloud_gateway_board_id_);
  settings.sync();
  recentRequestMsByKey_.clear();
  if (notify) {
    appendLog(QStringLiteral("[cloud] 已切换当前开发板：%1").arg(cloud_gateway_board_id_));
  }
  if (cloud_gateway_mode_ && cloud_gateway_logged_in_) {
    sendHello();
    requestList();
    sendUwbConfigToCloud(true);
  }
  return true;
}

QJsonObject AppWindow::currentCloudBoardObject(const QJsonArray& boards) const{
  QJsonObject firstOnline;
  QJsonObject firstAny;
  for (const QJsonValue& value : boards) {
    const QJsonObject board = value.toObject();
    if (board.isEmpty()) continue;
    if (firstAny.isEmpty()) firstAny = board;
    if (board.value(QStringLiteral("online")).toBool(false) && firstOnline.isEmpty()) firstOnline = board;
    if (board.value(QStringLiteral("boardId")).toString() == cloud_gateway_board_id_) return board;
  }
  return firstOnline.isEmpty() ? firstAny : firstOnline;
}

void AppWindow::sendHello(){ QJsonObject o; o["kind"]="request"; o["id"]="ui-hello"; o["action"]="hello"; sendJson(o);}    
void AppWindow::requestList(){ QJsonObject o; o["kind"]="request"; o["id"]="ui-list"; o["action"]="list_devices"; sendJson(o);}    

void AppWindow::onUdpBrod(){
  // UDP TCPCONNECT makes the sensor establish a fresh TCP session. Ensure
  // that this reconnect follows the same UUID -> NTP -> battery sequence,
  // even when the UI was started without the Launcher auto settings.
  udpReconnectFollowUpActive_ = true;
  const quint64 followUpGeneration = ++udpReconnectFollowUpGeneration_;
  QTimer::singleShot(30000, this, [this, followUpGeneration]() {
    if (followUpGeneration == udpReconnectFollowUpGeneration_) {
      udpReconnectFollowUpActive_ = false;
    }
  });

  QJsonObject options;
  options.insert(QStringLiteral("auto_uuid"), true);
  options.insert(QStringLiteral("auto_ntp"), true);
  options.insert(QStringLiteral("ntp_delay_ms"), 300);
  QJsonObject optionsRequest;
  optionsRequest.insert(QStringLiteral("kind"), QStringLiteral("request"));
  optionsRequest.insert(QStringLiteral("id"), QStringLiteral("ui-udp-reconnect-options"));
  optionsRequest.insert(QStringLiteral("action"), QStringLiteral("set_options"));
  optionsRequest.insert(QStringLiteral("params"), options);
  sendJson(optionsRequest);

  QJsonObject o; o["kind"]="request"; o["id"]="ui-udp-brod"; o["action"]="udp_brod";
  sendJson(o);
  appendLog(QStringLiteral("已请求后端执行 UDP 广播 TCPCONNECT (12345，严格10字节)，回连后自动查询 UUID/NTP/电压"));
}

void AppWindow::onServerStatusClicked(){
  QJsonObject req;
  req.insert(QStringLiteral("type"), QStringLiteral("server_status"));
  sendCloudGatewayEnvelope(req);
}

void AppWindow::onServerManageClicked(){
  onServerStatusClicked();
}

void AppWindow::sendServiceAction(const QString& target, const QString& action){
  const QString normalizedTarget = target.trimmed().toLower();
  const QString normalizedAction = action.trimmed().toLower();
  if (normalizedTarget != QStringLiteral("gateway") && cloud_gateway_board_id_.trimmed().isEmpty()) {
    QMessageBox::warning(this, QStringLiteral("服务控制"), QStringLiteral("缺少 boardId，无法控制开发板上的服务。"));
    return;
  }
  if (normalizedAction == QStringLiteral("stop") || normalizedAction == QStringLiteral("restart") || normalizedAction == QStringLiteral("start")) {
    const QString text = QStringLiteral("确认要对 %1 执行 %2 吗？\n\n该操作可能导致连接短暂中断。")
      .arg(normalizedTarget, normalizedAction);
    if (QMessageBox::question(this, QStringLiteral("确认服务控制"), text, QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
      return;
    }
  }

  QJsonObject req;
  req.insert(QStringLiteral("type"), QStringLiteral("service_action"));
  req.insert(QStringLiteral("id"), QStringLiteral("ui-svc-%1").arg(QDateTime::currentMSecsSinceEpoch()));
  req.insert(QStringLiteral("target"), normalizedTarget);
  req.insert(QStringLiteral("action"), normalizedAction);
  if (normalizedTarget != QStringLiteral("gateway")) {
    req.insert(QStringLiteral("boardId"), cloud_gateway_board_id_);
  }
  appendLog(QStringLiteral("[cloud] 请求服务控制：%1 %2").arg(normalizedTarget, normalizedAction));
  sendCloudGatewayEnvelope(req);
}

void AppWindow::showServiceActionResult(const QJsonObject& envelope){
  const bool ok = envelope.value(QStringLiteral("ok")).toBool(false);
  const QString target = envelope.value(QStringLiteral("target")).toString();
  const QString action = envelope.value(QStringLiteral("action")).toString();
  const QString service = envelope.value(QStringLiteral("service")).toString();
  const QString message = envelope.value(QStringLiteral("message")).toString();
  const QString stdoutText = envelope.value(QStringLiteral("stdout")).toString().trimmed();
  const QString stderrText = envelope.value(QStringLiteral("stderr")).toString().trimmed();

  auto targetLabel = [](const QString& value) {
    if (value == QStringLiteral("gateway")) return QStringLiteral("服务器 Gateway");
    if (value == QStringLiteral("headless")) return QStringLiteral("开发板 Headless");
    if (value == QStringLiteral("backend")) return QStringLiteral("开发板 Backend");
    return value.isEmpty() ? QStringLiteral("-") : value;
  };
  auto actionLabel = [](const QString& value) {
    if (value == QStringLiteral("status")) return QStringLiteral("查看状态");
    if (value == QStringLiteral("start")) return QStringLiteral("启动服务");
    if (value == QStringLiteral("stop")) return QStringLiteral("停止服务");
    if (value == QStringLiteral("restart")) return QStringLiteral("重启服务");
    return value.isEmpty() ? QStringLiteral("-") : value;
  };
  auto captureLine = [](const QString& text, const QString& prefix) {
    const QStringList lines = text.split('\n');
    for (QString line : lines) {
      line = line.trimmed();
      if (line.startsWith(prefix)) return line;
    }
    return QString();
  };
  auto captureRegex = [](const QString& text, const QString& pattern, int group = 1) {
    const QRegularExpression re(pattern);
    const auto match = re.match(text);
    return match.hasMatch() ? match.captured(group).trimmed() : QString();
  };
  const QString activeLine = captureLine(stdoutText, QStringLiteral("Active:"));
  const QString loadedLine = captureLine(stdoutText, QStringLiteral("Loaded:"));
  const QString pid = captureRegex(stdoutText, QStringLiteral("Main PID:\\s*(\\d+)"));
  const QString processName = captureRegex(stdoutText, QStringLiteral("Main PID:\\s*\\d+\\s*\\(([^\\)]+)\\)"));
  const QString tasks = captureRegex(stdoutText, QStringLiteral("Tasks:\\s*([^\\n]+)"));
  const QString memory = captureRegex(stdoutText, QStringLiteral("Memory:\\s*([^\\n]+)"));
  const QString cpu = captureRegex(stdoutText, QStringLiteral("CPU:\\s*([^\\n]+)"));
  const QString startedSince = captureRegex(activeLine, QStringLiteral("since\\s+(.+)$"));

  QString runState = ok ? QStringLiteral("命令已执行") : QStringLiteral("执行失败");
  QString runHint = ok ? QStringLiteral("gateway 已受理本次操作。") : QStringLiteral("远端返回失败，请查看工程详情。");
  QString stateColor = ok ? QStringLiteral("#0E804E") : QStringLiteral("#B42318");
  QString stateBg = ok ? QStringLiteral("#EAFBF2") : QStringLiteral("#FFF1F0");
  QString stateBorder = ok ? QStringLiteral("#7DE2AE") : QStringLiteral("#FDA29B");
  if (!activeLine.isEmpty()) {
    if (activeLine.contains(QStringLiteral("active (running)"))) {
      runState = QStringLiteral("正在运行");
      runHint = QStringLiteral("服务进程已启动，正在正常运行。");
      stateColor = QStringLiteral("#0E804E");
      stateBg = QStringLiteral("#EAFBF2");
      stateBorder = QStringLiteral("#7DE2AE");
    } else if (activeLine.contains(QStringLiteral("inactive")) || activeLine.contains(QStringLiteral("dead"))) {
      runState = QStringLiteral("已停止");
      runHint = QStringLiteral("服务当前没有运行。");
      stateColor = QStringLiteral("#A15C00");
      stateBg = QStringLiteral("#FFF8E6");
      stateBorder = QStringLiteral("#FFD36A");
    } else if (activeLine.contains(QStringLiteral("failed"))) {
      runState = QStringLiteral("异常/启动失败");
      runHint = QStringLiteral("systemd 标记服务失败，需要查看最近日志。");
      stateColor = QStringLiteral("#B42318");
      stateBg = QStringLiteral("#FFF1F0");
      stateBorder = QStringLiteral("#FDA29B");
    } else if (activeLine.contains(QStringLiteral("activating"))) {
      runState = QStringLiteral("启动中");
      runHint = QStringLiteral("服务正在启动，请稍后刷新状态。");
      stateColor = QStringLiteral("#175CD3");
      stateBg = QStringLiteral("#EFF8FF");
      stateBorder = QStringLiteral("#84CAFF");
    }
  }
  const QString bootState = loadedLine.contains(QStringLiteral("enabled"))
    ? QStringLiteral("开机自启已启用")
    : (loadedLine.contains(QStringLiteral("disabled")) ? QStringLiteral("开机自启未启用") : QStringLiteral("-"));

  QStringList recentLines;
  for (QString line : stdoutText.split('\n')) {
    line = line.trimmed();
    if (line.startsWith(QStringLiteral("Jul ")) || line.contains(QStringLiteral(" error:"), Qt::CaseInsensitive)
        || line.contains(QStringLiteral("failed"), Qt::CaseInsensitive)
        || line.contains(QStringLiteral("refused"), Qt::CaseInsensitive)
        || line.contains(QStringLiteral("listening"), Qt::CaseInsensitive)
        || line.contains(QStringLiteral("ready"), Qt::CaseInsensitive)
        || line.contains(QStringLiteral("Started "))) {
      recentLines << line;
    }
  }
  while (recentLines.size() > 5) recentLines.removeFirst();
  if (!stderrText.isEmpty()) recentLines << QStringLiteral("错误输出：%1").arg(stderrText.left(260));
  if (recentLines.isEmpty()) recentLines << (message.isEmpty() ? QStringLiteral("暂无额外提示。") : message);

  appendLog(QStringLiteral("[cloud] 服务控制结果：%1 %2 %3").arg(target, action, ok ? QStringLiteral("ok") : QStringLiteral("failed")));
  QDialog dlg(this);
  dlg.setWindowTitle(QStringLiteral("服务控制结果"));
  dlg.resize(820, 560);
  auto* layout = new QVBoxLayout(&dlg);
  layout->setContentsMargins(22, 20, 22, 18);
  layout->setSpacing(14);
  dlg.setStyleSheet(QStringLiteral(
    "QDialog{background:#F3F8FC;color:#08233F;}"
    "QLabel#title{font-size:24px;font-weight:800;color:#007A3D;}"
    "QLabel#subtitle{font-size:13px;font-weight:700;color:#526A82;}"
    "QFrame#summary{background:%1;border:1px solid %2;border-radius:10px;}"
    "QLabel#state{font-size:26px;font-weight:900;color:%3;}"
    "QLabel#hint{font-size:14px;font-weight:700;color:#526A82;}"
    "QLabel.metricName{font-size:13px;font-weight:700;color:#526A82;}"
    "QLabel.metricValue{font-size:18px;font-weight:800;color:#08233F;}"
    "QFrame.card{background:#FFFFFF;border:1px solid #C8D8EA;border-radius:10px;}"
    "QPlainTextEdit{background:#FFFFFF;border:1px solid #C8D8EA;border-radius:8px;color:#08233F;padding:8px;}"
    "QPushButton{min-width:96px;min-height:42px;border:1px solid #B9D0E8;border-radius:8px;background:#FFFFFF;font-weight:800;color:#08233F;}"
    "QPushButton:hover{background:#EAF4FF;}").arg(stateBg, stateBorder, stateColor));

  auto* title = new QLabel(QStringLiteral("服务状态结果"), &dlg);
  title->setObjectName(QStringLiteral("title"));
  layout->addWidget(title);

  auto* summary = new QFrame(&dlg);
  summary->setObjectName(QStringLiteral("summary"));
  auto* summaryLayout = new QGridLayout(summary);
  summaryLayout->setContentsMargins(18, 16, 18, 16);
  summaryLayout->setHorizontalSpacing(18);
  auto* state = new QLabel(runState, summary);
  state->setObjectName(QStringLiteral("state"));
  auto* hint = new QLabel(runHint, summary);
  hint->setObjectName(QStringLiteral("hint"));
  hint->setWordWrap(true);
  auto* scope = new QLabel(QStringLiteral("%1 · %2 · %3").arg(targetLabel(target), actionLabel(action), service.isEmpty() ? QStringLiteral("未返回服务名") : service), summary);
  scope->setObjectName(QStringLiteral("subtitle"));
  summaryLayout->addWidget(state, 0, 0);
  summaryLayout->addWidget(scope, 0, 1, Qt::AlignRight | Qt::AlignVCenter);
  summaryLayout->addWidget(hint, 1, 0, 1, 2);
  layout->addWidget(summary);

  auto makeMetric = [](const QString& name, const QString& value, QWidget* parent) {
    auto* card = new QFrame(parent);
    card->setProperty("class", "card");
    auto* box = new QVBoxLayout(card);
    box->setContentsMargins(14, 12, 14, 12);
    auto* n = new QLabel(name, card);
    n->setProperty("class", "metricName");
    auto* v = new QLabel(value.trimmed().isEmpty() ? QStringLiteral("-") : value.trimmed(), card);
    v->setProperty("class", "metricValue");
    v->setWordWrap(true);
    box->addWidget(n);
    box->addWidget(v);
    return card;
  };
  auto* metrics = new QGridLayout();
  metrics->setHorizontalSpacing(10);
  metrics->setVerticalSpacing(10);
  metrics->addWidget(makeMetric(QStringLiteral("运行进程"), pid.isEmpty() ? QStringLiteral("-") : QStringLiteral("%1 (%2)").arg(pid, processName.isEmpty() ? QStringLiteral("process") : processName), &dlg), 0, 0);
  metrics->addWidget(makeMetric(QStringLiteral("启动时间"), startedSince.isEmpty() ? QStringLiteral("-") : startedSince, &dlg), 0, 1);
  metrics->addWidget(makeMetric(QStringLiteral("开机自启"), bootState, &dlg), 0, 2);
  metrics->addWidget(makeMetric(QStringLiteral("内存占用"), memory, &dlg), 1, 0);
  metrics->addWidget(makeMetric(QStringLiteral("任务线程"), tasks, &dlg), 1, 1);
  metrics->addWidget(makeMetric(QStringLiteral("CPU 时间"), cpu, &dlg), 1, 2);
  layout->addLayout(metrics);

  auto* recentTitle = new QLabel(QStringLiteral("最近提示"), &dlg);
  recentTitle->setObjectName(QStringLiteral("subtitle"));
  layout->addWidget(recentTitle);
  auto* recent = new QPlainTextEdit(&dlg);
  recent->setReadOnly(true);
  recent->setMaximumHeight(130);
  recent->setPlainText(recentLines.join('\n'));
  layout->addWidget(recent);

  auto* rawTitle = new QLabel(QStringLiteral("工程详情"), &dlg);
  rawTitle->setObjectName(QStringLiteral("subtitle"));
  layout->addWidget(rawTitle);
  auto* edit = new QPlainTextEdit(&dlg);
  edit->setReadOnly(true);
  edit->setPlainText(QStringLiteral("stdout\n%1\n\nstderr\n%2").arg(stdoutText.isEmpty() ? QStringLiteral("-") : stdoutText,
                                                                  stderrText.isEmpty() ? QStringLiteral("-") : stderrText));
  edit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
  layout->addWidget(edit, 1);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dlg);
  if (auto* closeButton = buttons->button(QDialogButtonBox::Close)) closeButton->setText(QStringLiteral("关闭"));
  connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  layout->addWidget(buttons);
  dlg.exec();
}

void AppWindow::onServerLogsClicked(){
  QJsonObject req;
  req.insert(QStringLiteral("type"), QStringLiteral("tail_gateway_log"));
  req.insert(QStringLiteral("logKind"), QStringLiteral("runtime"));
  req.insert(QStringLiteral("maxBytes"), 512.0 * 1024.0);
  req.insert(QStringLiteral("maxLines"), 800);
  sendCloudGatewayEnvelope(req);
}

void AppWindow::onDownloadServerDataClicked(){
  QJsonObject req;
  req.insert(QStringLiteral("type"), QStringLiteral("list_sensor_data"));
  sendCloudGatewayEnvelope(req);
}

void AppWindow::showServerStatusDialog(const QJsonObject& envelope){
  auto makeKeyValueTable = [](const QStringList& headers, const QVector<QStringList>& rows, QWidget* parent) {
    auto* table = new QTableWidget(parent);
    table->setColumnCount(headers.size());
    table->setRowCount(rows.size());
    table->setHorizontalHeaderLabels(headers);
    table->verticalHeader()->setVisible(false);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setAlternatingRowColors(true);
    table->horizontalHeader()->setStretchLastSection(true);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->setWordWrap(false);
    table->setSortingEnabled(true);
    table->setStyleSheet(QStringLiteral(
      "QTableWidget{border:1px solid #C8D8EA;border-radius:8px;background:#FFFFFF;color:#0B2540;gridline-color:#E1EAF4;alternate-background-color:#F7FAFD;}"
      "QHeaderView::section{background:#EAF2FB;color:#23496B;border:0;border-bottom:1px solid #C8D8EA;padding:8px;font-weight:700;}"
      "QTableWidget::item{padding:7px;}"
      "QTableWidget::item:selected{background:#DDEEFF;color:#0B2540;}"));
    table->setSortingEnabled(false);
    for (int row = 0; row < rows.size(); ++row) {
      for (int col = 0; col < rows[row].size() && col < headers.size(); ++col) {
        auto* item = new QTableWidgetItem(rows[row][col]);
        item->setToolTip(rows[row][col]);
        item->setTextAlignment(col == 0 ? Qt::AlignVCenter | Qt::AlignLeft : Qt::AlignCenter);
        const QString normalized = rows[row][col].trimmed();
        if (normalized == QStringLiteral("在线") || normalized == QStringLiteral("正常")) {
          item->setForeground(QColor(14, 128, 78));
          QFont font = item->font();
          font.setBold(true);
          item->setFont(font);
        } else if (normalized == QStringLiteral("离线") || normalized == QStringLiteral("异常")) {
          item->setForeground(QColor(190, 62, 54));
          QFont font = item->font();
          font.setBold(true);
          item->setFont(font);
        } else if (normalized == QStringLiteral("无注册开发板") ||
                   normalized == QStringLiteral("无在线控制端") ||
                   normalized == QStringLiteral("尚未收到 status_report")) {
          item->setForeground(QColor(93, 107, 122));
        }
        table->setItem(row, col, item);
      }
    }
    table->setSortingEnabled(true);
    table->resizeRowsToContents();
    return table;
  };

  auto makeMetric = [](const QString& title, const QString& value, const QString& note, const QString& state, QWidget* parent) {
    auto* box = new QFrame(parent);
    box->setFrameShape(QFrame::StyledPanel);
    QString border = QStringLiteral("#C8D8EA");
    QString bg = QStringLiteral("#FFFFFF");
    QString accent = QStringLiteral("#23496B");
    if (state == QStringLiteral("ok")) {
      border = QStringLiteral("#5EE596");
      bg = QStringLiteral("#ECFFF4");
      accent = QStringLiteral("#087A47");
    } else if (state == QStringLiteral("warn")) {
      border = QStringLiteral("#E5C766");
      bg = QStringLiteral("#FFF9E8");
      accent = QStringLiteral("#B77900");
    } else if (state == QStringLiteral("bad")) {
      border = QStringLiteral("#E9A39B");
      bg = QStringLiteral("#FFF2F0");
      accent = QStringLiteral("#B83D35");
    }
    box->setStyleSheet(QStringLiteral("QFrame{background:%1;border:1px solid %2;border-radius:12px;} QLabel{border:0;background:transparent;}").arg(bg, border));
    auto* v = new QVBoxLayout(box);
    v->setContentsMargins(12, 10, 12, 10);
    v->setSpacing(4);
    auto* t = new QLabel(title, box);
    t->setStyleSheet(QStringLiteral("color:#5D6B7A;"));
    auto* val = new QLabel(value, box);
    QFont vf = val->font();
    vf.setPointSize(vf.pointSize() + 6);
    vf.setBold(true);
    val->setFont(vf);
    val->setStyleSheet(QStringLiteral("color:%1;").arg(accent));
    auto* n = new QLabel(note, box);
    n->setStyleSheet(QStringLiteral("color:#5D6B7A;"));
    n->setWordWrap(true);
    v->addWidget(t);
    v->addWidget(val);
    v->addWidget(n);
    return box;
  };

  auto msToText = [](const QJsonValue& value) {
    const qint64 ms = static_cast<qint64>(value.toDouble());
    if (ms <= 0) return QStringLiteral("-");
    return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
  };

  auto formatBytes = [](qint64 bytes) {
    if (bytes >= 1024LL * 1024LL * 1024LL) {
      return QStringLiteral("%1 GB").arg(QString::number(static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0), 'f', 1));
    }
    if (bytes >= 1024LL * 1024LL) {
      return QStringLiteral("%1 MB").arg(QString::number(static_cast<double>(bytes) / (1024.0 * 1024.0), 'f', 1));
    }
    if (bytes >= 1024LL) {
      return QStringLiteral("%1 KB").arg(QString::number(static_cast<double>(bytes) / 1024.0, 'f', 1));
    }
    return QStringLiteral("%1 B").arg(bytes);
  };

  const QJsonObject gateway = envelope.value(QStringLiteral("gateway")).toObject();
  const QJsonObject webServer = envelope.value(QStringLiteral("webServer")).toObject();
  const QJsonObject sensorData = envelope.value(QStringLiteral("sensorData")).toObject();
  const QJsonArray boards = envelope.value(QStringLiteral("boards")).toArray();
  const QJsonArray controls = envelope.value(QStringLiteral("controls")).toArray();
  const QJsonArray webServerClients = webServer.value(QStringLiteral("clients")).toArray();
  const QJsonArray reports = envelope.value(QStringLiteral("headlessBackendReports")).toArray();
  updateCloudBoardList(boards, true);

  int onlineBoards = 0;
  for (const QJsonValue& value : boards) {
    if (value.toObject().value(QStringLiteral("online")).toBool()) ++onlineBoards;
  }
  int abnormalReports = 0;
  for (const QJsonValue& value : reports) {
    if (!value.toObject().value(QStringLiteral("ok")).toBool(true)) ++abnormalReports;
  }
  int totalDeviceCount = cachedDeviceStatsRows_.size();
  int onlineDeviceCount = 0;
  int registeredUuidCount = 0;
  qint64 packetCount = 0;
  qint64 rxBytes = 0;
  for (auto it = cachedDeviceStatsRows_.cbegin(); it != cachedDeviceStatsRows_.cend(); ++it) {
    if (it->connected) ++onlineDeviceCount;
    if (!it->uuid6.isEmpty()) ++registeredUuidCount;
    packetCount += it->datPackets;
    rxBytes += it->rxBytes;
  }
  const bool hasGatewayAddress = !gateway.value(QStringLiteral("bindHost")).toString().isEmpty();
  const QString healthState = (!hasGatewayAddress || abnormalReports > 0) ? QStringLiteral("bad")
    : (onlineBoards == 0 ? QStringLiteral("warn") : QStringLiteral("ok"));
  const QString healthText = healthState == QStringLiteral("ok") ? QStringLiteral("运行正常")
    : (healthState == QStringLiteral("warn") ? QStringLiteral("等待设备上线") : QStringLiteral("需要检查"));
  const bool webServerOnline = webServer.value(QStringLiteral("online")).toBool(false);
  const QString webServerText = webServerOnline ? QStringLiteral("在线") : QStringLiteral("离线");

  QDialog dlg(this);
  dlg.setWindowTitle(QStringLiteral("服务器运维控制台 - 当前开发板 %1").arg(cloud_gateway_board_id_.isEmpty() ? QStringLiteral("-") : cloud_gateway_board_id_));
  QSize dialogSize(980, 680);
  if (QScreen* screen = qApp ? qApp->primaryScreen() : nullptr) {
    const QSize available = screen->availableGeometry().size();
    dialogSize.setWidth(std::min(dialogSize.width(), static_cast<int>(available.width() * 0.88)));
    dialogSize.setHeight(std::min(dialogSize.height(), static_cast<int>(available.height() * 0.88)));
  }
  dlg.resize(dialogSize);
  dlg.setStyleSheet(QStringLiteral(
    "QDialog{background:#F3F7FB;color:#0B2540;}"
    "QLabel{color:#0B2540;background:transparent;}"
    "QTabWidget::pane{border:1px solid #C8D8EA;border-radius:10px;background:#FFFFFF;top:-1px;}"
    "QTabBar::tab{background:#F7FAFD;color:#5D6B7A;border:1px solid #C8D8EA;border-bottom:0;padding:9px 18px;margin-right:4px;border-top-left-radius:8px;border-top-right-radius:8px;font-weight:700;}"
    "QTabBar::tab:selected{color:#006837;background:#FFFFFF;border-color:#5EE596;}"
    "QTabBar::tab:hover{color:#0B2540;background:#FFFFFF;}"
    "QPushButton{background:#FFFFFF;color:#0B2540;border:1px solid #C8D8EA;border-radius:8px;padding:8px 18px;font-weight:700;}"
    "QPushButton:hover{border-color:#5EE596;color:#006837;background:#F6FFF9;}"
    "QPushButton:pressed{background:#EAF2FB;}"
    "QPushButton[role=\"danger\"]{background:#FFF2F0;color:#A93832;border-color:#E9A39B;}"
    "QPushButton[role=\"danger\"]:hover{background:#FFE8E5;color:#8F2F2B;border-color:#D96A62;}"
    "QFrame#ops_panel{background:#FFFFFF;border:1px solid #C8D8EA;border-radius:10px;}"
    "QLabel#ops_title{color:#006837;font-size:15px;font-weight:800;}"
    "QLabel#ops_hint{color:#5D6B7A;}"
    "QTabWidget#service_tabs::pane{border:1px solid #C8D8EA;border-radius:10px;background:#FFFFFF;top:-1px;}"
    "QTabWidget#service_tabs QTabBar::tab{background:#F7FAFD;color:#51677F;border:1px solid #C8D8EA;border-bottom:0;padding:8px 24px;margin-right:4px;border-top-left-radius:8px;border-top-right-radius:8px;font-weight:800;}"
    "QTabWidget#service_tabs QTabBar::tab:selected{color:#006837;background:#FFFFFF;border-color:#5EE596;}"
    "QFrame#service_page{background:#FFFFFF;border:0;}"
    "QFrame#service_info{background:#F6FAFE;border:1px solid #D8E5F2;border-radius:12px;}"
    "QLabel#service_name{color:#0B2540;font-size:17px;font-weight:900;}"
    "QLabel#service_desc{color:#51677F;font-weight:700;}"
    "QLabel#service_field{color:#51677F;font-weight:800;}"
    "QLabel#service_value{color:#0B2540;font-weight:900;}"
    "QPushButton#service_button{background:#FFFFFF;color:#0B2540;border:1px solid #C8D8EA;border-radius:10px;padding:10px 16px;font-weight:900;text-align:left;}"
    "QPushButton#service_button:hover{border-color:#5EE596;color:#006837;background:#F6FFF9;}"
    "QPushButton#service_button[role=\"danger\"]{background:#FFF2F0;color:#A93832;border-color:#E9A39B;}"
    "QPushButton#service_button[role=\"danger\"]:hover{background:#FFE8E5;color:#8F2F2B;border-color:#D96A62;}"));
  auto* layout = new QVBoxLayout(&dlg);
  layout->setContentsMargins(16, 16, 16, 16);
  layout->setSpacing(12);

  auto* titleRow = new QHBoxLayout();
  auto* title = new QLabel(QStringLiteral("SERVER DIAGNOSTICS"), &dlg);
  QFont titleFont = title->font();
  titleFont.setPointSize(titleFont.pointSize() + 5);
  titleFont.setBold(true);
  title->setFont(titleFont);
  title->setText(QStringLiteral("服务器运维控制台"));
  title->setStyleSheet(QStringLiteral("color:#006837;"));
  auto* updated = new QLabel(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")), &dlg);
  updated->setStyleSheet(QStringLiteral("color:#5D6B7A;"));
  titleRow->addWidget(title);
  titleRow->addStretch(1);
  titleRow->addWidget(updated);
  layout->addLayout(titleRow);

  auto* diagnosisPanel = new QFrame(&dlg);
  diagnosisPanel->setObjectName(QStringLiteral("ops_panel"));
  auto* diagnosisLayout = new QVBoxLayout(diagnosisPanel);
  diagnosisLayout->setContentsMargins(14, 12, 14, 14);
  diagnosisLayout->setSpacing(10);
  auto* diagnosisTitle = new QLabel(QStringLiteral("服务器诊断"), diagnosisPanel);
  diagnosisTitle->setObjectName(QStringLiteral("ops_title"));
  auto* diagnosisHint = new QLabel(QStringLiteral("只展示现场需要判断的状态：链路、WebServer、开发板、设备数据、服务器 DAT。"), diagnosisPanel);
  diagnosisHint->setObjectName(QStringLiteral("ops_hint"));
  diagnosisLayout->addWidget(diagnosisTitle);
  diagnosisLayout->addWidget(diagnosisHint);

  auto* diagnosisCards = new QHBoxLayout();
  diagnosisCards->setSpacing(10);
  diagnosisCards->addWidget(makeMetric(QStringLiteral("Gateway"), healthText,
                                       controls.isEmpty() ? QStringLiteral("暂无在线控制端") : QStringLiteral("UI 已连接 gateway"),
                                       healthState, diagnosisPanel), 1);
  diagnosisCards->addWidget(makeMetric(QStringLiteral("WebServer"), webServerText,
                                       QStringLiteral("%1 个内部控制连接").arg(webServer.value(QStringLiteral("connectionCount")).toInt()),
                                       webServerOnline ? QStringLiteral("ok") : QStringLiteral("warn"), diagnosisPanel), 1);
  diagnosisCards->addWidget(makeMetric(QStringLiteral("Headless"), QStringLiteral("%1 / %2").arg(onlineBoards).arg(boards.size()),
                                       QStringLiteral("在线开发板 / 已登记开发板"),
                                       onlineBoards > 0 ? QStringLiteral("ok") : QStringLiteral("warn"), diagnosisPanel), 1);
  diagnosisCards->addWidget(makeMetric(QStringLiteral("设备数据"), QStringLiteral("%1 台").arg(onlineDeviceCount),
                                       QStringLiteral("%1 UUID，%2 包，%3").arg(registeredUuidCount).arg(packetCount).arg(formatBytes(rxBytes)),
                                       onlineDeviceCount > 0 ? QStringLiteral("ok") : QStringLiteral("warn"), diagnosisPanel), 1);
  diagnosisCards->addWidget(makeMetric(QStringLiteral("服务器DAT"), QStringLiteral("%1 文件").arg(sensorData.value(QStringLiteral("fileCount")).toInt()),
                                       QStringLiteral("总大小 %1").arg(formatBytes(static_cast<qint64>(sensorData.value(QStringLiteral("totalBytes")).toDouble()))),
                                       sensorData.value(QStringLiteral("fileCount")).toInt() > 0 ? QStringLiteral("ok") : QStringLiteral("warn"), diagnosisPanel), 1);
  diagnosisLayout->addLayout(diagnosisCards);

  auto* diagnosisSummary = new QLabel(QStringLiteral("当前共有 %1 台设备进入状态列表，其中 %2 台在线；开发板在线 %3/%4；服务器保存 DAT %5 个。")
    .arg(totalDeviceCount)
    .arg(onlineDeviceCount)
    .arg(onlineBoards)
    .arg(boards.size())
    .arg(sensorData.value(QStringLiteral("fileCount")).toInt()), diagnosisPanel);
  diagnosisSummary->setWordWrap(true);
  diagnosisSummary->setStyleSheet(QStringLiteral("QLabel{background:#F6FAFE;border:1px solid #D8E5F2;border-radius:12px;color:#51677F;font-weight:800;padding:10px;}"));
  diagnosisLayout->addWidget(diagnosisSummary);
  layout->addWidget(diagnosisPanel);

  auto* header = new QHBoxLayout();
  header->setSpacing(12);
  QWidget* legacyGatewayMetric = makeMetric(QStringLiteral("Gateway"), healthText,
                               QStringLiteral("%1:%2").arg(gateway.value(QStringLiteral("bindHost")).toString()).arg(gateway.value(QStringLiteral("port")).toInt()),
                               healthState, &dlg);
  legacyGatewayMetric->hide();
  header->addWidget(legacyGatewayMetric, 1);
  QWidget* legacyBoardMetric = makeMetric(QStringLiteral("Backend / Headless"), QStringLiteral("%1 / %2").arg(onlineBoards).arg(boards.size()),
                               QStringLiteral("在线 / 已登记 board"), onlineBoards > 0 ? QStringLiteral("ok") : QStringLiteral("warn"), &dlg);
  legacyBoardMetric->hide();
  header->addWidget(legacyBoardMetric, 1);
  QWidget* legacyControlMetric = makeMetric(QStringLiteral("控制端"), QString::number(controls.size()),
                               QStringLiteral("当前在线 UI / 控制连接"), controls.isEmpty() ? QStringLiteral("warn") : QStringLiteral("ok"), &dlg);
  legacyControlMetric->hide();
  header->addWidget(legacyControlMetric, 1);
  QWidget* legacyDatMetric = makeMetric(QStringLiteral("DAT 数据"), QString::number(sensorData.value(QStringLiteral("fileCount")).toInt()),
                               QStringLiteral("%1 字节").arg(static_cast<qint64>(sensorData.value(QStringLiteral("totalBytes")).toDouble())),
                               sensorData.value(QStringLiteral("fileCount")).toInt() > 0 ? QStringLiteral("ok") : QStringLiteral("warn"), &dlg);
  legacyDatMetric->hide();
  header->addWidget(legacyDatMetric, 1);
  // Legacy detailed tabs are built below but intentionally not shown in this simplified console.

  auto* tabs = new QTabWidget(&dlg);
  tabs->hide();
  auto* overviewPage = new QWidget(tabs);
  auto* overviewLayout = new QVBoxLayout(overviewPage);
  overviewLayout->setContentsMargins(18, 16, 18, 16);
  overviewLayout->setSpacing(14);
  auto* overviewTitle = new QLabel(QStringLiteral("设备与服务器总览"), overviewPage);
  QFont overviewTitleFont = overviewTitle->font();
  overviewTitleFont.setPointSize(overviewTitleFont.pointSize() + 3);
  overviewTitleFont.setBold(true);
  overviewTitle->setFont(overviewTitleFont);
  overviewTitle->setStyleSheet(QStringLiteral("color:#0B2540;"));
  auto* overviewHint = new QLabel(QStringLiteral("汇总当前在线设备、UUID 登记、采样包、接收流量和服务器链路状态，便于现场快速判断系统是否正常。"), overviewPage);
  overviewHint->setStyleSheet(QStringLiteral("color:#5D6B7A;font-weight:600;"));
  overviewLayout->addWidget(overviewTitle);
  overviewLayout->addWidget(overviewHint);

  auto makeOverviewCard = [formatBytes](const QString& titleText,
                                        const QString& valueText,
                                        const QString& noteText,
                                        const QString& palette,
                                        QWidget* parent) {
    auto* card = new QFrame(parent);
    QString border = QStringLiteral("#C8D8EA");
    QString bg = QStringLiteral("#FFFFFF");
    QString accent = QStringLiteral("#0B2540");
    if (palette == QStringLiteral("mint")) {
      border = QStringLiteral("#A9E9C8");
      bg = QStringLiteral("#F1FFF8");
      accent = QStringLiteral("#006837");
    } else if (palette == QStringLiteral("blue")) {
      border = QStringLiteral("#B8D8FF");
      bg = QStringLiteral("#F4FAFF");
      accent = QStringLiteral("#155A94");
    } else if (palette == QStringLiteral("gold")) {
      border = QStringLiteral("#F2CC73");
      bg = QStringLiteral("#FFF9EA");
      accent = QStringLiteral("#996700");
    } else if (palette == QStringLiteral("violet")) {
      border = QStringLiteral("#D8C1FF");
      bg = QStringLiteral("#FBF7FF");
      accent = QStringLiteral("#5A3C91");
    }
    card->setStyleSheet(QStringLiteral("QFrame{background:%1;border:1px solid %2;border-radius:14px;} QLabel{border:0;background:transparent;}").arg(bg, border));
    auto* v = new QVBoxLayout(card);
    v->setContentsMargins(16, 14, 16, 14);
    v->setSpacing(8);
    auto* title = new QLabel(titleText, card);
    title->setStyleSheet(QStringLiteral("color:#51677F;font-weight:800;"));
    auto* value = new QLabel(valueText, card);
    QFont valueFont = value->font();
    valueFont.setPointSize(valueFont.pointSize() + 12);
    valueFont.setBold(true);
    value->setFont(valueFont);
    value->setStyleSheet(QStringLiteral("color:%1;").arg(accent));
    auto* note = new QLabel(noteText, card);
    note->setWordWrap(true);
    note->setStyleSheet(QStringLiteral("color:#51677F;font-weight:600;"));
    v->addWidget(title);
    v->addWidget(value);
    v->addWidget(note);
    return card;
  };

  auto* overviewCards = new QHBoxLayout();
  overviewCards->setSpacing(12);
  overviewCards->addWidget(makeOverviewCard(QStringLiteral("在线设备"),
                                            QString::number(onlineDeviceCount),
                                            QStringLiteral("当前仍保持连接并持续上报的设备数量"),
                                            QStringLiteral("mint"),
                                            overviewPage), 1);
  overviewCards->addWidget(makeOverviewCard(QStringLiteral("已登记 UUID"),
                                            QString::number(registeredUuidCount),
                                            QStringLiteral("已识别出 UUID 并进入状态统计的设备数量"),
                                            QStringLiteral("blue"),
                                            overviewPage), 1);
  overviewCards->addWidget(makeOverviewCard(QStringLiteral("累计采样包"),
                                            QString::number(packetCount),
                                            QStringLiteral("本轮统计中所有设备上报的数据包总数"),
                                            QStringLiteral("gold"),
                                            overviewPage), 1);
  overviewCards->addWidget(makeOverviewCard(QStringLiteral("累计接收流量"),
                                            formatBytes(rxBytes),
                                            QStringLiteral("设备设置页当前汇总到的采样字节流量"),
                                            QStringLiteral("violet"),
                                            overviewPage), 1);
  overviewLayout->addLayout(overviewCards);

  auto* summary = new QLabel(QStringLiteral("当前共有 %1 台设备进入状态列表，其中 %2 台在线；累计采样 %3 包，累计流量 %4。Gateway：%5；开发板在线：%6/%7；服务器 DAT：%8 个文件。")
    .arg(totalDeviceCount)
    .arg(onlineDeviceCount)
    .arg(packetCount)
    .arg(formatBytes(rxBytes))
    .arg(healthText)
    .arg(onlineBoards)
    .arg(boards.size())
    .arg(sensorData.value(QStringLiteral("fileCount")).toInt()), overviewPage);
  summary->setWordWrap(true);
  summary->setStyleSheet(QStringLiteral("QLabel{background:#FFFFFF;border:1px solid #D8E5F2;border-radius:14px;color:#51677F;font-weight:800;padding:13px;}"));
  overviewLayout->addWidget(summary);

  auto makeInfoPanel = [](const QString& titleText,
                          const QString& bodyText,
                          const QString& badgeText,
                          const QString& palette,
                          QWidget* parent) {
    auto* panel = new QFrame(parent);
    QString border = QStringLiteral("#C8D8EA");
    QString bg = QStringLiteral("#FFFFFF");
    QString accent = QStringLiteral("#155A94");
    if (palette == QStringLiteral("ok")) {
      border = QStringLiteral("#A9E9C8");
      bg = QStringLiteral("#F1FFF8");
      accent = QStringLiteral("#006837");
    } else if (palette == QStringLiteral("warn")) {
      border = QStringLiteral("#F2CC73");
      bg = QStringLiteral("#FFF9EA");
      accent = QStringLiteral("#996700");
    }
    panel->setStyleSheet(QStringLiteral("QFrame{background:%1;border:1px solid %2;border-radius:14px;} QLabel{border:0;background:transparent;}").arg(bg, border));
    auto* layout = new QHBoxLayout(panel);
    layout->setContentsMargins(16, 14, 16, 14);
    layout->setSpacing(12);
    auto* texts = new QVBoxLayout();
    auto* title = new QLabel(titleText, panel);
    title->setStyleSheet(QStringLiteral("color:%1;font-size:15px;font-weight:800;").arg(accent));
    auto* body = new QLabel(bodyText, panel);
    body->setWordWrap(true);
    body->setStyleSheet(QStringLiteral("color:#51677F;font-weight:700;"));
    texts->addWidget(title);
    texts->addWidget(body);
    layout->addLayout(texts, 1);
    auto* badge = new QLabel(badgeText, panel);
    badge->setAlignment(Qt::AlignCenter);
    badge->setMinimumSize(QSize(150, 54));
    badge->setStyleSheet(QStringLiteral("QLabel{background:#FFFFFF;border:1px solid %1;border-radius:12px;color:%2;font-size:16px;font-weight:900;padding:8px;}").arg(border, accent));
    layout->addWidget(badge);
    return panel;
  };

  auto* infoRow = new QHBoxLayout();
  infoRow->setSpacing(12);
  infoRow->addWidget(makeInfoPanel(
    QStringLiteral("Gateway 与开发板链路"),
    onlineBoards > 0
      ? QStringLiteral("UI 已连接 gateway，当前有开发板 headless 在线，backend 可通过云端链路代理控制。")
      : QStringLiteral("UI 已连接 gateway，但暂未检测到开发板 headless 在线。"),
    QStringLiteral("%1/%2 在线").arg(onlineBoards).arg(boards.size()),
    onlineBoards > 0 ? QStringLiteral("ok") : QStringLiteral("warn"),
    overviewPage), 1);
  infoRow->addWidget(makeInfoPanel(
    QStringLiteral("服务器 DAT 保存"),
    sensorData.value(QStringLiteral("fileCount")).toInt() > 0
      ? QStringLiteral("服务器已经保存传感器 DAT 文件，可通过下方按钮下载到本机。")
      : QStringLiteral("服务器暂未保存 DAT 文件，等待 backend 上传传感器数据。"),
    QStringLiteral("%1 文件").arg(sensorData.value(QStringLiteral("fileCount")).toInt()),
    sensorData.value(QStringLiteral("fileCount")).toInt() > 0 ? QStringLiteral("ok") : QStringLiteral("warn"),
    overviewPage), 1);
  overviewLayout->addLayout(infoRow);
  overviewLayout->addStretch(1);
  tabs->addTab(overviewPage, QStringLiteral("概览"));

  QVector<QStringList> boardRows;
  for (const QJsonValue& value : boards) {
    const QJsonObject board = value.toObject();
    const QString boardId = board.value(QStringLiteral("boardId")).toString();
    boardRows.push_back({
      boardId == cloud_gateway_board_id_ ? QStringLiteral("当前") : QStringLiteral(""),
      boardId,
      board.value(QStringLiteral("name")).toString(QStringLiteral("-")),
      board.value(QStringLiteral("online")).toBool() ? QStringLiteral("在线") : QStringLiteral("离线"),
      board.value(QStringLiteral("peer")).toString(QStringLiteral("-")),
      msToText(board.value(QStringLiteral("connectedAtMs"))),
      msToText(board.value(QStringLiteral("lastSeenMs")))
    });
  }
  if (boardRows.isEmpty()) boardRows.push_back({QStringLiteral("-"), QStringLiteral("无注册开发板"), QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-")});
  tabs->addTab(makeKeyValueTable(
    {QStringLiteral("当前"), QStringLiteral("Board ID"), QStringLiteral("名称"), QStringLiteral("状态"), QStringLiteral("Peer"), QStringLiteral("连接时间"), QStringLiteral("最后心跳")},
    boardRows,
    tabs),
    QStringLiteral("Backend / Headless"));

  QVector<QStringList> controlRows;
  for (const QJsonValue& value : controls) {
    const QJsonObject ctl = value.toObject();
    controlRows.push_back({
      ctl.value(QStringLiteral("clientId")).toString(),
      ctl.value(QStringLiteral("username")).toString(),
      ctl.value(QStringLiteral("peer")).toString(QStringLiteral("-")),
      msToText(ctl.value(QStringLiteral("connectedAtMs"))),
      msToText(ctl.value(QStringLiteral("lastSeenMs")))
    });
  }
  if (controlRows.isEmpty()) controlRows.push_back({QStringLiteral("无在线控制端"), QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-")});
  tabs->addTab(makeKeyValueTable(
    {QStringLiteral("Client ID"), QStringLiteral("用户"), QStringLiteral("Peer"), QStringLiteral("连接时间"), QStringLiteral("最后心跳")},
    controlRows,
    tabs),
    QStringLiteral("控制端"));

  QVector<QStringList> reportRows;
  for (const QJsonValue& value : reports) {
    const QJsonObject report = value.toObject();
    const QJsonObject detail = report.value(QStringLiteral("detail")).toObject();
    reportRows.push_back({
      report.value(QStringLiteral("boardId")).toString(QStringLiteral("-")),
      report.value(QStringLiteral("ok")).toBool() ? QStringLiteral("正常") : QStringLiteral("异常"),
      QString::number(report.value(QStringLiteral("exitCode")).toInt()),
      msToText(report.value(QStringLiteral("timestampMs"))),
      report.value(QStringLiteral("stdout")).toString().trimmed(),
      report.value(QStringLiteral("stderr")).toString().trimmed(),
      detail.isEmpty() ? QStringLiteral("-") : QString::fromUtf8(QJsonDocument(detail).toJson(QJsonDocument::Compact))
    });
  }
  if (reportRows.isEmpty()) reportRows.push_back({QStringLiteral("尚未收到 status_report"), QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-")});
  tabs->addTab(makeKeyValueTable(
    {QStringLiteral("Board"), QStringLiteral("状态"), QStringLiteral("退出码"), QStringLiteral("时间"), QStringLiteral("stdout"), QStringLiteral("stderr"), QStringLiteral("detail")},
    reportRows,
    tabs),
    QStringLiteral("状态报告"));

  tabs->addTab(makeKeyValueTable(
    {QStringLiteral("项目"), QStringLiteral("值")},
    {
      {QStringLiteral("保存目录"), sensorData.value(QStringLiteral("directory")).toString()},
      {QStringLiteral("文件数量"), QString::number(sensorData.value(QStringLiteral("fileCount")).toInt())},
      {QStringLiteral("总字节数"), QString::number(static_cast<qint64>(sensorData.value(QStringLiteral("totalBytes")).toDouble()))}
    },
    tabs),
    QStringLiteral("DAT数据"));
  // Only the high-level diagnosis panel and service-control panel are shown.

  auto* opsPanel = new QFrame(&dlg);
  opsPanel->setObjectName(QStringLiteral("ops_panel"));
  auto* opsLayout = new QVBoxLayout(opsPanel);
  opsLayout->setContentsMargins(14, 12, 14, 14);
  opsLayout->setSpacing(8);
  auto* opsTitle = new QLabel(QStringLiteral("服务控制"), opsPanel);
  opsTitle->setObjectName(QStringLiteral("ops_title"));
  auto* opsHint = new QLabel(QStringLiteral("按服务分页管理，危险操作会先二次确认；停止 Gateway 或 Headless 后当前链路可能断开。"), opsPanel);
  opsHint->setObjectName(QStringLiteral("ops_hint"));
  opsLayout->addWidget(opsTitle);
  opsLayout->addWidget(opsHint);

  auto makeServiceButton = [this, &dlg](const QString& titleText,
                                        const QString& hintText,
                                        const QString& target,
                                        const QString& action,
                                        bool danger = false) {
    auto* button = new QPushButton(QStringLiteral("%1\n%2").arg(titleText, hintText), &dlg);
    button->setObjectName(QStringLiteral("service_button"));
    button->setMinimumHeight(58);
    button->setCursor(Qt::PointingHandCursor);
    if (danger) button->setProperty("role", QStringLiteral("danger"));
    connect(button, &QPushButton::clicked, &dlg, [this, &dlg, target, action]() {
      dlg.accept();
      sendServiceAction(target, action);
    });
    return button;
  };

  auto makeRefreshStatusButton = [this, &dlg]() {
    auto* button = new QPushButton(QStringLiteral("刷新状态\n重新查询 Gateway 中的 WebServer 连接状态"), &dlg);
    button->setObjectName(QStringLiteral("service_button"));
    button->setMinimumHeight(58);
    button->setCursor(Qt::PointingHandCursor);
    connect(button, &QPushButton::clicked, &dlg, [this, &dlg]() {
      dlg.accept();
      onServerStatusClicked();
    });
    return button;
  };

  auto addField = [](QGridLayout* grid, int row, const QString& name, const QString& value, QWidget* parent) {
    auto* key = new QLabel(name, parent);
    key->setObjectName(QStringLiteral("service_field"));
    auto* val = new QLabel(value.isEmpty() ? QStringLiteral("-") : value, parent);
    val->setObjectName(QStringLiteral("service_value"));
    val->setTextInteractionFlags(Qt::TextSelectableByMouse);
    val->setWordWrap(true);
    grid->addWidget(key, row, 0);
    grid->addWidget(val, row, 1);
  };

  QJsonObject firstBoard = currentCloudBoardObject(boards);
  QJsonObject firstReport;
  for (const QJsonValue& value : reports) {
    const QJsonObject report = value.toObject();
    if (!report.isEmpty()) {
      firstReport = report;
      break;
    }
  }

  auto makeServicePage = [&](const QString& serviceTitle,
                             const QString& desc,
                             const QVector<QPair<QString, QString>>& fields,
                             const QVector<QPushButton*>& buttons) {
    auto* page = new QFrame(&dlg);
    page->setObjectName(QStringLiteral("service_page"));
    auto* pageLayout = new QHBoxLayout(page);
    pageLayout->setContentsMargins(12, 12, 12, 12);
    pageLayout->setSpacing(12);
    auto* info = new QFrame(page);
    info->setObjectName(QStringLiteral("service_info"));
    auto* infoLayout = new QVBoxLayout(info);
    infoLayout->setContentsMargins(14, 12, 14, 12);
    infoLayout->setSpacing(8);
    auto* name = new QLabel(serviceTitle, info);
    name->setObjectName(QStringLiteral("service_name"));
    auto* description = new QLabel(desc, info);
    description->setObjectName(QStringLiteral("service_desc"));
    description->setWordWrap(true);
    infoLayout->addWidget(name);
    infoLayout->addWidget(description);
    auto* fieldGrid = new QGridLayout();
    fieldGrid->setHorizontalSpacing(14);
    fieldGrid->setVerticalSpacing(8);
    for (int i = 0; i < fields.size(); ++i) addField(fieldGrid, i, fields[i].first, fields[i].second, info);
    infoLayout->addLayout(fieldGrid);
    infoLayout->addStretch(1);
    pageLayout->addWidget(info, 2);
    auto* buttonGrid = new QGridLayout();
    buttonGrid->setSpacing(8);
    for (int i = 0; i < buttons.size(); ++i) buttonGrid->addWidget(buttons[i], i, 0);
    buttonGrid->setRowStretch(buttons.size(), 1);
    pageLayout->addLayout(buttonGrid, 1);
    return page;
  };

  auto* serviceTabs = new QTabWidget(opsPanel);
  serviceTabs->setObjectName(QStringLiteral("service_tabs"));
  serviceTabs->addTab(makeServicePage(
    QStringLiteral("Gateway"),
    QStringLiteral("云服务器上的 cloud-gateway.service，负责接入 UI、接收开发板 headless、保存服务器 DAT。"),
    {
      {QStringLiteral("运行状态"), healthText},
      {QStringLiteral("控制端"), QStringLiteral("%1 个在线").arg(controls.size())},
      {QStringLiteral("开发板"), QStringLiteral("%1/%2 在线").arg(onlineBoards).arg(boards.size())},
      {QStringLiteral("DAT文件"), QStringLiteral("%1 个").arg(sensorData.value(QStringLiteral("fileCount")).toInt())}
    },
    {
      makeServiceButton(QStringLiteral("服务状态"), QStringLiteral("查询 cloud-gateway.service"), QStringLiteral("gateway"), QStringLiteral("status")),
      makeServiceButton(QStringLiteral("重启 Gateway"), QStringLiteral("UI 会短暂断开"), QStringLiteral("gateway"), QStringLiteral("restart"), true),
      makeServiceButton(QStringLiteral("关闭 Gateway"), QStringLiteral("停止后需 systemd/SSH 拉起"), QStringLiteral("gateway"), QStringLiteral("stop"), true)
    }),
    QStringLiteral("Gateway"));

  QStringList webServerClientLines;
  for (const QJsonValue& value : webServerClients) {
    const QJsonObject client = value.toObject();
    const QString clientId = client.value(QStringLiteral("clientId")).toString(QStringLiteral("-"));
    const QString peer = client.value(QStringLiteral("peer")).toString(QStringLiteral("-"));
    const QString subscription = client.value(QStringLiteral("sensorStatusSubscribed")).toBool(false)
      ? QStringLiteral("已订阅传感器状态推送")
      : QStringLiteral("尚未订阅传感器状态推送");
    webServerClientLines << QStringLiteral("%1 · %2 · %3").arg(clientId, peer, subscription);
  }
  if (webServerClientLines.isEmpty()) webServerClientLines << QStringLiteral("当前没有 WebServer 连接");
  serviceTabs->addTab(makeServicePage(
    QStringLiteral("WebServer"),
    QStringLiteral("WebServer 通过 Gateway 内部控制端口连接。Gateway 负责维护连接状态和传感器状态推送订阅。"),
    {
      {QStringLiteral("在线状态"), webServerText},
      {QStringLiteral("连接端口"), webServer.value(QStringLiteral("endpoint")).toString(QStringLiteral("-"))},
      {QStringLiteral("连接数量"), QString::number(webServer.value(QStringLiteral("connectionCount")).toInt())},
      {QStringLiteral("连接详情"), webServerClientLines.join(QStringLiteral("\n"))}
    },
    {
      makeRefreshStatusButton()
    }),
    QStringLiteral("WebServer"));

  serviceTabs->addTab(makeServicePage(
    QStringLiteral("Headless"),
    QStringLiteral("开发板上的 split-headless.service，负责连接 gateway 并代理 backend。"),
    {
      {QStringLiteral("Board ID"), firstBoard.value(QStringLiteral("boardId")).toString(QStringLiteral("-"))},
      {QStringLiteral("在线状态"), firstBoard.value(QStringLiteral("online")).toBool() ? QStringLiteral("在线") : QStringLiteral("离线")},
      {QStringLiteral("Peer"), firstBoard.value(QStringLiteral("peer")).toString(QStringLiteral("-"))},
      {QStringLiteral("最后心跳"), msToText(firstBoard.value(QStringLiteral("lastSeenMs")))}
    },
    {
      makeServiceButton(QStringLiteral("服务状态"), QStringLiteral("查询 split-headless.service"), QStringLiteral("headless"), QStringLiteral("status")),
      makeServiceButton(QStringLiteral("重启 Headless"), QStringLiteral("gateway 连接会短暂断开"), QStringLiteral("headless"), QStringLiteral("restart"), true),
      makeServiceButton(QStringLiteral("关闭 Headless"), QStringLiteral("开发板会从 gateway 下线"), QStringLiteral("headless"), QStringLiteral("stop"), true)
    }),
    QStringLiteral("Headless"));

  serviceTabs->addTab(makeServicePage(
    QStringLiteral("Backend"),
    QStringLiteral("开发板上的 split-backend.service，负责传感器 TCP/UDP、UWB、数据解析和上报。"),
    {
      {QStringLiteral("最近状态"), firstReport.value(QStringLiteral("ok")).toBool(false) ? QStringLiteral("正常") : QStringLiteral("未知/异常")},
      {QStringLiteral("退出码"), firstReport.contains(QStringLiteral("exitCode")) ? QString::number(firstReport.value(QStringLiteral("exitCode")).toInt()) : QStringLiteral("-")},
      {QStringLiteral("报告时间"), msToText(firstReport.value(QStringLiteral("timestampMs")))},
      {QStringLiteral("采样包"), QStringLiteral("%1 包").arg(packetCount)}
    },
    {
      makeServiceButton(QStringLiteral("服务状态"), QStringLiteral("查询 split-backend.service"), QStringLiteral("backend"), QStringLiteral("status")),
      makeServiceButton(QStringLiteral("启动 Backend"), QStringLiteral("启动传感器收发服务"), QStringLiteral("backend"), QStringLiteral("start")),
      makeServiceButton(QStringLiteral("重启 Backend"), QStringLiteral("重启数据收发服务"), QStringLiteral("backend"), QStringLiteral("restart"), true),
      makeServiceButton(QStringLiteral("关闭 Backend"), QStringLiteral("停止传感器收发服务"), QStringLiteral("backend"), QStringLiteral("stop"), true)
    }),
    QStringLiteral("Backend"));
  opsLayout->addWidget(serviceTabs);
  layout->addWidget(opsPanel);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dlg);
  auto* refreshButton = buttons->addButton(QStringLiteral("刷新状态"), QDialogButtonBox::ActionRole);
  auto* switchBoardButton = buttons->addButton(QStringLiteral("切换开发板"), QDialogButtonBox::ActionRole);
  auto* logButton = buttons->addButton(QStringLiteral("查看日志"), QDialogButtonBox::ActionRole);
  auto* dataButton = buttons->addButton(QStringLiteral("下载DAT"), QDialogButtonBox::ActionRole);
  connect(refreshButton, &QPushButton::clicked, &dlg, [this, &dlg](){
    dlg.accept();
    onServerStatusClicked();
  });
  connect(switchBoardButton, &QPushButton::clicked, &dlg, [this, &dlg, boards](){
    QStringList choices;
    QHash<QString, QString> labelToBoardId;
    for (const QJsonValue& value : boards) {
      const QJsonObject board = value.toObject();
      const QString boardId = board.value(QStringLiteral("boardId")).toString().trimmed();
      if (boardId.isEmpty()) continue;
      const QString status = board.value(QStringLiteral("online")).toBool(false) ? QStringLiteral("在线") : QStringLiteral("离线");
      const QString name = board.value(QStringLiteral("name")).toString();
      const QString label = name.isEmpty()
        ? QStringLiteral("%1 [%2]").arg(boardId, status)
        : QStringLiteral("%1 - %2 [%3]").arg(boardId, name, status);
      choices << label;
      labelToBoardId.insert(label, boardId);
    }
    if (choices.isEmpty() && !cloud_gateway_board_id_.trimmed().isEmpty()) {
      choices << cloud_gateway_board_id_;
      labelToBoardId.insert(cloud_gateway_board_id_, cloud_gateway_board_id_);
    }
    if (choices.isEmpty()) {
      QMessageBox::information(this, QStringLiteral("切换开发板"), QStringLiteral("gateway 暂未返回开发板列表。"));
      return;
    }
    int currentIndex = 0;
    for (int i = 0; i < choices.size(); ++i) {
      if (labelToBoardId.value(choices[i]) == cloud_gateway_board_id_) {
        currentIndex = i;
        break;
      }
    }
    bool ok = false;
    const QString selected = QInputDialog::getItem(this, QStringLiteral("切换开发板"), QStringLiteral("选择当前控制的 boardId"), choices, currentIndex, false, &ok);
    if (!ok || selected.isEmpty()) return;
    dlg.accept();
    selectCloudBoard(labelToBoardId.value(selected, selected), true);
  });
  connect(logButton, &QPushButton::clicked, &dlg, [this, &dlg](){
    dlg.accept();
    onServerLogsClicked();
  });
  connect(dataButton, &QPushButton::clicked, &dlg, [this, &dlg](){
    dlg.accept();
    onDownloadServerDataClicked();
  });
  connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  layout->addWidget(buttons);
  dlg.exec();
}

void AppWindow::showServerLogsDialog(const QJsonObject& envelope){
  if (!envelope.value(QStringLiteral("ok")).toBool(false)) {
    QMessageBox::warning(this,
                         QStringLiteral("服务器日志"),
                         envelope.value(QStringLiteral("message")).toString(QStringLiteral("服务器日志读取失败")));
    return;
  }

  const QString path = envelope.value(QStringLiteral("path")).toString();
  const QString logKind = envelope.value(QStringLiteral("logKind")).toString(QStringLiteral("runtime"));
  const qint64 bytes = static_cast<qint64>(envelope.value(QStringLiteral("bytes")).toDouble());
  const qint64 fileBytes = static_cast<qint64>(envelope.value(QStringLiteral("fileBytes")).toDouble());
  const bool truncated = envelope.value(QStringLiteral("truncated")).toBool(false);
  const QString message = envelope.value(QStringLiteral("message")).toString();
  QString text = envelope.value(QStringLiteral("text")).toString();
  if (text.isEmpty() && !message.isEmpty()) text = message;

  QDialog dlg(this);
  dlg.setWindowTitle(logKind == QStringLiteral("exception")
    ? QStringLiteral("服务器异常日志") : QStringLiteral("服务器运行日志"));
  dlg.resize(920, 680);
  auto* layout = new QVBoxLayout(&dlg);

  const QString summary = QStringLiteral("文件: %1\n显示: %2 字节 / 文件总计 %3 字节%4")
    .arg(path.isEmpty() ? QStringLiteral("(未配置)") : path)
    .arg(bytes)
    .arg(fileBytes)
    .arg(truncated ? QStringLiteral("，已截取最近部分") : QString());
  auto* label = new QLabel(summary, &dlg);
  label->setTextInteractionFlags(Qt::TextSelectableByMouse);
  layout->addWidget(label);

  auto* edit = new QPlainTextEdit(&dlg);
  edit->setReadOnly(true);
  edit->setPlainText(text);
  QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
  edit->setFont(font);
  edit->moveCursor(QTextCursor::End);
  layout->addWidget(edit);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dlg);
  auto* refreshButton = buttons->addButton(QStringLiteral("刷新"), QDialogButtonBox::ActionRole);
  auto* switchButton = buttons->addButton(logKind == QStringLiteral("exception")
    ? QStringLiteral("查看运行日志") : QStringLiteral("查看异常日志"), QDialogButtonBox::ActionRole);
  auto* saveButton = buttons->addButton(QStringLiteral("保存日志"), QDialogButtonBox::ActionRole);
  connect(refreshButton, &QPushButton::clicked, &dlg, [this, &dlg, logKind](){
    dlg.accept();
    QJsonObject req{{QStringLiteral("type"), QStringLiteral("tail_gateway_log")},
                    {QStringLiteral("logKind"), logKind},
                    {QStringLiteral("maxBytes"), 512.0 * 1024.0},
                    {QStringLiteral("maxLines"), 800}};
    sendCloudGatewayEnvelope(req);
  });
  connect(switchButton, &QPushButton::clicked, &dlg, [this, &dlg, logKind](){
    dlg.accept();
    QJsonObject req{{QStringLiteral("type"), QStringLiteral("tail_gateway_log")},
                    {QStringLiteral("logKind"), logKind == QStringLiteral("exception")
                      ? QStringLiteral("runtime") : QStringLiteral("exception")},
                    {QStringLiteral("maxBytes"), 512.0 * 1024.0},
                    {QStringLiteral("maxLines"), 800}};
    sendCloudGatewayEnvelope(req);
  });
  connect(saveButton, &QPushButton::clicked, &dlg, [this, path, bytes, fileBytes, truncated, text, logKind](){
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
    const QString defaultName = QStringLiteral("gateway_%1_log_%2.log").arg(logKind, stamp);
    const QString savePath = QFileDialog::getSaveFileName(this,
                                                          QStringLiteral("保存服务器日志"),
                                                          QDir::home().filePath(defaultName),
                                                          QStringLiteral("Log Files (*.log);;Text Files (*.txt);;All Files (*)"));
    if (savePath.isEmpty()) return;

    QFile outFile(savePath);
    if (!outFile.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
      QMessageBox::warning(this, QStringLiteral("保存服务器日志"), QStringLiteral("无法写入文件：%1").arg(savePath));
      return;
    }
    QTextStream stream(&outFile);
    stream.setEncoding(QStringConverter::Utf8);
    stream << QStringLiteral("server_log_path: ") << (path.isEmpty() ? QStringLiteral("(未配置)") : path) << '\n';
    stream << QStringLiteral("shown_bytes: ") << bytes << '\n';
    stream << QStringLiteral("file_bytes: ") << fileBytes << '\n';
    stream << QStringLiteral("truncated: ") << (truncated ? QStringLiteral("true") : QStringLiteral("false")) << "\n\n";
    stream << text;
    if (!text.endsWith('\n')) stream << '\n';
    outFile.close();

    appendLog(QStringLiteral("[cloud] 服务器日志已保存：%1").arg(savePath));
    QMessageBox::information(this, QStringLiteral("保存服务器日志"), QStringLiteral("保存完成：%1").arg(savePath));
  });
  connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  layout->addWidget(buttons);
  dlg.exec();
}

void AppWindow::handleServerDataFiles(const QJsonObject& envelope){
  const QJsonArray files = envelope.value(QStringLiteral("files")).toArray();
  if (files.isEmpty()) {
    QMessageBox::information(this, QStringLiteral("下载服务器数据"), QStringLiteral("服务器还没有保存的 DAT 数据。"));
    return;
  }
  QStringList choices;
  QHash<QString, QString> choiceToName;
  for (const QJsonValue& value : files) {
    const QJsonObject file = value.toObject();
    const QString name = file.value(QStringLiteral("name")).toString();
    const qint64 bytes = static_cast<qint64>(file.value(QStringLiteral("bytes")).toDouble());
    const QString label = QStringLiteral("%1 (%2 字节)").arg(name).arg(bytes);
    choices << label;
    choiceToName.insert(label, name);
  }
  bool ok = false;
  const QString selected = QInputDialog::getItem(this, QStringLiteral("下载服务器数据"), QStringLiteral("选择 DAT 文件"), choices, 0, false, &ok);
  if (!ok || selected.isEmpty()) return;
  const QString name = choiceToName.value(selected);
  const QString savePath = QFileDialog::getSaveFileName(this, QStringLiteral("保存 DAT 文件"), QDir::home().filePath(name), QStringLiteral("DAT Files (*.dat);;All Files (*)"));
  if (savePath.isEmpty()) return;

  QFile outFile(savePath);
  if (!outFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
    QMessageBox::warning(this, QStringLiteral("下载服务器数据"), QStringLiteral("无法写入文件：%1").arg(savePath));
    return;
  }
  outFile.close();

  pending_server_download_name_ = name;
  pending_server_download_path_ = savePath;
  pending_server_download_offset_ = 0;
  pending_server_download_size_ = 0;
  appendLog(QStringLiteral("[cloud] 开始下载服务器 DAT：%1").arg(name));
  requestNextServerDataChunk();
}

void AppWindow::requestNextServerDataChunk(){
  if (pending_server_download_name_.isEmpty()) return;
  QJsonObject req;
  req.insert(QStringLiteral("type"), QStringLiteral("download_sensor_data"));
  req.insert(QStringLiteral("name"), pending_server_download_name_);
  req.insert(QStringLiteral("offset"), static_cast<double>(pending_server_download_offset_));
  req.insert(QStringLiteral("maxBytes"), 1024.0 * 1024.0);
  sendCloudGatewayEnvelope(req);
}

void AppWindow::handleServerDataChunk(const QJsonObject& envelope){
  if (!envelope.value(QStringLiteral("ok")).toBool(false)) {
    QMessageBox::warning(this, QStringLiteral("下载服务器数据"), envelope.value(QStringLiteral("message")).toString(QStringLiteral("服务器返回下载失败")));
    pending_server_download_name_.clear();
    return;
  }
  const QString name = envelope.value(QStringLiteral("name")).toString();
  if (name != pending_server_download_name_ || pending_server_download_path_.isEmpty()) return;
  const QByteArray bytes = QByteArray::fromBase64(envelope.value(QStringLiteral("payload_b64")).toString().toLatin1());
  QFile outFile(pending_server_download_path_);
  if (!outFile.open(QIODevice::WriteOnly | QIODevice::Append)) {
    QMessageBox::warning(this, QStringLiteral("下载服务器数据"), QStringLiteral("无法追加写入：%1").arg(pending_server_download_path_));
    pending_server_download_name_.clear();
    return;
  }
  outFile.write(bytes);
  outFile.close();

  pending_server_download_offset_ += bytes.size();
  pending_server_download_size_ = static_cast<qint64>(envelope.value(QStringLiteral("fileSize")).toDouble());
  const bool eof = envelope.value(QStringLiteral("eof")).toBool(false);
  if (eof) {
    appendLog(QStringLiteral("[cloud] 服务器 DAT 下载完成：%1 -> %2 (%3 字节)")
      .arg(name, pending_server_download_path_)
      .arg(pending_server_download_offset_));
    QMessageBox::information(this, QStringLiteral("下载服务器数据"), QStringLiteral("下载完成：%1").arg(pending_server_download_path_));
    pending_server_download_name_.clear();
    pending_server_download_path_.clear();
    pending_server_download_offset_ = 0;
    pending_server_download_size_ = 0;
    return;
  }
  appendLog(QStringLiteral("[cloud] 下载中 %1：%2 / %3 字节")
    .arg(name)
    .arg(pending_server_download_offset_)
    .arg(pending_server_download_size_));
  requestNextServerDataChunk();
}

void AppWindow::onPollConfigurationClicked(){
  // 仿照 wave：弹窗列出当前在线设备（IP + UUID后6位），支持多选；结果存入 selectedPollingIps_
  QDialog dlg(this);
  dlg.setWindowTitle(QString::fromUtf8("选择要轮询的设备"));
  auto v = new QVBoxLayout(&dlg);
  auto tip = new QLabel(QString::fromUtf8("按住Ctrl或Shift进行多选；确定后群发只针对所选设备"), &dlg);
  v->addWidget(tip);
  auto list = new QListWidget(&dlg);
  list->setSelectionMode(QAbstractItemView::ExtendedSelection);
  v->addWidget(list);

  // 构建展示项：按 UUID 后缀排序（缺失的排在最后）
  struct Item { QString ip; QString suffix; quint64 key; };
  QVector<Item> items; items.reserve(lastSensors_.size());
  for (const auto& ip : lastSensors_){
    const QString ipQ = ip;
    const QString suffix = ip_uuid_suffix_.value(ipQ);
    bool ok=false; quint64 key = suffix.toULongLong(&ok, 16);
    if (!ok) key = std::numeric_limits<quint64>::max();
    items.push_back(Item{ipQ, suffix, key});
  }
  std::sort(items.begin(), items.end(), [](const Item& a, const Item& b){
    if (a.key != b.key) return a.key < b.key; return a.ip < b.ip;
  });
  for (const auto& it : items){
    const QString text = it.suffix.isEmpty() ? it.ip : (it.ip + "  (UUID:" + it.suffix + ")");
    auto* item = new QListWidgetItem(text, list);
    item->setData(Qt::UserRole, it.ip);
    if (selectedPollingIps_.contains(it.ip)) item->setSelected(true);
  }

  auto btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
  v->addWidget(btns);
  QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  if (dlg.exec() == QDialog::Accepted){
    selectedPollingIps_.clear();
    for (auto* it : list->selectedItems()){
      const QString ip = it->data(Qt::UserRole).toString();
      if (!ip.isEmpty()) selectedPollingIps_.insert(ip);
    }
    if (selectedPollingIps_.isEmpty()){
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(QString::fromUtf8("已清空轮询选择，后续群发将针对所有在线设备"));
      else appendLog(QString::fromUtf8("已清空轮询选择，后续群发将针对所有在线设备"));
    } else {
      QStringList disp;
      for (const auto& ip : selectedPollingIps_){
        const QString suffix = ip_uuid_suffix_.value(ip);
        disp << (suffix.isEmpty()? ip : (ip + "(" + suffix + ")"));
      }
      const QString msg = QString::fromUtf8("已选择 %1 台设备用于轮询：%2").arg(selectedPollingIps_.size()).arg(disp.join(", "));
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    }
  }
}

void AppWindow::onCancelPollClicked(){
  selectedPollingIps_.clear();
  const QString msg = QString::fromUtf8("已取消轮询设置，群发将针对所有在线设备");
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
}

void AppWindow::onChangeSsidClicked(){
  try {
    bool ok=false;
    int slot = QInputDialog::getInt(this, tr("修改SSID槽位"), tr("输入槽位(1-9)"), 1, 1, 9, 1, &ok);
    if (!ok) return;

    auto resp = QMessageBox::question(this, tr("是否群发"), tr("将修改指令群发到所有设备？"), QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    bool groupSend = (resp == QMessageBox::Yes);

    const QStringList targets = resolveUiActionTargets(groupSend);
    if (targets.isEmpty()) {
      if (groupSend) {
        if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(tr("[SSID] 群发失败或无匹配设备")); else appendLog(tr("[SSID] 群发失败或无匹配设备"));
      }
      return;
    }
    if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+WIFI"), QString::number(slot), targets, groupSend, QStringLiteral("ui-send-ssid"))) {
      return;
    }

    for (const QString& ip : targets) {
      const QString sfx = ip_uuid_suffix_.value(ip);
      const QString disp = sfx.isEmpty()? ip : sfx;
      const QString msg = tr("[SSID] 已请求发送到 %1 槽位=%2").arg(disp).arg(slot);
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    }
    if (groupSend) {
      const QString msg = tr("[SSID] 群发请求完成，目标数=%1").arg(targets.size());
      if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
    }
  } catch (...) {
    appendLog(QStringLiteral("[SSID] 发送异常"));
  }
}

qint64 AppWindow::writeSocketFrame(const QString& channel, const QByteArray& frame) {
  if (!sock_ || frame.isEmpty()) return -1;
  if (auto* archive = SessionArchive::instance()) archive->raw(QStringLiteral("sent"), channel, frame);
  const qint64 written = sock_->write(frame);
  if (written != frame.size()) {
    if (auto* archive = SessionArchive::instance()) {
      archive->error(QStringLiteral("socket write incomplete: channel=%1 requested=%2 written=%3 error=%4")
                         .arg(channel).arg(frame.size()).arg(written).arg(sock_->errorString()));
    }
  }
  return written;
}

void AppWindow::onReadyRead(){
  const QByteArray received = sock_->readAll();
  if (auto* archive = SessionArchive::instance()) {
    archive->raw(cloud_gateway_mode_ ? QStringLiteral("received") : QStringLiteral("received"),
                 cloud_gateway_mode_ ? QStringLiteral("cloud_gateway_to_ui") : QStringLiteral("backend_to_ui"), received);
  }
  rx_ += received;
  if (!socketMessagePumpScheduled_ && !processingSocketMessages_) {
    socketMessagePumpScheduled_ = true;
    QTimer::singleShot(0, this, &AppWindow::processPendingSocketMessages);
  }
}

void AppWindow::processPendingSocketMessages(){
  if (processingSocketMessages_) return;
  processingSocketMessages_ = true;
  socketMessagePumpScheduled_ = false;
  constexpr quint32 kMaxControlFrameBytes = 16u * 1024u * 1024u;
  const bool prioritizeUwbTraffic = singleUwbMeasureWait_.active || uwbAutoSessionActive_ || calibrationSessionActive_;
  const int maxMessagesPerPump = prioritizeUwbTraffic ? 256 : 128;
  const int maxPumpElapsedMs = prioritizeUwbTraffic ? 30 : 12;
  QElapsedTimer timer;
  timer.start();
  int processedMessages = 0;
  auto scheduleNextPump = [this]() {
    if (socketMessagePumpScheduled_ || rx_.size() < 4) return;
    socketMessagePumpScheduled_ = true;
    // Yield to paint/input events, then immediately continue.  A fixed 10 ms
    // delay per batch made a burst of wave events accumulate faster than the
    // UI could drain it when many sensors uploaded together.
    QTimer::singleShot(0, this, &AppWindow::processPendingSocketMessages);
  };
  while (rx_.size()>=4){
    if (processedMessages > 0 && (processedMessages >= maxMessagesPerPump || timer.elapsed() >= maxPumpElapsedMs)) {
      processingSocketMessages_ = false;
      scheduleNextPump();
      return;
    }
    quint32 n = (quint8)rx_[0]; n=(n<<8)|(quint8)rx_[1]; n=(n<<8)|(quint8)rx_[2]; n=(n<<8)|(quint8)rx_[3];
    if (n == 0 || n > kMaxControlFrameBytes) {
      const QByteArray headerSample = rx_.left(std::min<qsizetype>(16, rx_.size()));
      QString message = QStringLiteral("[control] 收到非法控制帧长度=%1，已丢弃当前缓冲").arg(n);
      if (!headerSample.isEmpty()) {
        message += QStringLiteral(" | HEX=%1").arg(QString::fromLatin1(headerSample.toHex(' ').toUpper()));
      }
      appendLog(message);
      rx_.clear();
      break;
    }
    if ((int)rx_.size() < 4+(int)n) break;
    QByteArray payload = rx_.mid(4, n); rx_.remove(0, 4+n);
    ++processedMessages;
    QJsonParseError err{}; QJsonDocument doc = QJsonDocument::fromJson(payload, &err);
    if (err.error != QJsonParseError::NoError){
      appendLog(QStringLiteral("JSON parse error: %1").arg(err.errorString()));
      continue;
    }
    if (!doc.isObject()) {
      appendLog(QStringLiteral("[control] 控制通道收到非对象 JSON 帧"));
      continue;
    }
    auto o = doc.object();
    if (!cloud_gateway_mode_) sendLocalBackendDeliveryAck(o);
    if (cloud_gateway_mode_ && o.contains(QStringLiteral("type"))) {
      const QString cloudType = o.value(QStringLiteral("type")).toString();
      if (cloudType == QStringLiteral("backend_message")) {
        if (o.value(QStringLiteral("requiresAck")).toBool(false)) {
          sendCloudDeliveryAck(o, o.value(QStringLiteral("deliveryHop")).toString(
            QStringLiteral("gateway_to_ui")));
        }
        const QJsonObject payloadObject = o.value(QStringLiteral("payload")).toObject();
        if (payloadObject.isEmpty()) {
          appendLog(QStringLiteral("[cloud] backend message payload is empty"));
          continue;
        }
        if (handleUwbCloudControlPayload(o, payloadObject)) {
          continue;
        }
        o = payloadObject;
      } else {
        bool consumed = false;
        handleCloudEnvelope(o, &consumed);
        if (consumed) continue;
      }
    }
    if (deviceSettingsPanel_) {
      deviceSettingsPanel_->setBackendConnected(sock_ && sock_->state() == QAbstractSocket::ConnectedState &&
          (!cloud_gateway_mode_ || cloud_gateway_logged_in_));
      deviceSettingsPanel_->handleMessage(o);
    }
    const QString kind = o.value("kind").toString();
    if (!projectRoot_.isEmpty() && (kind == "range" || kind == "range_batch" || kind == "coords")) continue;
    if (kind == QStringLiteral("range")) {
      const quint32 targetAddr = static_cast<quint32>(o.value(QStringLiteral("a")).toDouble());
      const quint32 selfAddr = static_cast<quint32>(o.value(QStringLiteral("b")).toDouble());
      const double distance = o.value(QStringLiteral("d")).toDouble();
      if (isAcceptableUwbDistance(distance)) {
        const double rawDistance = o.value(QStringLiteral("raw_d")).toDouble(distance);
        archiveUwbRawRange(selfAddr, targetAddr, rawDistance, distance, o.value(QStringLiteral("ch")).toInt(0),
                           static_cast<qint64>(o.value(QStringLiteral("ts")).toDouble()), QStringLiteral("cloud"));
        // 云端模式由 uwb-cloud-service 解算并返回 coords；这里不能再次喂本地
        // solver 或回发 range，否则同一条测距会进入云端两次。
      }
      continue;
    }
    if (kind == QStringLiteral("range_batch")) {
      const QJsonArray items = o.value(QStringLiteral("items")).toArray();
      for (const QJsonValue& value : items) {
        const QJsonObject item = value.toObject();
        const quint32 targetAddr = static_cast<quint32>(item.value(QStringLiteral("a")).toDouble());
        const quint32 selfAddr = static_cast<quint32>(item.value(QStringLiteral("b")).toDouble());
        const double distance = item.value(QStringLiteral("d")).toDouble();
        if (isAcceptableUwbDistance(distance)) {
          const double rawDistance = item.value(QStringLiteral("raw_d")).toDouble(distance);
          archiveUwbRawRange(selfAddr, targetAddr, rawDistance, distance, item.value(QStringLiteral("ch")).toInt(0),
                             static_cast<qint64>(item.value(QStringLiteral("ts")).toDouble()), QStringLiteral("cloud"));
          // 云端模式只展示云端返回的 coords，避免 range 重复进入云端/本地解算。
        }
      }
      continue;
    }
    if (kind == QStringLiteral("coords")) {
      feedUwbCoordinatesToView(o);
      continue;
    }
    if (kind == QStringLiteral("response")) {
      const QString id = o.value("id").toString();
      if (fusionReplyLoop_ && id == fusionRequestId_) {
        fusionReply_ = o;
        fusionReplyLoop_->quit();
        continue;
      }
      auto singleResponseIt = pendingSingleUwbCommandResponses_.find(id);
      if (singleResponseIt != pendingSingleUwbCommandResponses_.end()) {
        singleResponseIt->ready = true;
        singleResponseIt->ok = (o.value("status").toString() == QStringLiteral("ok"));
        singleResponseIt->receivedMs = QDateTime::currentMSecsSinceEpoch();
        if (!singleResponseIt->ok) {
          const QJsonObject error = o.value("error").toObject();
          singleResponseIt->errorMessage = error.value("code").toString().trimmed();
          if (singleResponseIt->errorMessage.isEmpty()) {
            singleResponseIt->errorMessage = QStringLiteral("backend 返回失败状态");
          }
        } else {
          singleResponseIt->errorMessage.clear();
        }
        if (uwbWaitLoop_) uwbWaitLoop_->quit();
      }
      auto pendingIt = pendingUwbHostControlRequests_.find(id);
      if (pendingIt != pendingUwbHostControlRequests_.end()) {
        const QString label = pendingIt.value();
        pendingUwbHostControlRequests_.erase(pendingIt);
        const QString status = o.value("status").toString();
        const QJsonObject result = o.value("result").toObject();
        const int successCount = result.value("count_success").toInt();
        const int failedCount = result.value("count_failed").toInt();
        const int totalCount = result.value("count_total").toInt();
        QString message;
        if (status != QStringLiteral("ok")) {
          message = QStringLiteral("[UWB] %1 请求失败，backend 未返回成功状态。")
            .arg(label);
        } else if (successCount <= 0) {
          message = QStringLiteral("[UWB] %1 未发送到任何旧版外部上位机兼容连接，count_success=0, count_failed=%2, count_total=%3")
            .arg(label)
            .arg(failedCount)
            .arg(totalCount);
        } else {
          message = QStringLiteral("[UWB] %1 已发送到 %2 个旧版外部上位机兼容连接，count_failed=%3, count_total=%4")
            .arg(label)
            .arg(successCount)
            .arg(failedCount)
            .arg(totalCount);
        }
        if (ui_.sys_status_texts_6) {
          ui_.sys_status_texts_6->append(QStringLiteral("[") + QDateTime::currentDateTime().toString("HH:mm:ss") + QStringLiteral("] ") + message);
        } else {
          appendLog(message);
        }
        continue;
      }
    }
    if (kind=="event"){
      const QString ev = o.value("event").toString();
      if ((ev=="sensors_count_changed" || ev=="imu_sample" || ev=="imu_status" ||
           ev=="sensor_status" || ev=="status_line" || ev=="sensor_uuid" ||
           ev=="ota_state" || ev=="ota_progress") && !acceptDeviceEvent(ev, o["data"].toObject())) continue;
      if(ev=="sensors_count_changed") {
        const auto d=o["data"].toObject();const auto ip=d["ip"].toString(),session=d["session_id"].toString();
        const bool online=d["state"].toString()=="connected";
        if(online || fastSessions_.value(ip).isEmpty() || fastSessions_.value(ip)==session){
          if(online)fastSessions_[ip]=session;else fastSessions_.remove(ip);
          fastCapable_.remove(ip);
          if(fastParticipants_.contains(ip)){uwbAutoCancelled_=true;if(uwbWaitLoop_)uwbWaitLoop_->quit();}
        }
      }
      const qint64 rangeReceivedMs = (ev=="uwb_result" || ev=="uwb_fast") ? navigationNow() : 0;
      if (uwbViewDebugEnabled_ && (ev == "uwb_result" || ev == "uwb_fast" || ev == "uwb_measure_feedback"))
        tracePosition("backend_event", {{"type", ev}, {"data", o["data"]}});
      if(ev=="uwb_fast") {
        const auto d=o["data"].toObject();const auto ip=d["ip"].toString(),session=d["session_id"].toString();
        if(fastReceive_ && fastParticipants_.contains(ip) && projectAllows(ip) && lastSensors_.contains(ip) &&
           d["epoch"].toString()==projectEpoch_ && !session.isEmpty() && fastSessions_.value(ip,session)==session)
          fastReceive_(d, rangeReceivedMs);
        continue;
      }
      if(!fastParticipants_.isEmpty() && (ev=="uwb_measure_feedback" || ev=="uwb_result"))continue;
      if (ev=="backend_ready"){ appendLog("backend_ready"); continue; }
      if (ev=="cpu_drift_status"){
        const QJsonObject data = o.value(QStringLiteral("data")).toObject();
        const QString ip = normalizeDeviceKey(data.value(QStringLiteral("ip")).toString());
        const QString display = choosePreferredUuidLogText(
          ip_uuid_display_.value(ip),
          data.value(QStringLiteral("uuid_suffix")).toString(),
          data.value(QStringLiteral("uuid_display")).toString());
        const QString device = display.isEmpty() ? ip : display;
        const QJsonObject uwb = data.value(QStringLiteral("uwb")).toObject();
        const QJsonObject rmt = data.value(QStringLiteral("rmt")).toObject();
        QStringList lines;
        lines << QStringLiteral("[CDRF] %1 | version=%2 total_length=%3 mode=%4 preferred=%5 UWB-RMT=%6 ppm captured_at_us=%7")
          .arg(device)
          .arg(data.value(QStringLiteral("version")).toInt())
          .arg(data.value(QStringLiteral("total_length")).toInt())
          .arg(data.value(QStringLiteral("mode_name")).toString())
          .arg(data.value(QStringLiteral("preferred_source_name")).toString())
          .arg(QString::number(data.value(QStringLiteral("uwb_minus_rmt_ppm")).toDouble(), 'f', 6))
          .arg(data.value(QStringLiteral("captured_at_us")).toString());
        const auto appendChain = [&lines](const QString& name, const QJsonObject& chain) {
          lines << QStringLiteral("  %1: valid=%2 stale=%3 received=%4 calculated=%5 window=%6 history=%7 raw=%8 ppm filtered=%9 ppm")
            .arg(name)
            .arg(chain.value(QStringLiteral("valid")).toBool() ? 1 : 0)
            .arg(chain.value(QStringLiteral("stale")).toBool() ? 1 : 0)
            .arg(chain.value(QStringLiteral("received_sample_count")).toInt())
            .arg(chain.value(QStringLiteral("calculated_count")).toInt())
            .arg(chain.value(QStringLiteral("window_count")).toInt())
            .arg(chain.value(QStringLiteral("history_count")).toInt())
            .arg(QString::number(chain.value(QStringLiteral("latest_raw_drift_ppm")).toDouble(), 'f', 6))
            .arg(QString::number(chain.value(QStringLiteral("latest_filtered_drift_ppm")).toDouble(), 'f', 6));
          const QJsonArray history = chain.value(QStringLiteral("history")).toArray();
          for (const QJsonValue& value : history) {
            const QJsonObject item = value.toObject();
            const QJsonObject sample = item.value(QStringLiteral("current_sample")).toObject();
            lines << QStringLiteral("    #%1 epoch=%2 raw=%3 filtered=%4 offset=%5 us calculated_at=%6")
              .arg(item.value(QStringLiteral("calculation_index")).toInt())
              .arg(item.value(QStringLiteral("epoch")).toInt())
              .arg(QString::number(item.value(QStringLiteral("raw_drift_ppm")).toDouble(), 'f', 6))
              .arg(QString::number(item.value(QStringLiteral("filtered_drift_ppm")).toDouble(), 'f', 6))
              .arg(sample.value(QStringLiteral("offset_us")).toString())
              .arg(item.value(QStringLiteral("calculated_at_us")).toString());
          }
        };
        appendChain(QStringLiteral("UWB"), uwb);
        appendChain(QStringLiteral("RMT"), rmt);
        const QString text = lines.join(QLatin1Char('\n'));
        if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(text);
        else appendLog(text);
        continue;
      }
      if (ev=="gps_time_offset"){
        const auto data = o.value("data").toObject();
        const QString text = data.value("text").toString();
        if (!text.isEmpty()){
          const QString line = "[" + QDateTime::currentDateTime().toString("HH:mm:ss") + "] " + text;
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(line);
          else appendLog(text);
        }
        continue;
      }
      if (ev == "imu_status" || ev == "imu_sample") {
        const auto data = o.value("data").toObject();
        const auto ip = data.value("ip").toString();
        const auto key = tunnelKeysByIp_.value(ip);
        if (ip.isEmpty() || tunnelOnlineIps_.value(key) != ip || tunnelKeyForIp(ip) != key ||
            tunnelDevices_.value(key).role != TunnelRole::Robot) continue;
        auto& state = robotImu_[key];
        if (ev == "imu_sample") {
          state.sample = data;
          state.received = navigationNow();
          auto nav = navigation_.find(key);
          if (nav != navigation_.end() && !tunnelConflictingKeys_.contains(key) && projectAllows(ip) &&
              !tunnelOtaBusy(key) && !tunnelUuidUpdates_.contains(ip) &&
              (nav->active() || (!state.deadline && state.hz == nav->rate)))
            nav->sample(data, state.received);
          if (state.hz == 0) state.hz = -1;
        } else {
          const int hz = data.value("hz").toInt(-1);
          const int status = data.value("status").toInt(-1);
          // Legacy firmware rejects the range bit as an unsupported sample rate.
          // Retry once only on IMU_INVALID, never on timeouts or hardware errors.
          if (state.deadline && state.wideRequest && status==1 && state.pendingHz>0) {
            const int requested=state.pendingHz;
            state.deadline=0;
            requestImu(key,requested,false);
            continue;
          }
          if (state.deadline && status == 0 && hz != state.pendingHz) continue;
          const bool stopped = state.deadline && state.pendingHz == 0 && status == 0 && hz == 0;
          state.deadline = 0;
          state.hz = hz;
          const QStringList errors{QString(),tr("参数错误"),tr("传感器故障"),tr("资源不足")};
          state.error = errors.value(status,tr("未知错误"));
          if (stopped) { stopNavigation(key); continue; }
          auto nav = navigation_.find(key);
          if (nav != navigation_.end() && (hz != nav->rate || !state.error.isEmpty())) {
            nav->interrupt(state.error.isEmpty() ? tr("IMU 停止或频率变化") : state.error, navigationNow());
          }
        }
        continue;
      }
      if (ev == QStringLiteral("ir_wakeup_result")) {
        const QJsonObject data = o.value(QStringLiteral("data")).toObject();
        const QString text = data.value(QStringLiteral("message")).toString();
        // Device events carry no request ID and cannot confirm any particular batch.
        const QString eventLine = QStringLiteral("[IRWK] %1 | %2").arg(data.value("ip").toString(), text);
        if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(eventLine); else appendLog(eventLine);
        if (data.value(QStringLiteral("success")).toBool()) {
          /* Re-read STS3 after the device ACK. Do not show the requested value
           * as a status snapshot before the device has actually applied it. */
          const QString ip = data.value(QStringLiteral("ip")).toString();
          if (!ip.isEmpty()) sendJson(QJsonObject{
              {"kind", "request"}, {"id", "ui-ir-wakeup-status"}, {"action", "control_sensor_collection"},
              {"params", QJsonObject{{"action", "request_status"}, {"targets", QJsonArray{ip}}}}});
        }
        continue;
      }
      if (ev == QStringLiteral("slpc_result")) {
        const QJsonObject data = o.value(QStringLiteral("data")).toObject();
        const QString ip = normalizeDeviceKey(data.value(QStringLiteral("ip")).toString());
        QString display = data.value(QStringLiteral("uuid_suffix")).toString().trimmed();
        if (display.isEmpty()) display = ip;
        const QString message = data.value(QStringLiteral("message")).toString();
        const QString line = QStringLiteral("[SLPC] %1 | %2")
          .arg(display, message.isEmpty() ? data.value(QStringLiteral("state")).toString() : message);
        if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(line); else appendLog(line);
        continue;
      }
      if (ev=="sync_test_sample"){
        const auto data = o.value("data").toObject();
        const qint64 source = data.value("last_sync_source").toVariant().toLongLong();
        QString sourceName;
        switch (source) {
          case 0: sourceName = QStringLiteral("无有效授时"); break;
          case 1: sourceName = QStringLiteral("UWB"); break;
          case 2: sourceName = QStringLiteral("GPS"); break;
          case 3: sourceName = QStringLiteral("RMT/PPS"); break;
          default: sourceName = QStringLiteral("未知(%1)").arg(source); break;
        }
        appendSyncTestSample(data, sourceName);
        continue;
      }
      if (ev=="uwb_calibration_result"){
        if (fusionSampling_) continue; // Fusion consumes the correlated response with fractional coordinates.
        const auto data = o.value("data").toObject();
        const int channel = data.value(QStringLiteral("channel")).toInt();
        const int coordMeters = data.value(QStringLiteral("coord_meters")).toInt(-1);
        const int sampleCount = data.value(QStringLiteral("sample_count")).toInt();
        const int receivedSampleCount = data.value(QStringLiteral("received_sample_count")).toInt(sampleCount);
        const QString uuid6 = normalizeUuid6(data.value(QStringLiteral("uuid6")).toString());
        const double averageMeters = data.value(QStringLiteral("average_meters")).toDouble();
        const double offsetMeters = data.value(QStringLiteral("offset_meters")).toDouble();
        const double finalDistance = data.contains(QStringLiteral("final_dis"))
          ? data.value(QStringLiteral("final_dis")).toDouble(averageMeters + offsetMeters)
          : averageMeters + offsetMeters;
        const QString updatedAt = data.value(QStringLiteral("updated_at")).toString();
        if (coordMeters >= 0) {
          calibrationUwb2ResultsByCoord_[coordMeters] = averageMeters;
          calibrationBackendResultsByKey_[QStringLiteral("%1:%2").arg(channel).arg(coordMeters)] = data;
        }

        ensureCalibrationUwb2FeedbackDialog();
        auto* table = calibrationUwb2FeedbackTable_.data();
        if (table && coordMeters >= 0) {
          int tableRow = -1;
          for (int row = 0; row < table->rowCount(); ++row) {
            const int rowChannel = table->item(row, 0) ? table->item(row, 0)->text().toInt() : -1;
            const int rowCoord = table->item(row, 1) ? table->item(row, 1)->text().remove(QStringLiteral("m")).toInt() : -1;
            if (rowChannel == channel && rowCoord == coordMeters) {
              tableRow = row;
              break;
            }
          }
          if (tableRow < 0) {
            tableRow = table->rowCount();
            table->insertRow(tableRow);
          }
          const QStringList cells{
            QString::number(channel),
            QStringLiteral("%1m").arg(coordMeters),
            uuid6,
            sampleCount == receivedSampleCount
              ? QString::number(sampleCount)
              : QStringLiteral("%1/%2").arg(receivedSampleCount).arg(sampleCount),
            QStringLiteral("%1m").arg(QString::number(averageMeters, 'f', 6)),
            QStringLiteral("%1m").arg(QString::number(offsetMeters, 'f', 6)),
            QStringLiteral("%1m").arg(QString::number(finalDistance, 'f', 6)),
            updatedAt
          };
          for (int column = 0; column < table->columnCount() && column < cells.size(); ++column) {
            if (!table->item(tableRow, column)) table->setItem(tableRow, column, new QTableWidgetItem());
            table->item(tableRow, column)->setText(cells[column]);
          }
        }
        appendCalibrationUwb2Feedback(QStringLiteral("[%1] backend标定更新：通道=%2 距离点=%3m 样本=%4 平均=%5m offset=%6m")
          .arg(QDateTime::currentDateTime().toString("HH:mm:ss"))
          .arg(channel)
          .arg(coordMeters)
          .arg(sampleCount)
          .arg(QString::number(averageMeters, 'f', 6))
          .arg(QString::number(offsetMeters, 'f', 6)));
        continue;
      }
      if (ev=="uwb_status"){
        const auto data = o.value("data").toObject();
        const QString cmd = data.value("cmd").toString();
        QString text = data.value("text").toString();
        if (text.isEmpty()) {
          const QString device = data.value("device").toString();
          const QString ack = data.value("ack").toString();
          const int deviceCount = data.value("device_count").toInt();
          const int coordMeters = data.value("coord_meters").toInt(-1);
          const double distanceMeters = data.value("distance_meters").toDouble();
          if (cmd == QStringLiteral("UWB2")) {
            text = QStringLiteral("[UWB2] %1 -> coord=%2m distance=%3m")
              .arg(device.isEmpty() ? data.value("ip").toString() : device)
              .arg(coordMeters)
              .arg(QString::number(distanceMeters, 'f', 6));
          } else if (cmd == QStringLiteral("CHAN")) {
            text = QStringLiteral("[CHAN] %1 -> HEX=%2")
              .arg(device.isEmpty() ? data.value("ip").toString() : device)
              .arg(data.value("hex").toString());
          } else {
            text = QStringLiteral("[UWB0] %1 -> ack=%2 device_count=%3")
              .arg(device.isEmpty() ? data.value("ip").toString() : device)
              .arg(ack)
              .arg(deviceCount);
          }
        }
        const QString hexText = data.value("hex").toString();
        const QString line = QStringLiteral("[") + QDateTime::currentDateTime().toString("HH:mm:ss") + QStringLiteral("] ") + text;
        if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(line);
        else appendLog(text);
        if (!hexText.isEmpty()) {
          const QString hexLine = QStringLiteral("[") + QDateTime::currentDateTime().toString("HH:mm:ss")
            + QStringLiteral("] [UWB_ACK] HEX -> ") + hexText;
          if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(hexLine);
          else appendLog(QStringLiteral("[UWB_ACK] HEX -> ") + hexText);
        }
        if (calibrationSessionActive_) {
          if (cmd == QStringLiteral("UWB2")) {
            const int coordMeters = data.value("coord_meters").toInt(-1);
            const double distanceMeters = data.value("distance_meters").toDouble();
            if (coordMeters >= 0) {
              calibrationUwb2ResultsByCoord_[coordMeters] = distanceMeters;
            }
            if (!calibrationUwb2BatchReported_ && !calibrationExpectedCoords_.isEmpty()) {
              bool allReceived = true;
              for (int expectedCoord : calibrationExpectedCoords_) {
                if (!calibrationUwb2ResultsByCoord_.contains(expectedCoord)) {
                  allReceived = false;
                  break;
                }
              }
              if (allReceived) {
                calibrationUwb2BatchReported_ = true;
                if (ui_.sys_status_texts_6) {
                  ui_.sys_status_texts_6->append(QStringLiteral("[CAL] [%1] 已收齐本轮标定结果，共 %2 项；最终汇总将在全部通道完成后统一弹出。")
                    .arg(QDateTime::currentDateTime().toString("HH:mm:ss"))
                    .arg(calibrationExpectedCoords_.size()));
                }
                QList<int> orderedCoords = calibrationExpectedCoords_.values();
                std::sort(orderedCoords.begin(), orderedCoords.end());
                for (int orderedCoord : orderedCoords) {
                  if (ui_.sys_status_texts_6) {
                    ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 本轮结果 -> 坐标=%1m，距离=%2m")
                      .arg(orderedCoord)
                      .arg(QString::number(calibrationUwb2ResultsByCoord_.value(orderedCoord), 'f', 6)));
                  }
                }
                if (!hexText.isEmpty() && ui_.sys_status_texts_6) {
                  ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 本轮最后一包 HEX -> %1").arg(hexText));
                }
              }
            }
          }
        }
        if (cmd.isEmpty() || cmd == QStringLiteral("UWB0")) {
          calibrationAckReceived_ = true;
          calibrationAckDeviceCount_ = data.value("device_count").toInt(-1);
          calibrationAckText_ = text;
          calibrationAckHex_ = hexText;
          if (calibrationAckWaitLoop_) calibrationAckWaitLoop_->quit();
        }
        const QString normalizedHex = normalizeHexCompact(hexText);
        const bool isCalibrationChannelEcho = (!calibrationChannelAckExpectedHex_.isEmpty())
          && ((cmd.compare(QStringLiteral("CHAN"), Qt::CaseInsensitive) == 0)
              || (!normalizedHex.isEmpty() && normalizedHex == calibrationChannelAckExpectedHex_)
              || text.contains(QStringLiteral("CHAN"), Qt::CaseInsensitive));
        if (isCalibrationChannelEcho) {
          calibrationChannelAckReceived_ = true;
          calibrationChannelAckText_ = text;
          calibrationChannelAckHex_ = hexText;
          if (calibrationChannelAckWaitLoop_) calibrationChannelAckWaitLoop_->quit();
        }
        continue;
      }
      if (ev=="uwb_measure_feedback"){
        const auto data = o.value("data").toObject();
        const QString text = data.value("text").toString();
        const QString feedbackCmd = data.value("cmd").toString().trimmed().toUpper();
        const bool suppressAutoEndLog =
          feedbackCmd == QStringLiteral("END0") && (uwbAutoSessionActive_ || calibrationSessionActive_);
        if (!text.isEmpty() && !suppressAutoEndLog){
          const QString line = QStringLiteral("[") + QDateTime::currentDateTime().toString("HH:mm:ss") + QStringLiteral("] ") + text;
          if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(line);
          else appendLog(text);
        }
        handleSingleUwbMeasureFeedback(data);
        handleAutoUwbMeasureFeedback(data);
        continue;
      }
      if (ev=="sd_upload_log"){
        const auto data = o.value(QStringLiteral("data")).toObject();
        QString text = data.value(QStringLiteral("text")).toString().trimmed();
        if (text.isEmpty()) {
          const QString phase = data.value(QStringLiteral("phase")).toString();
          const QString ip = data.value(QStringLiteral("ip")).toString();
          text = QStringLiteral("[SD][%1]%2").arg(phase, ip.isEmpty() ? QString() : QStringLiteral(" ip=%1").arg(ip));
        }
        // SD diagnostics are deliberately written to the main UI log without
        // status-line debounce or the droppable status-line queue.  A missing
        // phase transition is exactly what is needed to locate a stalled upload.
        if (!text.isEmpty()) {
          appendLog(text);
          if (ui_.sys_status_texts_3) {
            enqueueStatusLineForUi(QStringLiteral("[%1] %2")
              .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")), text));
          }
        }
        continue;
      }
      if (ev=="sd_upload_error"){
        const auto data = o.value(QStringLiteral("data")).toObject();
        const QString ip = data.value(QStringLiteral("ip")).toString();
        const quint32 transferId = static_cast<quint32>(data.value(QStringLiteral("transfer_id")).toDouble());
        const quint32 code = static_cast<quint32>(data.value(QStringLiteral("code")).toDouble());
        const QString detail = data.value(QStringLiteral("detail")).toString();
        QString line = QStringLiteral("[SD][ERROR_RX] ip=%1 transfer_id=0x%2 code=%3")
          .arg(ip)
          .arg(QString::number(transferId, 16).toUpper().rightJustified(8, QLatin1Char('0')))
          .arg(code);
        if (!detail.isEmpty()) line += QStringLiteral(" detail=") + detail;
        appendLog(line);
        if (ui_.sys_status_texts_3) {
          enqueueStatusLineForUi(QStringLiteral("[%1] %2")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")), line));
        }
        continue;
      }
      if (ev=="status_line"){
        const auto data = o.value("data").toObject();
        const QString text = data.value("text").toString();
        updateTunnelVersion(normalizeDeviceKey(data.value("ip").toString()), data.value("firmware_version").toString());
        if (text.startsWith(QStringLiteral("[ADJ]"))) appendWaveDebug(QStringLiteral("BACKEND %1").arg(text));
        if (!text.isEmpty()){
          // IR synchronization uses the legacy human-readable form instead
          // of the structured sync_test_sample event. Normalize wrapped log
          // lines first, then feed the same CSV grouping path as UWB.
          QString irSyncText = text;
          irSyncText.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
          const QRegularExpression irSyncPattern(
            QStringLiteral("\\[SYNC\\s+TEST\\s+([0-9A-Fa-f]{6})\\s*\\|\\s*本地时间\\s*=\\s*(-?\\d+)\\s*us\\s*\\|\\s*偏移\\s*=\\s*(-?\\d+)\\s*us\\s*\\|\\s*校(?:正)?时间\\s*=\\s*(-?\\d+)\\s*us\\s*\\|\\s*最近授时\\s*=\\s*([^|]*)\\|\\s*最近授时时间\\s*=\\s*(-?\\d+)\\s*us"));
          const QRegularExpressionMatch irMatch = irSyncPattern.match(irSyncText);
          if (irMatch.hasMatch()) {
            const qint64 correctedTimeUs = irMatch.captured(5).toLongLong();
            QJsonObject irData;
            irData.insert(QStringLiteral("uuid6"), irMatch.captured(1));
            irData.insert(QStringLiteral("device"), irMatch.captured(1));
            irData.insert(QStringLiteral("device_time_us"), irMatch.captured(2));
            irData.insert(QStringLiteral("time_offset_us"), irMatch.captured(3));
            irData.insert(QStringLiteral("corrected_time_us"), irMatch.captured(4));
            irData.insert(QStringLiteral("last_sync_time_us"), irMatch.captured(6));
            irData.insert(QStringLiteral("sample_group_second"), QString::number(correctedTimeUs / 1000000LL));
            // Keep IR as the source marker in the same "最近授时" column so
            // IR and UWB records can be distinguished in one CSV file.
            appendSyncTestSample(irData, QStringLiteral("IR"));
          }
          const bool parsedStaStatus = updatePositionStatusCacheFromStatusLine(text);
          // 屏蔽数据帧统计类日志在 UI 显示（仍由后端记录到文件）
          if (text.startsWith("[DAT24]") || text.startsWith("[DAT16/18]")){
            continue;
          }
          // UWB 测距结果由结构化事件 uwb_result 单独展示，避免重复打印
          if (text.startsWith(QStringLiteral("[UWB] 测距结果"))){
            continue;
          }
          if (!shouldDisplayStatusLine(text)) {
            if (parsedStaStatus) refreshHoveredPositionStatusTooltip();
            continue;
          }
          const QString displayText = formatBatteryLogLineWithPercent(text);
          if (ui_.sys_status_texts_3) enqueueStatusLineForUi("["+QDateTime::currentDateTime().toString("HH:mm:ss")+"] "+displayText);
          else appendLog(displayText);
          updateBatteryCacheFromLogLine(text);
          if (collectingParams_) collectParamLine(text);
          if (parsedStaStatus) refreshHoveredPositionStatusTooltip();
          if (otaDlg_) {
            // 尝试从文本中提取 IP（例如 "-> 192.168.x.x" 或 "to 192.168.x.x"）
            QRegularExpression re("\\b(\\d{1,3}(?:\\.\\d{1,3}){3})\\b");
            auto m = re.match(text);
            if (m.hasMatch()){
              const QString ip = m.captured(1);
              const QString disp = ip_uuid_suffix_.value(ip, ip);
              otaDlg_->ensureTarget(ip, disp);
              otaDlg_->appendNote(ip, text);
            } else {
              // 若无IP，尝试匹配 6 位大写十六进制 UUID 后缀，并反查 IP
              QRegularExpression re6("\\b([0-9A-F]{6})\\b");
              auto m2 = re6.match(text);
              if (m2.hasMatch()){
                const QString u6 = m2.captured(1);
                QString ipByU6;
                for (auto it = ip_uuid_suffix_.constBegin(); it!=ip_uuid_suffix_.constEnd(); ++it){ if (it.value()==u6){ ipByU6 = it.key(); break; } }
                if (!ipByU6.isEmpty()){
                  otaDlg_->ensureTarget(ipByU6, u6);
                  otaDlg_->appendNote(ipByU6, text);
                }
              }
            }
          }
        }
        continue;
      }
      if (ev=="dat_frame_info"){ continue; }
      if (ev=="uwb_result"){
        const auto data = o.value("data").toObject();
        const QString ip = normalizeDeviceKey(data.value("ip").toString());
        const QString disp = ip_uuid_suffix_.value(ip, data.value("device").toString());
        const quint32 selfAddr = (quint32)data.value("self_addr").toDouble();
        const quint32 targetAddr = (quint32)data.value("target_addr").toDouble();
        if(!projectRoot_.isEmpty() && (!projectAllows(ip) || data["scope_epoch"].toString()!=projectEpoch_))continue;
        if(projectRoot_.isEmpty() && data.contains("scope_epoch") && data["scope_epoch"].toString()!=projectEpoch_)continue;
        const double distance = data.value("distance").toDouble();
        double finalDistance = data.contains(QStringLiteral("final_dis"))
            ? data.value(QStringLiteral("final_dis")).toDouble(distance)
            : distance;
        const auto raw = data.value(QStringLiteral("raw_distance"));
        const double rawDistance = raw.toDouble(distance);
        const int measureChannel = data.value("channel").toInt(0);
        QString peer;
        for(const auto& candidate:lastSensors_) {
          if(ip_uuid_suffix_.value(candidate).size()!=6 || ip_uuid_suffix_.value(candidate).right(4).toUInt(nullptr,16)!=(targetAddr&65535))continue;
          if(!peer.isEmpty()){peer.clear();break;}
          peer=candidate;
        }
        if(!projectRoot_.isEmpty() && (peer.isEmpty() || !projectAllows(peer) || peer==ip || ip_uuid_suffix_.value(ip).right(4).toUInt(nullptr,16)!=(selfAddr&65535)))continue;
        auto detail=data;
        detail["source_uuid"]=tunnelKeyForIp(ip);detail["target_uuid"]=peer.isEmpty()?QString():tunnelKeyForIp(peer);
        detail["recorded_utc"]=QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        detail["calibration_version"]=property("workspaceCalibrationVersion").toString();
        if (!debugNetworkBatch_.isEmpty()) {
          detail["batch_id"]=debugNetworkBatch_;
          detail["round"]=debugMeasurementRound_;
        }
        QFile records(workRoot()+"/01_raw_data/range_events.jsonl");
        const auto bytes=QJsonDocument(detail).toJson(QJsonDocument::Compact)+'\n';
        if(!records.open(QIODevice::Append|QIODevice::WriteOnly) || records.write(bytes)!=bytes.size())appendLog(tr("测距明细归档失败，请检查工作区权限。"));
        if (fusionSampling_) {
          if (raw.isDouble() && isAcceptableUwbDistance(rawDistance) && measureChannel == fusionChannel_)
            cacheUwbResult(ip,targetAddr,rawDistance,static_cast<qint64>(data.value("backend_event_ms").toDouble()),QDateTime::currentMSecsSinceEpoch(),rangeReceivedMs);
          continue;
        }
        const qint64 backendEventMs = static_cast<qint64>(data.value("backend_event_ms").toDouble());
        const qint64 uiReceivedMs = QDateTime::currentMSecsSinceEpoch();
        const bool backendCalibrationMode = data.value(QStringLiteral("calibration_mode")).toBool(false);
        const bool samplingForCalibration = calibrationSessionActive_ || backendCalibrationMode;
        const bool waitingForUwbResult = singleUwbMeasureWait_.active || uwbAutoSessionActive_ || calibrationSessionActive_;
        if (!samplingForCalibration || waitingForUwbResult) {
          cacheUwbResult(ip, targetAddr, finalDistance, backendEventMs, uiReceivedMs, rangeReceivedMs);
        }
        if (isAcceptableUwbDistance(finalDistance)) {
          archiveUwbRawRange(selfAddr, targetAddr, rawDistance, finalDistance, measureChannel, backendEventMs,
                             QStringLiteral("sensor"), ip);
        }
        if (!cloud_gateway_mode_ && !samplingForCalibration && isAcceptableUwbDistance(finalDistance)) {
          feedUwbRangeToView(selfAddr, targetAddr, finalDistance, backendEventMs,
                             static_cast<quint32>(qMax(measureChannel, 0)));
        }

        const QString line = QStringLiteral("[UWB] 解析结果 -> %1 | self=0x%2 target=0x%3 distance=%4 channel=%5%6")
            .arg(disp.isEmpty() ? ip : disp)
            .arg(QString::number(selfAddr, 16).toUpper().rightJustified(6, QLatin1Char('0')))
            .arg(QString::number(targetAddr, 16).toUpper().rightJustified(6, QLatin1Char('0')))
            .arg(QString::number(finalDistance, 'f', 6))
            .arg(measureChannel)
            .arg(samplingForCalibration ? QStringLiteral(" calibration_mode") : QString());
        if (false) QTimer::singleShot(0, this, [this, line]() {
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append("["+QDateTime::currentDateTime().toString("HH:mm:ss")+"] "+line);
          else appendLog(line);
        });
        if (calibrationSessionActive_) {
          QString invalidReason;
          if (!isAcceptableUwbDistance(rawDistance, &invalidReason)) {
            const QString invalidLine = QStringLiteral("[CAL] 已过滤异常测距结果：%1 | self=0x%2 target=0x%3")
              .arg(invalidReason)
              .arg(QString::number(selfAddr, 16).toUpper().rightJustified(6, QLatin1Char('0')))
              .arg(QString::number(targetAddr, 16).toUpper().rightJustified(6, QLatin1Char('0')));
            if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(invalidLine);
            else appendLog(invalidLine);
            continue;
          }
          quint32 anchorAddr = 0;
          const bool anchorOk = parseUuidAddr24(calibrationAnchorUuid_, &anchorAddr);
          int coordMeters = -1;
          if (anchorOk) {
            if (selfAddr == anchorAddr) {
              const auto coordIt = calibrationCoordByTargetAddr_.constFind(targetAddr);
              if (coordIt != calibrationCoordByTargetAddr_.constEnd()) coordMeters = coordIt.value();
            } else if (targetAddr == anchorAddr) {
              const auto coordIt = calibrationCoordByTargetAddr_.constFind(selfAddr);
              if (coordIt != calibrationCoordByTargetAddr_.constEnd()) coordMeters = coordIt.value();
            }
          }
          if (coordMeters >= 0) {
            if (coordMeters >= 3 && coordMeters <= 21 && (coordMeters % 3) == 0) {
              const QString uuid6 = calibrationUuidByCoord_.value(coordMeters);
              archiveCalibrationMeasurement(calibrationSamplesByCoord_.value(coordMeters).size() + 1,
                                            uuid6,
                                            rawDistance,
                                            static_cast<double>(coordMeters));
            }
            auto& samples = calibrationSamplesByCoord_[coordMeters];
            if (samples.size() < 5) {
              samples.push_back(rawDistance);
              if (samples.size() >= 3) {
                QJsonArray sampleArray;
                for (double sample : samples) sampleArray.append(sample);
                QJsonObject params;
                params.insert(QStringLiteral("channel"), measureChannel);
                params.insert(QStringLiteral("coord_meters"), coordMeters);
                params.insert(QStringLiteral("uuid6"), calibrationUuidByCoord_.value(coordMeters));
                params.insert(QStringLiteral("samples"), sampleArray);
                QJsonObject req;
                req.insert(QStringLiteral("kind"), QStringLiteral("request"));
                req.insert(QStringLiteral("id"), QStringLiteral("ui-uwb-cal-%1-%2-%3")
                  .arg(measureChannel)
                  .arg(coordMeters)
                  .arg(samples.size()));
                req.insert(QStringLiteral("action"), QStringLiteral("uwb_calibration_update"));
                req.insert(QStringLiteral("params"), params);
                sendJson(req);
              }
            }
            if (!calibrationMeasureEndSent_ && calibrationMeasurementsComplete()) {
              scheduleCalibrationMeasureEnd(100);
            }
          }
        }
        continue;
      }
      if (ev=="ota_state"){
        const auto data = o.value("data").toObject();
        const QString ip = normalizeDeviceKey(data.value("ip").toString());
        const QString state = data.value("state").toString();
        const QString message = data.value("message").toString();
        if (!otaActiveBatchTargets_.contains(ip)) continue;
        const auto key = uploadIdentities_.value(ip);
        if (key.isEmpty() || tunnelOtaUuidsByIp_.value(ip) != key || tunnelOtaPhases_.value(key) != "uploading") continue;
        const auto session = data["session_id"].toString();
        if (!session.isEmpty() && !otaUploadSession_.value(key).isEmpty() && session != otaUploadSession_.value(key)) continue;
        if (state == QStringLiteral("device_finished") || state == QStringLiteral("legacy_finish_sent")) {
          const bool confirmed = state == QStringLiteral("device_finished");
          const auto description = confirmed ? tr("已上传，待烧录 · 槽位 %1").arg(otaUploadSlot_)
                                             : tr("结束包已发送，设备写入未确认 · 槽位 %1").arg(otaUploadSlot_);
          if (confirmed) stagedSlot_[key] = otaUploadSlot_;
          setTunnelOtaState(ip, confirmed ? QStringLiteral("staged") : QStringLiteral("unconfirmed"), description);
          if (otaUploadTrackingActive_ && otaUploadTargets_.contains(ip) && !otaUploadCompletedTargets_.contains(ip)) {
            otaUploadCompletedTargets_.insert(ip);
            if (otaDlg_) otaDlg_->setStaged(ip, confirmed);
            otaActiveBatchTargets_.removeAll(ip);
            refreshOtaOverallProgress();
            if (!otaPendingBatchTargets_.isEmpty()) startNextOtaUploadBatch();
            else if (otaActiveBatchTargets_.isEmpty()) {
              QTimer::singleShot(0, this, &AppWindow::maybePromptOtaFlashAfterUpload);
            }
          }
        } else if (state == QStringLiteral("upload_timeout") || state == "upload_failed") {
          setTunnelOtaState(ip, QStringLiteral("failed"), message);
          otaActiveBatchTargets_.removeAll(ip);
          if (!otaPendingBatchTargets_.isEmpty()) startNextOtaUploadBatch();
        } else {
          setTunnelOtaState(ip, {}, message);
        }
        if (otaDlg_) otaDlg_->setStatus(ip, tunnelOtaMessages_.value(key, message));
        if (!message.isEmpty()) appendLog(QStringLiteral("[OTA] %1: %2").arg(ip, message));
        continue;
      }
      if (ev=="ota_error"){
        const auto data = o.value("data").toObject();
        const QString ip = normalizeDeviceKey(data.value("ip").toString());
        const int packet = data.value("packet_index").toInt(-1);
        const QString message = packet >= 0
          ? QStringLiteral("数据包 %1 发送失败").arg(packet)
          : QStringLiteral("OTA发送失败");
        if (!ip.isEmpty() && otaDlg_) otaDlg_->setStatus(ip, message);
        appendLog(QStringLiteral("[OTA] %1: %2").arg(ip, message));
        continue;
      }
      if (ev=="ota_progress"){
        const auto data = o.value("data").toObject();
        const QString ip = normalizeDeviceKey(data.value("ip").toString());
        const int idx = (int)data.value("packet_index").toDouble();
        const int total = (int)data.value("total_packets").toDouble();
        if (otaActiveBatchTargets_.contains(ip) && total > 0){
          if (otaDlg_) {
            otaDlg_->updateProgress(ip, idx, total);
            otaDlg_->setStatus(ip, idx >= total ? tr("等待完成回执") : tr("发送中"));
            refreshOtaOverallProgress();
          }
          const QString uuid = tunnelOtaUuidsByIp_.value(ip);
          if (tunnelOtaPhases_.value(uuid) == QStringLiteral("uploading")) {
            tunnelOtaWatchUntil_[uuid] = QDateTime::currentMSecsSinceEpoch() + 45000;
          }
          setTunnelOtaState(ip, {}, QStringLiteral("已发送 %1 / %2 包").arg(idx).arg(total));
        }
        continue;
      }
      if (ev=="device_stats"){
        const auto data = o.value("data").toObject();
        const auto arr = data.value("devices").toArray();
        QSet<QString> seenKeys;
        for (const auto& v : arr){
          const auto d = v.toObject();
          const QString ip = normalizeDeviceKey(d.value("ip").toString());
          const QString u6 = choosePreferredUuidDisplay(ip_uuid_suffix_.value(ip),
                                                       d.value("uuid_suffix").toString(),
                                                       d.value("uuid_display").toString());
          const QString since = d.value("connected_at").toString();
          const double dur = d.value("duration_sec").toDouble();
          const qint64 pkts = static_cast<qint64>(d.value("dat_packets").toDouble());
          const qint64 bytes = static_cast<qint64>(d.value("rx_bytes").toDouble());
          if (ip.isEmpty()) continue;

          if (!u6.isEmpty()) ip_uuid_suffix_.insert(ip, u6);
          const QString displayText = choosePreferredUuidLogText(ip_uuid_display_.value(ip),
                                                                 d.value("uuid_suffix").toString(),
                                                                 d.value("uuid_display").toString());
          if (!displayText.isEmpty()) ip_uuid_display_.insert(ip, displayText);
          auto& cached = upsertCachedDeviceStatsRow(ip, u6);
          const bool wasConnected = cached.connected;
          const QString stableKey = deviceStatsStableKey(ip, cached.uuid6);
          if (!stableKey.isEmpty()) seenKeys.insert(stableKey);
          cached.ip = ip;
          if (!u6.isEmpty()) cached.uuid6 = u6;
          if (!since.isEmpty()) cached.connectedAtText = since;
          else if (!wasConnected) cached.connectedAtText = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
          cached.onlineDurationSec = dur;
          cached.datPackets = pkts;
          cached.rxBytes = bytes;
          const qint64 batteryMv = static_cast<qint64>(d.value("battery_mv").toDouble(-1));
          if (batteryMv >= 0) cached.batteryMv = batteryMv;
          const double runtimeHours = d.value("estimated_runtime_hours").toDouble(-1.0);
          if (runtimeHours >= 0.0) cached.estimatedRuntimeHours = runtimeHours;
          cached.connected = true;
        }

        for (auto it = cachedDeviceStatsRows_.begin(); it != cachedDeviceStatsRows_.end(); ++it) {
          if (!seenKeys.contains(it.key())) it->connected = false;
        }

        scheduleDeviceStatsUiRefresh();
        continue;
      }
      if (ev=="sensor_battery"){
        const auto data = o.value("data").toObject();
        const QString ip = normalizeDeviceKey(data.value("ip").toString());
        const QString u6 = choosePreferredUuidDisplay(ip_uuid_suffix_.value(ip),
                        data.value("uuid_suffix").toString(),
                        data.value("uuid_display").toString());
        if (!ip.isEmpty() && !u6.isEmpty()) ip_uuid_suffix_.insert(ip, u6);
        if (!ip.isEmpty()) {
          const qint64 batteryMv = static_cast<qint64>(data.value("battery_mv").toDouble(-1));
          auto& cached = upsertCachedDeviceStatsRow(ip, u6);
          if (batteryMv >= 0) {
            latestBatteryMvByIp_.insert(ip, batteryMv);
            latestBatteryUpdatedMsByIp_.insert(ip, QDateTime::currentMSecsSinceEpoch());
            cached.batteryMv = batteryMv;
          }
          const double runtimeHours = data.value("estimated_runtime_hours").toDouble(-1.0);
          if (runtimeHours >= 0.0) cached.estimatedRuntimeHours = runtimeHours;
          if (cached.connectedAtText.isEmpty()) cached.connectedAtText = data.value("time").toString();
        }
        scheduleDeviceStatsUiRefresh();
        continue;
      }
      if (ev=="sensor_status"){
        const auto data = o.value("data").toObject();
        const QString ip = normalizeDeviceKey(data.value("ip").toString());
        const QString u6 = choosePreferredUuidDisplay(ip_uuid_suffix_.value(ip),
                        data.value("uuid_suffix").toString(),
                        data.value("uuid_display").toString());
        if (!ip.isEmpty() && !u6.isEmpty()) ip_uuid_suffix_.insert(ip, u6);
        updateTunnelVersion(ip, data.value("firmware_version").toString());
        const QString displayText = choosePreferredUuidLogText(ip_uuid_display_.value(ip),
                           data.value("uuid_suffix").toString(),
                           data.value("uuid_display").toString());
        if (!ip.isEmpty() && !displayText.isEmpty()) ip_uuid_display_.insert(ip, displayText);
        updatePositionStatusCache(data);
        appendSensorStatusCsvRow(data);

        const qint64 batteryMv = static_cast<qint64>(data.value("battery_mv").toDouble(-1));
        if (!ip.isEmpty() && batteryMv >= 0) {
          latestBatteryMvByIp_.insert(ip, batteryMv);
          latestBatteryUpdatedMsByIp_.insert(ip, QDateTime::currentMSecsSinceEpoch());
          auto& cached = upsertCachedDeviceStatsRow(ip, u6);
          cached.batteryMv = batteryMv;
          const double runtimeHours = data.value("estimated_runtime_hours").toDouble(-1.0);
          if (runtimeHours >= 0.0) cached.estimatedRuntimeHours = runtimeHours;
          if (cached.connectedAtText.isEmpty()) cached.connectedAtText = data.value("time").toString();
        }
        scheduleDeviceStatsUiRefresh();

        const QString disp = !u6.isEmpty() ? u6 : ip_uuid_suffix_.value(ip, ip);
        const QString line = QStringLiteral("[STA] %1 | battery_mv=%2 ads1220_pga=%3 tpl0401_gain=%4 tpl1401_gain=%5 tpl0401_offset=%6 tpl1401_offset=%7 sampling=%8 ntp=%9 pps=%10 uploading=%11 writing_sd=%12 sdcard_free_bytes=%13 startup_us=%14 last_pps_us=%15")
          .arg(disp)
          .arg(QString::number(static_cast<qint64>(data.value("battery_mv").toDouble())))
          .arg(QString::number(data.value("ads1220_pga_gain").toInt(data.value("gain").toInt())))
          .arg(QString::number(data.value("tpl0401_gain_wiper").toInt(-1)))
          .arg(QString::number(data.value("tpl1401_gain_position").toInt(-1)))
          .arg(QString::number(data.value("tpl0401_offset_wiper").toInt(-1)))
          .arg(QString::number(data.value("tpl1401_offset_position").toInt(-1)))
          .arg(QString::number(data.value("is_sampling").toInt()))
          .arg(QString::number(data.value("is_ntp").toInt()))
          .arg(QString::number(data.value("is_pps").toInt()))
          .arg(QString::number(data.value("is_uploading").toInt()))
          .arg(QString::number(data.value("is_writing_sdcard").toInt()))
          .arg(data.value("sdcard_free_bytes").toString())
          .arg(data.value("startup_time_us").toString())
          .arg(data.value("last_pps_time_us").toString());
        if (ui_.sys_status_texts_2 && ui_.sys_status_texts_2->isVisible()) ui_.sys_status_texts_2->append(line);
        // 在“设备状态”页面明确显示结构化解析结果，避免把命令 ACK 误认为状态包回传。
        if (data.contains(QStringLiteral("state_word"))) {
          QString stateWordHex = data.value(QStringLiteral("state_word_hex")).toString();
          if (stateWordHex.isEmpty()) {
            stateWordHex = QStringLiteral("0x%1")
              .arg(static_cast<quint32>(data.value(QStringLiteral("state_word")).toDouble()),
                   8, 16, QLatin1Char('0')).toUpper();
          }
          QStringList faultNames;
          if (data.value(QStringLiteral("fault_adc")).toBool()) faultNames << QStringLiteral("ADC");
          if (data.value(QStringLiteral("fault_sd")).toBool()) faultNames << QStringLiteral("SD");
          if (data.value(QStringLiteral("fault_uwb")).toBool()) faultNames << QStringLiteral("UWB");
          if (data.value(QStringLiteral("fault_ota")).toBool()) faultNames << QStringLiteral("OTA");

          const QString packetName = data.value(QStringLiteral("protocol")).toString(
            QStringLiteral("STA_STATE_WORD_V1"));
          const int frameBytes = data.value(QStringLiteral("frame_bytes")).toInt(23);
          const QString parsedSummary = QStringLiteral(
            "[状态包解析成功] %1 | %2（%3 字节） | 状态字=%4\n"
            "  生命周期=%5；采集=%6；网络=%7；时间同步=%8；存储=%9\n"
            "  OTA=%10；电源=%11；UWB=%12；输出：SD=%13，TCP=%14；故障：%15\n"
            "  电池=%16 mV；SD剩余=%17 字节")
            .arg(disp, packetName)
            .arg(frameBytes)
            .arg(stateWordHex)
            .arg(data.value(QStringLiteral("phase")).toString())
            .arg(data.value(QStringLiteral("acquisition")).toString())
            .arg(data.value(QStringLiteral("network")).toString())
            .arg(data.value(QStringLiteral("time_sync")).toString())
            .arg(data.value(QStringLiteral("storage")).toString())
            .arg(data.value(QStringLiteral("ota")).toString())
            .arg(data.value(QStringLiteral("power")).toString())
            .arg(data.value(QStringLiteral("uwb")).toString())
            .arg(data.value(QStringLiteral("output_sd")).toBool() ? QStringLiteral("开") : QStringLiteral("关"))
            .arg(data.value(QStringLiteral("output_tcp")).toBool() ? QStringLiteral("开") : QStringLiteral("关"))
            .arg(faultNames.isEmpty() ? QStringLiteral("无") : faultNames.join(QStringLiteral(",")))
            .arg(static_cast<qint64>(data.value(QStringLiteral("battery_mv")).toDouble()))
            .arg(data.value(QStringLiteral("sdcard_free_bytes")).toString());
          QString parsedDetails = parsedSummary;
           if (packetName == QStringLiteral("STATUS_PACKET_V1")) {
            parsedDetails += QStringLiteral(
              "\n  标识：ip=%1；uuid_full=%2；uuid_suffix=%3；time=%4"
              "\n  标志：sampling=%5；ntp=%6；pps=%7；uploading=%8；writing_sd=%9"
              "\n  电池：raw=%10；%11 mV；%12 V；percent=%13%%；runtime=%14"
              "\n  SD：free_bytes=%15"
              "\n  模拟前端：ADS1220 PGA=%16；TPL0401 增益=%17；TPL1401 增益=%18；"
              "TPL0401 偏置=%19；TPL1401 偏置=%20"
              "\n  时间戳：startup_us=%21；last_pps_us=%22"
              "\n  状态分解：phase=%23；acquisition=%24；network=%25；time_sync=%26；"
              "storage=%27；ota=%28；power=%29；uwb=%30"
              "\n  输出：sd=%31；tcp=%32；故障：adc=%33；sd=%34；uwb=%35；ota=%36")
              .arg(data.value(QStringLiteral("ip")).toString())
              .arg(data.value(QStringLiteral("uuid_full")).toString())
              .arg(data.value(QStringLiteral("uuid_suffix")).toString())
              .arg(data.value(QStringLiteral("time")).toString())
              .arg(data.value(QStringLiteral("is_sampling")).toBool() ? 1 : 0)
              .arg(data.value(QStringLiteral("is_ntp")).toBool() ? 1 : 0)
              .arg(data.value(QStringLiteral("is_pps")).toBool() ? 1 : 0)
              .arg(data.value(QStringLiteral("is_uploading")).toBool() ? 1 : 0)
              .arg(data.value(QStringLiteral("is_writing_sdcard")).toBool() ? 1 : 0)
              .arg(QString::number(static_cast<quint64>(data.value(QStringLiteral("battery_raw")).toDouble())))
              .arg(static_cast<qint64>(data.value(QStringLiteral("battery_mv")).toDouble()))
              .arg(QString::number(data.value(QStringLiteral("battery_voltage")).toDouble(), 'f', 3))
              .arg(data.value(QStringLiteral("battery_percent")).toInt())
              .arg(data.value(QStringLiteral("estimated_runtime_text")).toString())
              .arg(data.value(QStringLiteral("sdcard_free_bytes")).toString())
              .arg(data.value(QStringLiteral("ads1220_pga_gain")).toInt(-1))
              .arg(data.value(QStringLiteral("tpl0401_gain_wiper")).toInt(-1))
              .arg(data.value(QStringLiteral("tpl1401_gain_position")).toInt(-1))
              .arg(data.value(QStringLiteral("tpl0401_offset_wiper")).toInt(-1))
              .arg(data.value(QStringLiteral("tpl1401_offset_position")).toInt(-1))
              .arg(data.value(QStringLiteral("startup_time_us")).toString())
              .arg(data.value(QStringLiteral("last_pps_time_us")).toString())
              .arg(data.value(QStringLiteral("phase")).toString())
              .arg(data.value(QStringLiteral("acquisition")).toString())
              .arg(data.value(QStringLiteral("network")).toString())
              .arg(data.value(QStringLiteral("time_sync")).toString())
              .arg(data.value(QStringLiteral("storage")).toString())
              .arg(data.value(QStringLiteral("ota")).toString())
              .arg(data.value(QStringLiteral("power")).toString())
              .arg(data.value(QStringLiteral("uwb")).toString())
              .arg(data.value(QStringLiteral("output_sd")).toBool() ? 1 : 0)
              .arg(data.value(QStringLiteral("output_tcp")).toBool() ? 1 : 0)
              .arg(data.value(QStringLiteral("fault_adc")).toBool() ? 1 : 0)
              .arg(data.value(QStringLiteral("fault_sd")).toBool() ? 1 : 0)
              .arg(data.value(QStringLiteral("fault_uwb")).toBool() ? 1 : 0)
               .arg(data.value(QStringLiteral("fault_ota")).toBool() ? 1 : 0);
           } else if (packetName == QStringLiteral("STS3")) {
             const auto valueOrUnknown = [](const QJsonObject& object, const QString& key, const QString& fallback = QStringLiteral("未知")) {
               const QJsonValue value = object.value(key);
               QString text = value.toString();
               if (text.isEmpty() && value.isDouble()) text = value.toVariant().toString();
               return value.isUndefined() || value.isNull() || text.isEmpty() ? fallback : text;
             };
             parsedDetails += QStringLiteral(
               "\n  STS3：request_id=%1；valid_mask=0x%2；CRC=%3"
               "\n  UUID=%4；固件=%5"
               "\n  授时：%6，时间=%7"
               "\n  睡眠：阶段=%8；活动=%9；当前入睡=%10s；唤醒间隔=%11s；剩余=%12s"
               "\n  NVS：入睡=%13s；唤醒=%14s"
               "\n  SD：已用=%15；总容量=%16"
               "\n  有效组：UUID=%17 固件=%18 电池=%19 授时=%20 睡眠=%21 NVS=%22 SD=%23 增益=%24")
               .arg(data.value(QStringLiteral("request_id")).toVariant().toString())
               .arg(QString::number(static_cast<quint32>(data.value(QStringLiteral("valid_mask")).toDouble()), 16).toUpper().rightJustified(8, QLatin1Char('0')))
               .arg(valueOrUnknown(data, QStringLiteral("crc32")))
               .arg(valueOrUnknown(data, QStringLiteral("uuid_display"), data.value(QStringLiteral("uuid_full")).toString()))
               .arg(valueOrUnknown(data, QStringLiteral("firmware_version")))
               .arg(valueOrUnknown(data, QStringLiteral("last_sync_source_name")))
               .arg(valueOrUnknown(data, QStringLiteral("last_sync_time_us")))
               .arg(valueOrUnknown(data, QStringLiteral("sleep_phase_name")))
               .arg(valueOrUnknown(data, QStringLiteral("sleep_timer_active")))
               .arg(valueOrUnknown(data, QStringLiteral("sleep_after_s")))
               .arg(valueOrUnknown(data, QStringLiteral("wakeup_after_s")))
               .arg(valueOrUnknown(data, QStringLiteral("sleep_remaining_s")))
               .arg(valueOrUnknown(data, QStringLiteral("nvs_sleep_after_s")))
               .arg(valueOrUnknown(data, QStringLiteral("nvs_wakeup_after_s")))
               .arg(valueOrUnknown(data, QStringLiteral("sd_used_bytes")))
               .arg(valueOrUnknown(data, QStringLiteral("sd_total_bytes")))
               .arg(data.value(QStringLiteral("uuid_valid")).toBool() ? QStringLiteral("1") : QStringLiteral("0"))
               .arg(data.value(QStringLiteral("firmware_valid")).toBool() ? QStringLiteral("1") : QStringLiteral("0"))
               .arg(data.value(QStringLiteral("battery_valid")).toBool() ? QStringLiteral("1") : QStringLiteral("0"))
               .arg(data.value(QStringLiteral("sync_valid")).toBool() ? QStringLiteral("1") : QStringLiteral("0"))
               .arg(data.value(QStringLiteral("sleep_timer_valid")).toBool() ? QStringLiteral("1") : QStringLiteral("0"))
               .arg(data.value(QStringLiteral("nvs_sleep_valid")).toBool() ? QStringLiteral("1") : QStringLiteral("0"))
               .arg(data.value(QStringLiteral("sd_capacity_valid")).toBool() ? QStringLiteral("1") : QStringLiteral("0"))
               .arg(data.value(QStringLiteral("gains_valid")).toBool() ? QStringLiteral("1") : QStringLiteral("0"));
             parsedDetails += data.value(QStringLiteral("gps_status_valid")).toBool()
                 ? QStringLiteral("\n  GPS：%1；原因=%2；flags=%3")
                     .arg(valueOrUnknown(data, QStringLiteral("gps_state_name")))
                     .arg(valueOrUnknown(data, QStringLiteral("gps_reason_name")))
                     .arg(valueOrUnknown(data, QStringLiteral("gps_flags")))
                 : QStringLiteral("\n  GPS：当前状态包未提供有效状态");
             parsedDetails += data.value(QStringLiteral("time_source_filter_valid")).toBool()
                 ? QStringLiteral("\n  授时开关：NTP=%1，RMT=%2，UWB=%3，GPS=%4")
                     .arg(data.value("time_accept_ntp").toBool() ? QStringLiteral("开") : QStringLiteral("关"))
                     .arg(data.value("time_accept_rmt").toBool() ? QStringLiteral("开") : QStringLiteral("关"))
                     .arg(data.value("time_accept_uwb").toBool() ? QStringLiteral("开") : QStringLiteral("关"))
                     .arg(data.value("time_accept_gps").toBool() ? QStringLiteral("开") : QStringLiteral("关"))
                 : QStringLiteral("\n  授时开关：当前状态包未提供有效状态");
             parsedDetails += QStringLiteral("\n  RMT：%1").arg(
                 data.value("rmt_status_valid").toBool() ? data.value("rmt_state_name").toString() : QStringLiteral("—"));
           }
           if ((packetName == QStringLiteral("STATUS_PACKET_V1") ||
                packetName == QStringLiteral("STA_STATE_WORD_V1") ||
                packetName == QStringLiteral("STS3")) && ui_.sys_status_texts_3) {
            if (!statusPacketTextTable_) {
              QTextCursor cursor(ui_.sys_status_texts_3->document());
              cursor.movePosition(QTextCursor::End);
              cursor.insertBlock();
              QTextTableFormat format;
              format.setBorder(1.0);
              format.setCellPadding(3.0);
              format.setCellSpacing(0.0);
              statusPacketTextTable_ = cursor.insertTable(1, 19, format);
              // The row map belongs to this QTextDocument/table instance.  Do
              // not let a previous table's row numbers overwrite the header
              // when the status view is recreated.
              statusPacketTableRows_.clear();
              const QStringList headers = {
                QStringLiteral("设备"), QStringLiteral("生命周期"), QStringLiteral("采集"),
                QStringLiteral("网络"), QStringLiteral("时间同步"), QStringLiteral("存储"),
                QStringLiteral("OTA"), QStringLiteral("电源"), QStringLiteral("UWB"),
                QStringLiteral("输出"), QStringLiteral("故障"), QStringLiteral("电池"),
                QStringLiteral("SD剩余"), QStringLiteral("ADS1220 PGA"),
                QStringLiteral("TPL0401 增益"), QStringLiteral("TPL0401 偏置"),
                QStringLiteral("TPL1401 增益"), QStringLiteral("TPL1401 偏置"),
                QStringLiteral("更新时间")};
              for (int column = 0; column < headers.size(); ++column) {
                statusPacketTextTable_->cellAt(0, column).firstCursorPosition().insertText(headers.at(column));
              }
            }

            const QString ip = data.value(QStringLiteral("ip")).toString();
            const QString uuidSuffix = data.value(QStringLiteral("uuid_suffix")).toString();
            // UUID is stable across reconnects and is always present in both
            // supported status formats.  IP is only a fallback because it can
            // be empty or temporarily shared while a device is reconnecting.
            const QString key = !uuidSuffix.isEmpty() ? uuidSuffix : ip;
            int row = statusPacketTableRows_.value(key, -1);
            if (row < 0) {
              // Row 0 is the header.  Allocate data rows explicitly instead
              // of depending on QTextTable::rows() while Qt is relaying the
              // document/layout update.
              row = statusPacketTableRows_.size() + 1;
              statusPacketTextTable_->insertRows(row, 1);
              statusPacketTableRows_.insert(key, row);
            }
            const auto setCell = [this, row](int column, const QString& text) {
              if (!statusPacketTextTable_) return;
              QTextCursor cellCursor = statusPacketTextTable_->cellAt(row, column).firstCursorPosition();
              // BlockUnderCursor may select across the table-cell boundary in
              // a rich-text document.  Select only the text in this cell.
              cellCursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
              cellCursor.movePosition(QTextCursor::StartOfBlock, QTextCursor::KeepAnchor);
              cellCursor.removeSelectedText();
              cellCursor.insertText(text);
            };
            const auto translateStatusForTable = [](const QString& value) {
              if (value == QStringLiteral("IDLE")) return QStringLiteral("空闲");
              if (value == QStringLiteral("TIME_SLAVE")) return QStringLiteral("授时从机");
              return value;
            };
            const QString output = QStringLiteral("SD=%1 TCP=%2")
              .arg(data.value(QStringLiteral("output_sd")).toBool() ? QStringLiteral("开") : QStringLiteral("关"))
              .arg(data.value(QStringLiteral("output_tcp")).toBool() ? QStringLiteral("开") : QStringLiteral("关"));
            const QString faults = [&data]() {
              QStringList values;
              if (data.value(QStringLiteral("fault_adc")).toBool()) values << QStringLiteral("ADC");
              if (data.value(QStringLiteral("fault_sd")).toBool()) values << QStringLiteral("SD");
              if (data.value(QStringLiteral("fault_uwb")).toBool()) values << QStringLiteral("UWB");
              if (data.value(QStringLiteral("fault_ota")).toBool()) values << QStringLiteral("OTA");
              return values.isEmpty() ? QStringLiteral("无") : values.join(QStringLiteral(","));
            }();
             const QString battery = (packetName == QStringLiteral("STS3")
               && !data.value(QStringLiteral("battery_valid")).toBool())
               ? QStringLiteral("—")
               : (packetName == QStringLiteral("STS3")
                 ? QStringLiteral("%1 V（百分比按本机标定）")
                   .arg(QString::number(data.value(QStringLiteral("battery_voltage")).toDouble(), 'f', 3))
                 : QStringLiteral("%1 V (%2%)")
                   .arg(QString::number(data.value(QStringLiteral("battery_voltage")).toDouble(), 'f', 3))
                   .arg(data.value(QStringLiteral("battery_percent")).toInt()));
            setCell(0, data.value(QStringLiteral("uuid_suffix")).toString(ip));
            setCell(1, data.value(QStringLiteral("phase")).toString());
            setCell(2, data.value(QStringLiteral("acquisition")).toString());
            setCell(3, data.value(QStringLiteral("network")).toString());
            setCell(4, data.value(QStringLiteral("time_sync")).toString());
            setCell(5, data.value(QStringLiteral("storage")).toString());
            setCell(6, translateStatusForTable(data.value(QStringLiteral("ota")).toString()));
            setCell(7, data.value(QStringLiteral("power")).toString());
            setCell(8, translateStatusForTable(data.value(QStringLiteral("uwb")).toString()));
            setCell(9, output);
            setCell(10, faults);
            setCell(11, battery);
            setCell(12, data.value(QStringLiteral("sdcard_free_bytes")).toString());
            setCell(13, QString::number(data.value(QStringLiteral("ads1220_pga_gain")).toInt(-1)));
            setCell(14, QString::number(data.value(QStringLiteral("tpl0401_gain_wiper")).toInt(-1)));
            setCell(15, QString::number(data.value(QStringLiteral("tpl0401_offset_wiper")).toInt(-1)));
            setCell(16, QString::number(data.value(QStringLiteral("tpl1401_gain_position")).toInt(-1)));
            setCell(17, QString::number(data.value(QStringLiteral("tpl1401_offset_position")).toInt(-1)));
            setCell(18, data.value(QStringLiteral("time")).toString());
          } else if (ui_.sys_status_texts_3) {
            ui_.sys_status_texts_3->append(
              QStringLiteral("[%1] %2").arg(QDateTime::currentDateTime().toString("HH:mm:ss"), parsedSummary));
          } else {
            appendLog(parsedSummary);
          }
        }
        refreshHoveredPositionStatusTooltip();
        continue;
      }
      if (ev=="battery_low"){
        const auto data = o.value("data").toObject();
        const QString ip = data.value("ip").toString();
        const QString u6 = data.value("uuid_suffix").toString();
        const QString time = data.value("time").toString();
        const QString msg = data.value("message").toString();
        const QString disp = u6.isEmpty() ? ip : u6;
        const QString line = QStringLiteral("[%1] [电量告警] %2 | %3").arg(time, disp, msg);
        if (ui_.sys_status_texts_7 && ui_.sys_status_texts_7->isVisible()) ui_.sys_status_texts_7->append(line);
        appendAlarmRecord(disp, time, QStringLiteral("[电量告警] %1").arg(msg));
        markAlarmUnread();
        continue;
      }
      if (ev=="cmd_error"){
        const auto data = o.value("data").toObject();
        const QString ip   = data.value("ip").toString();
        const QString u6   = data.value("uuid_suffix").toString();
        const QString time = data.value("time").toString();
        const QString msg  = data.value("message").toString();
        QString disp = u6;
        if (disp.isEmpty()) disp = ip_uuid_suffix_.value(ip);
        if (disp.isEmpty()) disp = ip;
        const QString line = QStringLiteral("[%1] [Alarm] %2 | %3").arg(time, disp, msg);
        if (ui_.sys_status_texts_7 && ui_.sys_status_texts_7->isVisible()) {
          ui_.sys_status_texts_7->append(line);
        }
        appendAlarmRecord(disp, time, msg);
        markAlarmUnread();
        handleAutoUwbCmdError(data);
        continue;
      }
      if (ev=="dat_zero"){
        const auto data = o.value("data").toObject();
        const QString ip   = data.value("ip").toString();
        const QString u6   = data.value("uuid_suffix").toString();
        const QString time = data.value("time").toString();
        const QString msg  = data.value("message").toString();
        QString disp = u6;
        if (disp.isEmpty()) disp = ip_uuid_suffix_.value(ip);
        if (disp.isEmpty()) disp = ip;
        const QString line = QStringLiteral("[%1] [DAT ZERO] %2 | %3").arg(time, disp, msg);
        if (ui_.sys_status_texts_7 && ui_.sys_status_texts_7->isVisible()) {
          ui_.sys_status_texts_7->append(line);
        }
        appendAlarmRecord(disp, time, QStringLiteral("[DAT ZERO] %1").arg(msg));
        markAlarmUnread();
        continue;
      }
      if (ev=="dat_timestamp_anomaly"){
        const auto data = o.value("data").toObject();
        const QString ip = data.value("ip").toString();
        const QString u6 = data.value("uuid_suffix").toString();
        const QString time = data.value("time").toString();
        const QString msg = data.value("message").toString();
        QString disp = u6;
        if (disp.isEmpty()) disp = ip_uuid_suffix_.value(ip);
        if (disp.isEmpty()) disp = ip;
        const QString line = QStringLiteral("[%1] [DAT时间告警] %2 | %3").arg(time, disp, msg);
        if (ui_.sys_status_texts_7 && ui_.sys_status_texts_7->isVisible()) {
          ui_.sys_status_texts_7->append(line);
        }
        appendAlarmRecord(disp, time, QStringLiteral("[DAT时间告警] %1").arg(msg));
        markAlarmUnread();
        continue;
      }
      if (ev=="sd_upload_write_error"){
        const auto data = o.value(QStringLiteral("data")).toObject();
        const QString ip = data.value(QStringLiteral("ip")).toString();
        const QString uuid6 = data.value(QStringLiteral("uuid_suffix")).toString();
        const QString device = uuid6.isEmpty() ? ip : uuid6;
        const QString path = data.value(QStringLiteral("path")).toString();
        const QString reason = data.value(QStringLiteral("reason")).toString();
        const qint64 availableBytes = static_cast<qint64>(data.value(QStringLiteral("available_bytes")).toDouble(-1));
        QString detail;
        if (reason == QStringLiteral("disk_full")) {
          detail = QStringLiteral("本地磁盘空间不足，SD 卡上传数据无法继续写入。\n设备：%1\n目标文件：%2")
              .arg(device, path);
          if (availableBytes >= 0) {
            detail += QStringLiteral("\n磁盘剩余：%1 MB")
                .arg(QString::number(static_cast<double>(availableBytes) / (1024.0 * 1024.0), 'f', 2));
          }
        } else {
          detail = QStringLiteral("SD 卡上传文件写入失败，自动重试后仍未恢复。\n设备：%1\n目标文件：%2")
              .arg(device, path);
        }
        ensureSdUploadDialogVisible();
        showSafeWarning(this, QStringLiteral("SD 卡上传写入失败"), detail);
        const QString now = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        appendAlarmRecord(device, now, detail.replace(QLatin1Char('\n'), QStringLiteral(" | ")));
        markAlarmUnread();
        continue;
      }
      if (ev=="sd_upload_stats"){
        const auto data = o.value("data").toObject();
        // 后端字段名可能为 entries 或 devices，均兼容
        QJsonArray arr = data.value("entries").toArray();
        if (arr.isEmpty()) arr = data.value("devices").toArray();
        // SD 会话状态是后端确认上传已经开始的可靠信号。不要再依赖
        // sdAutoShowRequested_ 的短时间窗口：按日期分类保存后，状态事件
        // 可能晚于 UI 标志到达，导致上传正常但统计窗口不弹出。
        bool containsActiveUpload = false;
        for (const auto& v : arr){
          const auto o2 = v.toObject();
          const QString st = o2.value("status").toString();
          if (st.compare("pending", Qt::CaseInsensitive) == 0
              || st.compare("transferring", Qt::CaseInsensitive) == 0
              || st.compare("starting", Qt::CaseInsensitive) == 0){
            containsActiveUpload = true;
            break;
          }
        }
        if (!containsActiveUpload) {
          // 后端已经报告本轮结束/空闲。下一次再次进入 pending 或
          // transferring 时，应被视为新一轮上传，不能继承上一轮的关闭状态。
          sdUploadActiveLastSeen_ = false;
        } else if (!sdUploadActiveLastSeen_) {
          // 即使启动指令不是从当前 UI 的标准入口发出，也能靠后端状态
          // 识别新会话并恢复自动弹窗。
          sdUploadActiveLastSeen_ = true;
          const bool wasArmedByUi = sdAutoShowRequested_;
          if (!wasArmedByUi) {
            sdDialogClosedByUser_ = false;
            if (sdDlg_) sdDlg_->resetStats();
          }
          // 无论是否由 UI 标准入口发起，这条活动状态都已经消费了
          // 本轮自动弹窗请求；若用户在首条状态到达前点击关闭，也要
          // 保留这个关闭动作，不能因状态到达而再次弹出。
          sdAutoShowRequested_ = false;
        }
        if (containsActiveUpload && !sdDialogClosedByUser_){
          ensureSdUploadDialogVisible();
          sdAutoShowRequested_ = false; // 当前一轮上传已完成自动弹窗
        }
        if (sdDlg_) sdDlg_->updateStats(arr);
        continue;
      }
      if (ev=="sensors_count_changed"){
        const auto data = o.value("data").toObject();
        const QString ip = data.value("ip").toString();
        const QString did = data.value("uuid").toString(ip);
        const QString state = data.value("state").toString();
        const int count = data.value("count").toInt();
        if (ui_.lcdNumber_2) ui_.lcdNumber_2->display(count);
        // 事件驱动维护在线设备列表，避免仅依赖 ui-list 导致列表滞后
        if (!ip.isEmpty()){
          if (state == "connected"){
            if (!lastSensors_.contains(ip)) lastSensors_.push_back(ip);
            ip_uuid_suffix_.remove(ip);
            ip_uuid_display_.remove(ip);
          } else if (state == "disconnected"){
            markUwbDeviceRestart(ip);
            autoBatteryRequestedIps_.remove(ip);
            autoBatteryQueuedIps_.remove(ip);
            autoBatteryForcedIps_.remove(ip);
            lastSensors_.removeAll(ip);
            selected_ips2_.removeAll(ip);
            if (selected_ip2_ == ip){
              if (!selected_ips2_.isEmpty()) setSelectedIp2(selected_ips2_.first());
              else setSelectedIp2(QString());
            }
          }
        }
        // 若上报里 UUID 可用（非 IP），记住后缀，供选择器显示
        if (state != QStringLiteral("connected") && !did.isEmpty() && did != ip) {
          const QString suffix = choosePreferredUuidDisplay(ip_uuid_suffix_.value(ip), did, data.value("uuid_display").toString());
          if (!suffix.isEmpty()) ip_uuid_suffix_.insert(ip, suffix);
          const QString displayText = choosePreferredUuidLogText(ip_uuid_display_.value(ip), did, data.value("uuid_display").toString());
          if (!displayText.isEmpty()) ip_uuid_display_.insert(ip, displayText);
        }
        // 如果设备断开，移除其波形缓存、UUID标签与绘图相关属性
        if (state == "disconnected"){
          // 1) 移除缓存数据
          multiWaveCache_.erase(ip.toStdString());
          waveEffectiveSamplesByIp_.remove(ip);
          wavePacketMsByIp_.remove(ip);
          // 2) 移除 UUID 映射
          ip_uuid_suffix_.remove(ip);
          ip_uuid_display_.remove(ip);
          scheduleWavePlotRefresh(true);
        }
        if (!ip.isEmpty()) {
          const QString uuid6 = (did.isEmpty() || did == ip)
            ? QString()
            : choosePreferredUuidDisplay(ip_uuid_suffix_.value(ip), did, data.value("uuid_display").toString());
          auto& cached = upsertCachedDeviceStatsRow(ip, uuid6);
          const bool wasConnected = cached.connected;
          const bool matchesCurrentIp = normalizeDeviceKey(cached.ip).trimmed() == normalizeDeviceKey(ip).trimmed();
          if (!uuid6.isEmpty()) cached.uuid6 = uuid6;
          if (state == "connected") {
            cached.ip = ip;
            cached.connected = true;
            if (!wasConnected || cached.connectedAtText.isEmpty() || !matchesCurrentIp) {
              cached.connectedAtText = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
              cached.onlineDurationSec = 0.0;
            }
          } else if (state == "disconnected") {
            if (matchesCurrentIp || cached.uuid6.isEmpty()) cached.connected = false;
          }
          scheduleDeviceStatsUiRefresh();
        }
        const QString deviceLogDisplay = did.isEmpty() ? ip : did;
        if (state=="connected")
          recordDeviceEventLog(QStringLiteral("connected"), deviceLogDisplay);
        else if (state=="disconnected")
          recordDeviceEventLog(QStringLiteral("disconnected"), deviceLogDisplay);
        else
          recordDeviceEventLog(QStringLiteral("state"), QStringLiteral("%1/%2").arg(deviceLogDisplay, state));
        syncUwbViewOnlineDevices();
        continue;
      }
      if (ev=="sensor_rx_raw"){
        const bool showHex = rawHexBytesCheck_ && rawHexBytesCheck_->isChecked();
        const bool showReadable = rawByteDecodeCheck_ && rawByteDecodeCheck_->isChecked();
        if (!showHex && !showReadable) continue;

        const auto data = o.value(QStringLiteral("data")).toObject();
        const QString ip = data.value(QStringLiteral("ip")).toString();
        QString uuid6 = normalizeUuid6(data.value(QStringLiteral("uuid_suffix")).toString());
        if (uuid6.isEmpty()) uuid6 = normalizeUuid6(ip_uuid_suffix_.value(ip));
        if (uuid6.isEmpty()) uuid6 = ip.isEmpty() ? QStringLiteral("UNKNOWN") : ip;
        const QByteArray rawBytes = QByteArray::fromBase64(
          data.value(QStringLiteral("payload_b64")).toString().toLatin1());
        if (rawBytes.isEmpty()) continue;

        QStringList fields;
        const QString sdDescription = describeSdUploadRawFrame(rawBytes);
        if (!sdDescription.isEmpty()) {
          // SD framed protocol takes precedence over the legacy UUID label.
          // The UUID belongs to the TCP connection metadata, not this frame.
          fields << QStringLiteral("[RX_RAW] %1").arg(sdDescription);
        } else {
          fields << QStringLiteral("[RX_RAW] UUID=%1 bytes=%2").arg(uuid6).arg(rawBytes.size());
        }
        if (showHex) {
          fields << QStringLiteral("HEX=%1").arg(QString::fromLatin1(rawBytes.toHex(' ').toUpper()));
        }
        if (showReadable) {
          fields << QStringLiteral("TEXT=%1").arg(rawBytesToReadableText(rawBytes));
        }
        appendLog(fields.join(QStringLiteral(" | ")));
        continue;
      }
      if (ev=="sensor_rx" || ev=="uwb_rx"){
        // 抑制逐包日志，避免 UI 卡顿；保持静默消费
        continue;
      }
      if (ev=="sensor_dat_frame"){
        // 云端 DAT 原始帧是高频数据流，只用于服务器保存/下载，不进入人工日志。
        continue;
      }
      if (ev=="backend_exception"){
        const auto data = o.value(QStringLiteral("data")).toObject();
        const QString severity = data.value(QStringLiteral("severity")).toString(QStringLiteral("ERROR"));
        const QString message = data.value(QStringLiteral("message")).toString();
        const QString time = data.value(QStringLiteral("time")).toString();
        const QString key = severity + QStringLiteral("|") + message;
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        // 监听失败等错误可能由后台每秒重试一次；相同内容限频显示，真实日志仍保留在 backend 日志文件中。
        if (key == lastBackendExceptionKey_ && nowMs - lastBackendExceptionShownMs_ < 5000) {
          ++suppressedBackendExceptionCount_;
          continue;
        }
        QString suffix;
        if (key == lastBackendExceptionKey_ && suppressedBackendExceptionCount_ > 0) {
          suffix = QStringLiteral("（此前重复 %1 次）").arg(suppressedBackendExceptionCount_);
        }
        lastBackendExceptionKey_ = key;
        lastBackendExceptionShownMs_ = nowMs;
        suppressedBackendExceptionCount_ = 0;
        appendLog(QStringLiteral("[%1] %2 %3%4")
          .arg(time.isEmpty() ? QStringLiteral("BACKEND") : time, severity, message, suffix));
        continue;
      }
      if (ev=="sensor_uuid"){
        const auto data = o.value("data").toObject();
        const QString ip = normalizeDeviceKey(data.value("ip").toString());
        const QString suffix = data.value("uuid_suffix").toString();
        const QString displayUuid = normalizeUuid6(data.value("uuid_display").toString().trimmed());
        const QString fullDisplayUuid = normalizeUuidDisplayText(data.value("uuid_display").toString().trimmed());
        const QString displaySuffix = choosePreferredUuidDisplay(ip_uuid_suffix_.value(ip), suffix, fullDisplayUuid);
        if (!ip.isEmpty() && !lastSensors_.contains(ip)) lastSensors_.push_back(ip);
        if (!ip.isEmpty() && !displaySuffix.isEmpty()) ip_uuid_suffix_.insert(ip, displaySuffix);
        syncUwbViewOnlineDevices();
        const QString effectiveDisplayText = choosePreferredUuidLogText(ip_uuid_display_.value(ip), suffix, fullDisplayUuid);
        if (!ip.isEmpty() && !effectiveDisplayText.isEmpty()) ip_uuid_display_.insert(ip, effectiveDisplayText);
        if (!ip.isEmpty()) confirmTunnelUuid(ip, fullDisplayUuid);
        if (!ip.isEmpty()) {
          auto& cached = upsertCachedDeviceStatsRow(ip, displaySuffix);
          cached.ip = ip;
          if (!displaySuffix.isEmpty()) cached.uuid6 = displaySuffix;
          scheduleDeviceStatsUiRefresh();
        }
        const QString displayToken = !displayUuid.isEmpty() ? displayUuid : (displaySuffix.isEmpty()?ip:displaySuffix);
        const QString logDisplay = !effectiveDisplayText.isEmpty() ? effectiveDisplayText : displayToken;
        recordDeviceEventLog(QStringLiteral("uuid"), !logDisplay.isEmpty() ? logDisplay : displayToken);
        // 反馈到 sys_status_texts_3
        if (ui_.sys_status_texts_3 && cachedDeviceStatsRows_.size() <= 20){
          const QString disp = !logDisplay.isEmpty() ? logDisplay : displayToken;
          if (!disp.isEmpty()) {
            if (!displaySuffix.isEmpty() && disp != displaySuffix) {
              ui_.sys_status_texts_3->append(QStringLiteral("[UUID] IP=%1 完整=%2 流水号=%3 已登记").arg(ip, disp, displaySuffix));
            } else {
              ui_.sys_status_texts_3->append(QStringLiteral("[UUID] %1 已登记").arg(disp));
            }
          }
        }
        if (collectingParams_ && !ip.isEmpty() && paramFlags_.contains(ip)){
          paramFlags_[ip].uuid = true; // 记录 UUID 已获
          if (paramStates_.contains(ip)) paramStates_[ip].uuid = displaySuffix;
        }
        enqueueAutoBatteryRequest(ip, udpReconnectFollowUpActive_);
        continue;
      }
      if (ev=="wave_samples"){
        if (waveDebugEnabled_) {
          ++waveDebugReceived_;
          waveDebugLastReceivedMs_ = QDateTime::currentMSecsSinceEpoch();
          const auto debugData = o.value("data").toObject();
          appendWaveDebug(QStringLiteral("RECEIVED seq=%1 ip=%2 uuid=%3 b64Chars=%4 timestampUs=%5 stream=%6 rxBuffer=%7")
            .arg(waveDebugReceived_).arg(debugData.value("ip").toString())
            .arg(debugData.value("uuid_suffix").toString())
            .arg(debugData.value("payload_b64").toString().size())
            .arg(debugData.value("timestamp_us").toDouble(), 0, 'f', 0)
            .arg(data_stream_enabled_).arg(rx_.size()));
        }
        // 若暂停接收，则直接丢弃本次数据包以降低CPU消耗
        if (!data_stream_enabled_) {
          appendWaveDebug(QStringLiteral("DROP stream disabled"));
          continue;
        }
        // A modal operation may pause redraws, but incoming frames must still
        // enter the cache or the resumed plot will contain a false time gap.
        // 后端推送的波形样本：payload_b64 为原始载荷
        const auto data = o.value("data").toObject();
        const QString ip = normalizeDeviceKey(data.value("ip").toString());
        const QString uuid_suffix = data.value("uuid_suffix").toString();
        const double ts_us_d = data.value("timestamp_us").toDouble();
        const double bit_depth = data.value("bit_depth").toDouble();
        const double pps_flag_d = data.value("pps_flag").toDouble();
        const double time_last_pps_d = data.value("time_last_pps").toDouble();
        const bool is_flag2 = (data.value("frame_format").toString() == QStringLiteral("flag2"));
        const QString b64 = data.value("payload_b64").toString();
        const double pkt_ms_d = data.value("packet_time_ms").toDouble();
        const double eff24_d = data.value("samples_effective").toDouble();
        const int adjust_marker_sample = data.value("adjust_marker_sample").toInt(-1);
        const double adjust_marker_ratio = data.value("adjust_marker_ratio").toDouble();
        if (ip.isEmpty() || b64.isEmpty()) { appendWaveDebug(QStringLiteral("DROP empty ip or payload")); continue; }
        if (b64.size() > kMaxWaveBase64CharsForUi) {
          appendWaveDebug(QStringLiteral("DROP oversized b64Chars=%1").arg(b64.size()));
          static qint64 lastWarnMs = 0;
          const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
          if (nowMs - lastWarnMs > kWaveWarnIntervalMs) {
            appendLog(QStringLiteral("[波形] 数据包过大，已丢弃以保护低配设备内存：%1 KB")
                        .arg(b64.size() / 1024));
            lastWarnMs = nowMs;
          }
          continue;
        }
        // 使用数据包中的 UUID 后缀更新映射，避免通道标签回退到 IP
        const QString displaySuffix = normalizeUuid6(uuid_suffix);
        if (!displaySuffix.isEmpty()) {
          ip_uuid_suffix_.insert(ip, displaySuffix);
        }
        const QByteArray raw = QByteArray::fromBase64(b64.toLatin1());
        if (raw.isEmpty() || raw.size() > kMaxWavePayloadBytesForUi) {
          appendWaveDebug(QStringLiteral("DROP invalid rawBytes=%1").arg(raw.size()));
          static qint64 lastWarnMs = 0;
          const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
          if (nowMs - lastWarnMs > kWaveWarnIntervalMs) {
            appendLog(QStringLiteral("[波形] 原始数据包异常，已跳过本帧：%1 KB")
                        .arg(raw.size() / 1024));
            lastWarnMs = nowMs;
          }
          continue;
        }
        const uint64_t ts_us = static_cast<uint64_t>(ts_us_d);
        appendWaveCacheFrame(ip,
                             uuid_suffix,
                             ts_us,
                             static_cast<int>(bit_depth),
                             raw,
                             static_cast<quint32>(std::max(0.0, pkt_ms_d)),
                             static_cast<quint32>(std::max(0.0, eff24_d)));
        std::vector<uint16_t> samples_u16;
        // 预留容量：24位每样本输出两个uint16；16/18位每样本一个uint16
        size_t cap = 1u;
        size_t sampleStep = 1u;
        if ((int)bit_depth == 24) {
          cap = raw.size() > 2 ? static_cast<size_t>((raw.size()/3)*2) : 2u;
          const size_t samples24 = raw.size() / 3u;
          const size_t maxSamples24 = std::max<size_t>(1u, kMaxWaveSamplesU16PerFrame / 2u);
          if (samples24 > maxSamples24) sampleStep = (samples24 + maxSamples24 - 1u) / maxSamples24;
        } else {
          cap = raw.size() > 1 ? static_cast<size_t>(raw.size()/2) : 1u;
          if (cap > kMaxWaveSamplesU16PerFrame) sampleStep = (cap + kMaxWaveSamplesU16PerFrame - 1u) / kMaxWaveSamplesU16PerFrame;
        }
        cap = std::min<size_t>(cap, kMaxWaveSamplesU16PerFrame);
        samples_u16.reserve(cap);
        if ((int)bit_depth == 24) {
          // 24位：每样本3字节（大端：b0 MSB, b1, b2 LSB），为保持绘图助手的组合逻辑
          // 正确拆分为两个uint16：hi16 = b0；lo16 = (b1<<8)|b2，使 (hi16<<16)|lo16 == (b0<<16)|(b1<<8)|b2
          size_t sampleIndex = 0;
          for (int i=0; i+2<raw.size(); i+=3, ++sampleIndex){
            if ((sampleIndex % sampleStep) != 0u) continue;
            unsigned char b0 = (unsigned char)raw[i];
            unsigned char b1 = (unsigned char)raw[i+1];
            unsigned char b2 = (unsigned char)raw[i+2];
            uint16_t hi16 = (uint16_t)b0;
            uint16_t lo16 = ((uint16_t)b1<<8) | (uint16_t)b2;
            samples_u16.push_back(hi16);
            samples_u16.push_back(lo16);
            if (samples_u16.size() >= kMaxWaveSamplesU16PerFrame) break;
          }
        } else {
          // 16/18位：两字节大端 -> uint16
          size_t sampleIndex = 0;
          for (int i=0;i+1<raw.size(); i+=2, ++sampleIndex){
            if ((sampleIndex % sampleStep) != 0u) continue;
            uint16_t v = ((uint16_t)(unsigned char)raw[i] << 8) | (uint16_t)(unsigned char)raw[i+1];
            samples_u16.push_back(v);
            if (samples_u16.size() >= kMaxWaveSamplesU16PerFrame) break;
          }
        }
        if (samples_u16.empty()) { appendWaveDebug(QStringLiteral("DROP no decoded samples rawBytes=%1 bitDepth=%2").arg(raw.size()).arg(bit_depth)); continue; }
        // 记录缓存并触发绘制
        uint32_t pps_flag = 0u;
        uint64_t time_last_pps = 0u;
        if (is_flag2 && pps_flag_d >= 0.0 && pps_flag_d <= 3.0) pps_flag = static_cast<uint32_t>(pps_flag_d);
        if (is_flag2 && time_last_pps_d > 0.0) time_last_pps = static_cast<uint64_t>(time_last_pps_d);
        const std::string ipKey = ip.toStdString();
        if (multiWaveCache_.find(ipKey) == multiWaveCache_.end() && multiWaveCache_.size() >= kMaxWaveDevicesInUi) {
          appendWaveDebug(QStringLiteral("DROP device limit ip=%1 devices=%2").arg(ip).arg(multiWaveCache_.size()));
          static qint64 lastWarnMs = 0;
          const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
          if (nowMs - lastWarnMs > kWaveWarnIntervalMs) {
            appendLog(QStringLiteral("[波形] 在线设备过多，已停止接收新增绘图通道以保护平板性能"));
            lastWarnMs = nowMs;
          }
          continue;
        }
        const int adjustedMarkerSample = (adjust_marker_sample >= 0 && sampleStep > 1u)
          ? (adjust_marker_sample / static_cast<int>(sampleStep))
          : adjust_marker_sample;
        auto &vec = multiWaveCache_[ipKey];
        vec.push_back(WaveFrameLight{ts_us,
                                     std::move(samples_u16),
                                     pps_flag,
                                     time_last_pps,
                                     is_flag2,
                                     adjustedMarkerSample,
                                     adjust_marker_ratio,
                                     static_cast<int>(bit_depth)});
        // 限制每设备缓存长度，避免无限增长（最多保留最近100帧）
        if (vec.size() > kMaxWaveFramesPerDevice) vec.erase(vec.begin(), vec.end() - static_cast<std::ptrdiff_t>(kMaxWaveFramesPerDevice));
        auto &effMap = waveEffectiveSamplesByIp_[ip];
        auto &pktMap = wavePacketMsByIp_[ip];
        effMap[ts_us] = eff24_d;
        pktMap[ts_us] = pkt_ms_d;
        while (effMap.size() > 128) effMap.erase(effMap.begin());
        while (pktMap.size() > 128) pktMap.erase(pktMap.begin());
        if (ui_.multi_channel_wave) ui_.multi_channel_wave->setProperty("latest_wave_ip", ip);
        scheduleWavePlotRefresh(false);
        if (waveDebugEnabled_) {
          ++waveDebugCached_;
          waveDebugLastCachedMs_ = QDateTime::currentMSecsSinceEpoch();
          appendWaveDebug(QStringLiteral("CACHED seq=%1 ip=%2 rawBytes=%3 samples=%4 frames=%5 plotDirty=%6")
            .arg(waveDebugCached_).arg(ip).arg(raw.size()).arg(vec.back().samples_u16.size())
            .arg(vec.size()).arg(wavePlotDirty_));
        }
        continue;
      }
      appendLog("event: "+ev);
      continue;
    }
    if (kind=="response"){
      const QString responseId = o.value("id").toString();
      if(responseId=="scope-"+projectEpoch_){
        auto result=o["result"].toObject();projectReady_=o["status"].toString()=="ok" && result["epoch"].toString()==projectEpoch_;
        setProperty("workspaceCalibrationVersion",QVariant());
        appliedCalibration_=projectReady_ ? result["snapshot"].toObject()["entries"].toArray() : QJsonArray{};
        if(projectReady_ && !projectRoot_.isEmpty())projectReady_=storeCalibrationSnapshot(this,workRoot(),result["snapshot"].toObject());
        if(projectTable_){refreshTunnelDevices();updateProjectPanel();}
        continue;
      }
      if (responseId.startsWith(QStringLiteral("tunnel-set-uuid-"))) handleTunnelUuidResponse(o);
      const auto otaFailureReason = [&]() {
        const auto error = o.value("error").toObject();
        const auto reason = error.value("message").toString(error.value("code").toString());
        if (reason == "project scope denied") return tr("工程拒绝请求，请重新同步工程并核对设备身份和地址冲突");
        if (reason == "ota_step1_send_failed") return tr("启动命令发送失败，请检查设备连接");
        return reason.isEmpty() ? tr("后端未确认目标设备") : reason;
      };
      const QString startPrefix = QStringLiteral("ui-ota-start-");
      const QString retryPrefix = QStringLiteral("ui-ota-resend-");
      if (responseId.startsWith(startPrefix) || responseId.startsWith(retryPrefix)) {
        const auto ip = responseId.mid(responseId.startsWith(startPrefix) ? startPrefix.size() : retryPrefix.size());
        if (o.value("status").toString() != "ok" && otaActiveBatchTargets_.removeAll(ip)) {
          const auto message = tr("上传失败：%1").arg(otaFailureReason());
          setTunnelOtaState(ip, QStringLiteral("failed"), message);
          if (otaDlg_) otaDlg_->setStatus(ip, message);
          appendLog(QStringLiteral("[OTA] %1: %2").arg(ip, message));
          refreshOtaOverallProgress();
          if (!otaPendingBatchTargets_.isEmpty()) startNextOtaUploadBatch();
        }
        continue;
      }
      if (flashRequests_.contains(responseId)) {
        const auto targets = flashRequests_.take(responseId);
        const auto result = o.value("result").toObject();
        for (const auto& ip : targets) {
          bool sent = result.value("ip").toString() == ip && !result.value("remapped").toBool();
          for (const auto& entry : result.value("results").toArray()) {
            const auto item = entry.toObject();
            if (item.value("ip").toString() == ip) sent = item.value("success").toBool();
          }
          if (tunnelOtaPhases_.value(tunnelOtaUuidsByIp_.value(ip)) != "flashing") continue;
          if (o.value("status").toString() != "ok" || !sent)
            setTunnelOtaState(ip, QStringLiteral("failed"), tr("烧录请求失败：%1").arg(otaFailureReason()));
          else setTunnelOtaState(ip, {}, tr("后端已受理，等待重连核对版本"));
        }
      }
      if (tunnelPendingCommandRows_.contains(responseId)) {
        const auto target = tunnelPendingCommandRows_.take(responseId);
        const auto result = o.value("result").toObject();
        QString status;
        if (o.value("status").toString() != QStringLiteral("ok")) {
          status = QStringLiteral("发送失败");
          const QString error = o.value("error").toObject().value("message").toString();
          if (!error.isEmpty()) status += QStringLiteral(" · ") + error;
        } else if (result.value("ip").toString() != target.ip || result.value("remapped").toBool()) {
          status = QStringLiteral("回执目标不符，未确认发送");
        } else {
          status = QStringLiteral("后端已发送（非设备执行确认）");
        }
        tunnelCommandResults_[target.row] = target.label + status;
        updateCommandProgress();
      }
      if (responseId == QStringLiteral("tunnel-row-led") || responseId == QStringLiteral("tunnel-row-reboot")) {
        const auto result = o.value("result").toObject();
        const bool sent = o.value("status").toString() == QStringLiteral("ok");
        const auto label = responseId == QStringLiteral("tunnel-row-led") ? QStringLiteral("闪灯") : QStringLiteral("重启");
        tunnelStatus_->setText(QStringLiteral("%1：%2指令%3").arg(result.value("requested_ip").toString(), label,
            sent ? QStringLiteral("已发送") : QStringLiteral("发送失败")));
      }
      const bool suppressSuccessfulUwbSendLog = responseId == QStringLiteral("ui-send-uwb")
        && o.value(QStringLiteral("status")).toString() == QStringLiteral("ok");
      if (!suppressSuccessfulUwbSendLog
          && !responseId.startsWith(QStringLiteral("ui-auto-battery-"))
          && !responseId.startsWith(QStringLiteral("ui-delivery-ack-"))) {
        appendLog(QString("resp id=%1 status=%2").arg(responseId, o.value("status").toString()));
      }
      const QString rid = o.value("id").toString();
      if (rid == QStringLiteral("ui-send-slpc")) {
        const QString status = o.value(QStringLiteral("status")).toString();
        const QJsonObject result = o.value(QStringLiteral("result")).toObject();
        const QJsonArray rows = result.value(QStringLiteral("results")).toArray();
        const int total = result.value(QStringLiteral("count_total")).toInt(rows.size());
        const int confirmed = result.value(QStringLiteral("count_success")).toInt();
        const int failed = result.value(QStringLiteral("count_failed")).toInt();
        const QString summary = QStringLiteral("[SLPC] 设备确认完成：成功=%1 失败=%2 目标=%3，自动睡眠=%4秒，RTC唤醒=%5秒")
          .arg(confirmed)
          .arg(failed)
          .arg(total)
          .arg(QString::number(result.value(QStringLiteral("sleep_after_boot_s")).toDouble(), 'f', 0))
          .arg(QString::number(result.value(QStringLiteral("wakeup_after_sleep_s")).toDouble(), 'f', 0));
        if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(summary); else appendLog(summary);
        for (const QJsonValue& value : rows) {
          const QJsonObject row = value.toObject();
          const QString ip = normalizeDeviceKey(row.value(QStringLiteral("ip")).toString());
          QString display = ip_uuid_suffix_.value(ip, ip);
          if (display.isEmpty()) display = ip;
          const QString state = row.value(QStringLiteral("state")).toString();
          const QString message = row.value(QStringLiteral("message")).toString();
          const QString line = QStringLiteral("[SLPC] %1 | 状态=%2 | 尝试=%3 | %4")
            .arg(display)
            .arg(state.isEmpty() ? QStringLiteral("unknown") : state)
            .arg(row.value(QStringLiteral("attempts")).toInt())
            .arg(message);
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(line); else appendLog(line);
        }
        if (status != QStringLiteral("ok") && rows.isEmpty()) {
          const QString errorMessage = o.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString();
          const QString line = QStringLiteral("[SLPC] 请求失败：%1").arg(errorMessage.isEmpty() ? QStringLiteral("没有可用设备或 backend 返回失败") : errorMessage);
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(line); else appendLog(line);
        }
      }
      if (rid == QStringLiteral("ui-uwb-range-log-toggle")) {
        const bool ok = o.value(QStringLiteral("status")).toString() == QStringLiteral("ok");
        const QJsonObject result = o.value(QStringLiteral("result")).toObject();
        if (ok && result.contains(QStringLiteral("enabled"))) {
          uwb_range_log_enabled_ = result.value(QStringLiteral("enabled")).toBool();
          if (ui_.pushButton_2) {
            QSignalBlocker blocker(ui_.pushButton_2);
            ui_.pushButton_2->setChecked(uwb_range_log_enabled_);
            ui_.pushButton_2->setText(uwb_range_log_enabled_ ? QStringLiteral("UWB测距日志：写入")
                                                               : QStringLiteral("UWB测距日志：不写"));
          }
        } else if (!ok) {
          uwb_range_log_enabled_ = !uwb_range_log_enabled_;
          if (ui_.pushButton_2) {
            QSignalBlocker blocker(ui_.pushButton_2);
            ui_.pushButton_2->setChecked(uwb_range_log_enabled_);
            ui_.pushButton_2->setText(uwb_range_log_enabled_ ? QStringLiteral("UWB测距日志：写入")
                                                               : QStringLiteral("UWB测距日志：不写"));
          }
          appendLog(QStringLiteral("[UWB] 测距日志开关设置失败"));
        }
      }
      if (rid == "ui-uwb-host-config"){
        const QString status = o.value("status").toString();
        const auto result = o.value("result").toObject();
        const QString host = result.value("host").toString();
        const int port = result.value("port").toInt();
        const int commandCount = result.value("command_count").toInt();
        const auto commands = result.value("commands").toArray();
        const QString summary = QStringLiteral("[UWB_CFG] backend 实际转发目标=%1:%2，共 %3 条指令，状态=%4")
          .arg(host)
          .arg(port)
          .arg(commandCount)
          .arg(status);
        if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(summary); else appendLog(summary);
        for (int i = 0; i < commands.size(); ++i){
          const auto cmd = commands[i].toObject();
          const QString line = QStringLiteral("[UWB_CFG] 指令%1：STA%2 UWB1 para(UUID=%3, X=%4, Y=%5) EAT")
            .arg(i + 1)
            .arg(cmd.value("station_id").toInt())
            .arg(cmd.value("uuid6").toString())
            .arg(QString::number(cmd.value("x").toDouble(), 'f', 6))
            .arg(QString::number(cmd.value("y").toDouble(), 'f', 6));
          const QString resultLine = QStringLiteral("[UWB_CFG] 指令%1转发结果：success=%2 success_targets=%3/%4%5")
            .arg(i + 1)
            .arg(cmd.value("success").toBool() ? QStringLiteral("true") : QStringLiteral("false"))
            .arg(cmd.value("success_targets").toInt())
            .arg(cmd.value("target_count").toInt())
            .arg(cmd.value("error").toString().isEmpty() ? QString() : QStringLiteral(" error=%1").arg(cmd.value("error").toString()));
          const QString hexLine = QStringLiteral("[UWB_CFG] 指令%1 HEX=%2")
            .arg(i + 1)
            .arg(cmd.value("hex").toString());
          if (ui_.sys_status_texts_6) {
            ui_.sys_status_texts_6->append(line);
            ui_.sys_status_texts_6->append(resultLine);
            ui_.sys_status_texts_6->append(hexLine);
          } else {
            appendLog(line);
            appendLog(resultLine);
            appendLog(hexLine);
          }
        }
        if (status != "ok") {
          QString errMsg;
          const auto err = o.value("error").toObject();
          if (!err.isEmpty()) errMsg = err.value("message").toString();
          if (errMsg.isEmpty()) errMsg = QStringLiteral("unknown error");
          const QString line = QStringLiteral("[UWB_CFG] backend 发送失败：%1").arg(errMsg);
          if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(line); else appendLog(line);
        }
      }
      if (rid == "ui-send-uwb"){
        const QString status = o.value("status").toString();
        if (status != QStringLiteral("ok")) {
          const QString line = QStringLiteral("[UWB] 发送结果: %1").arg(status.isEmpty() ? QStringLiteral("unknown") : status);
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(line); else appendLog(line);
        }
      }
      if (rid == "ui-adj-stop" && o.value("status").toString() == "ok"){
        const auto resObj = o.value("result").toObject();
        const auto arr = resObj.value("devices").toArray();
        QDialog dlg(this);
        dlg.setWindowTitle(QStringLiteral("自动调节结果"));
        dlg.resize(520, 360);
        auto* layout = new QVBoxLayout(&dlg);
        auto* title = new QLabel(QStringLiteral("各设备二级增益前后对比"), &dlg);
        QFont titleFont = title->font();
        titleFont.setBold(true);
        titleFont.setPointSize(titleFont.pointSize() + 1);
        title->setFont(titleFont);
        layout->addWidget(title);
        auto* table = new QTableWidget(&dlg);
        table->setColumnCount(3);
        table->setHorizontalHeaderLabels(QStringList{QStringLiteral("设备"), QStringLiteral("调节前二级增益"), QStringLiteral("调节后二级增益")});
        table->setRowCount(arr.size());
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setSelectionMode(QAbstractItemView::NoSelection);
        table->verticalHeader()->setVisible(false);
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        for (int row = 0; row < arr.size(); ++row) {
          const auto item = arr.at(row).toObject();
          const QString ip = normalizeDeviceKey(item.value("ip").toString());
          const QString uuid6 = choosePreferredUuidDisplay(ip_uuid_suffix_.value(ip),
                                                           item.value("uuid_suffix").toString(),
                                                           item.value("uuid_display").toString());
          if (!ip.isEmpty() && !uuid6.isEmpty()) ip_uuid_suffix_.insert(ip, uuid6);
          const QString display = !uuid6.isEmpty() ? QStringLiteral("%1 (%2)").arg(uuid6, ip) : ip_uuid_suffix_.value(ip, ip);
          auto* deviceItem = new QTableWidgetItem(display);
          auto* beforeItem = new QTableWidgetItem(QString::number(item.value("model3_before").toInt()));
          auto* afterItem = new QTableWidgetItem(QString::number(item.value("model3_after").toInt()));
          beforeItem->setTextAlignment(Qt::AlignCenter);
          afterItem->setTextAlignment(Qt::AlignCenter);
          table->setItem(row, 0, deviceItem);
          table->setItem(row, 1, beforeItem);
          table->setItem(row, 2, afterItem);
        }
        layout->addWidget(table, 1);
        auto* btns = new QDialogButtonBox(QDialogButtonBox::Ok, &dlg);
        QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        layout->addWidget(btns);
        dlg.exec();
      }
      if ((rid=="ui-broadcast" || rid=="ui-uuid-broadcast" || rid=="ui-ntp-broadcast" || rid=="ui-ota-broadcast" || rid=="ui-ota-sd-broadcast" || rid=="ui-trigger-mode-broadcast") && o.value("status").toString()=="ok"){
        const auto resObj = o.value("result").toObject();
        const auto readCount = [&resObj](const QString& legacyKey, const QString& structuredKey) {
          if (resObj.contains(legacyKey)) return resObj.value(legacyKey).toInt();
          if (resObj.contains(structuredKey)) return resObj.value(structuredKey).toInt();
          return 0;
        };
        int total = readCount(QStringLiteral("count_total"), QStringLiteral("targetCount"));
        int okcnt = readCount(QStringLiteral("count_success"), QStringLiteral("successCount"));
        int fail  = readCount(QStringLiteral("count_failed"), QStringLiteral("failedCount"));
        const auto arr = resObj.value("results").toArray();
        if (total == 0 && !arr.isEmpty()) {
          total = arr.size();
          okcnt = 0;
          fail = 0;
          for (const auto& v : arr) {
            if (v.toObject().value("success").toBool(false)) ++okcnt;
            else ++fail;
          }
        }
        QString label;
        if (rid=="ui-uuid-broadcast") label = QStringLiteral("UUID");
        else if (rid=="ui-ntp-broadcast") label = QStringLiteral("NTP");
        else if (rid=="ui-ota-broadcast") label = QStringLiteral("OTA Step1");
        else if (rid=="ui-ota-sd-broadcast") label = QStringLiteral("OTA SD Step1");
        else if (rid=="ui-trigger-mode-broadcast") label = QStringLiteral("触发模式");
        else label = QStringLiteral("群发");
        const QString msg = QStringLiteral("[%1] 后端群发完成：成功=%2 失败=%3 目标=%4")
                              .arg(label).arg(okcnt).arg(fail).arg(total);
        const QString now = QDateTime::currentDateTime().toString("HH:mm:ss");
        if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append("["+now+"] "+msg); else appendLog(msg);
        // 追加每台设备的结果列表，方便快速查看“解析结果”
        QStringList okList, failList;
        for (const auto &v : arr){
          const auto e = v.toObject();
          const QString ip = e.value("ip").toString();
          const bool s = e.value("success").toBool(false);
          QString disp = ip_uuid_display_.value(ip);
          if (disp.isEmpty()) {
            disp = ip_uuid_suffix_.value(ip, ip);
          } else {
            const QString suffix = ip_uuid_suffix_.value(ip);
            if (!suffix.isEmpty() && disp != suffix) disp = QStringLiteral("%1 (%2)").arg(disp, suffix);
          }
          if (s) okList << disp; else failList << disp;
        }
        if (!okList.isEmpty()){
          const QString line = QStringLiteral("[%1] 成功设备：%2").arg(label).arg(okList.join(", "));
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append("["+now+"] "+line); else appendLog(line);
        }
        if (!failList.isEmpty()){
          const QString line = QStringLiteral("[%1] 失败设备：%2").arg(label).arg(failList.join(", "));
          if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append("["+now+"] "+line); else appendLog(line);
        }
      }
      if (rid == "ui-udp-brod") {
        const QString now = QDateTime::currentDateTime().toString("HH:mm:ss");
        if (o.value("status").toString() != "ok") {
          appendLog(QStringLiteral("[%1] UDP广播失败：%2")
                      .arg(now, o.value("error").toObject().value("message").toString()));
        } else {
          const QJsonObject result = o.value("result").toObject();
          const QJsonArray targets = result.value("targets").toArray();
          QStringList sentTargets;
          int sent = 0;
          for (const QJsonValue& value : targets) {
            const QJsonObject item = value.toObject();
            if (item.value("success").toBool(false)) ++sent;
            const QString ip = item.value("ip").toString();
            if (!ip.isEmpty()) sentTargets << ip;
          }
          appendLog(QStringLiteral("[%1] UDP广播已发送：成功=%2/%3，目标=%4")
                      .arg(now).arg(sent).arg(result.value("targetCount").toInt())
                      .arg(sentTargets.join(QStringLiteral(", "))));
        }
      }
      if (o.value("id").toString()=="ui-list" && o.value("status").toString()=="ok"){
        const auto res = o.value("result").toObject();
        QJsonArray sensorArray = res.value("sensors").toArray();
        QJsonArray uwbArray = res.value("uwb").toArray();
        if (sensorArray.isEmpty() && uwbArray.isEmpty() && res.contains(QStringLiteral("devices"))) {
          const QJsonArray allDevices = res.value(QStringLiteral("devices")).toArray();
          for (const QJsonValue& value : allDevices) {
            const QJsonObject device = value.toObject();
            const QString kindText = device.value(QStringLiteral("kind")).toString();
            if (kindText == QStringLiteral("uwb")) uwbArray.append(device);
            else sensorArray.append(device);
          }
        }
        int scount = sensorArray.size();
        int ucount = uwbArray.size();
        appendLog(QString("devices sensors=%1 uwb=%2").arg(scount).arg(ucount));
        if (ui_.lcdNumber_2) ui_.lcdNumber_2->display(scount);
        // cache sensor IPs for target picking
        const QStringList previousSensors = lastSensors_;
        lastSensors_.clear();
        ip_uuid_suffix_.clear();
        ip_uuid_display_.clear();
        for (const auto& v : sensorArray){
          const auto o = v.toObject();
          const QString ip = normalizeDeviceKey(o.value("ip").toString());
          if (ip.isEmpty()) continue;
          lastSensors_.push_back(ip);
          const QString sfx = choosePreferredUuidDisplay(QString(),
                                                        o.value("uuid_suffix").toString(),
                                                        o.value("uuid_display").toString());
          const QString displayText = choosePreferredUuidLogText(QString(),
                                                                o.value("uuid_suffix").toString(),
                                                                o.value("uuid_display").toString());
          if (!sfx.isEmpty()) ip_uuid_suffix_.insert(ip, sfx);
          if (!displayText.isEmpty()) ip_uuid_display_.insert(ip, displayText);
          auto& cached = upsertCachedDeviceStatsRow(ip, sfx);
          const bool wasConnected = cached.connected;
          cached.ip = ip;
          if (!sfx.isEmpty()) cached.uuid6 = sfx;
          cached.connected = true;
          const QString connectedAt = o.value("connected_at").toString();
          if (!connectedAt.isEmpty()) cached.connectedAtText = connectedAt;
          else if (!wasConnected) {
            cached.connectedAtText = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
            cached.onlineDurationSec = 0.0;
          }
          cached.onlineDurationSec = o.value("duration_sec").toDouble(cached.onlineDurationSec);
          cached.datPackets = static_cast<qint64>(o.value("dat_packets").toDouble(cached.datPackets));
          cached.rxBytes = static_cast<qint64>(o.value("rx_bytes").toDouble(cached.rxBytes));
          const qint64 batteryMv = static_cast<qint64>(o.value("battery_mv").toDouble(-1));
          if (batteryMv >= 0) cached.batteryMv = batteryMv;
          const double runtimeHours = o.value("estimated_runtime_hours").toDouble(-1.0);
          if (runtimeHours >= 0.0) cached.estimatedRuntimeHours = runtimeHours;

          // The UUID event can be emitted before the UI control socket is
          // connected. In that case the backend intentionally skips its
          // backlog replay, so the UUID handler never gets a chance to queue
          // AT+BAT. Use the authoritative device-list response as a
          // connection-time fallback; only refresh devices with no voltage
          // yet, or devices newly seen by this UI connection.
          const bool newlySeen = !previousSensors.contains(ip);
          const bool batteryKnown = batteryMv >= 0 || latestBatteryMvByIp_.contains(ip);
          if (!batteryKnown || newlySeen) {
            enqueueAutoBatteryRequest(ip, udpReconnectFollowUpActive_);
          }
        }
        for (const auto& ip : previousSensors) {
          if (!lastSensors_.contains(ip)) markUwbDeviceRestart(ip);
        }
        // 更新 ip_combo_2 的按钮提示
        if (ui_.ip_combo_2){
          if (!selected_ip2_.isEmpty()) {
            // 如果当前选择不在列表，清空
            if (!lastSensors_.contains(selected_ip2_)) setSelectedIp2(QString());
          }
          if (selected_ip2_.isEmpty()) ui_.ip_combo_2->setText(QStringLiteral("请选择设备"));
        }
        // 若有等待打开选择器的请求，则此时打开
        if (pending_open_ip_picker2_) {
          pending_open_ip_picker2_ = false;
          openIpPicker2AndApply();
        }
        // 若等待“全部参数查询”，此时触发
        if (pending_select_all_para_) {
          pending_select_all_para_ = false;
          QTimer::singleShot(0, this, &AppWindow::onSelectAllParaClicked);
        }
        scheduleDeviceStatsUiRefresh();
        syncUwbViewOnlineDevices();
      }
      continue;
    }
    appendLog("unknown message");
  }
  processingSocketMessages_ = false;
}

void AppWindow::onSyncDevs(){
  QDialog dlg(this);
  dlg.setWindowTitle("连接目标");
  dlg.setSizeGripEnabled(false);
  auto root = new QVBoxLayout(&dlg);
  root->setSizeConstraint(QLayout::SetFixedSize);
  root->setContentsMargins(18, 16, 18, 16);
  root->setSpacing(12);

  auto modeRow = new QHBoxLayout();
  auto* directMode = new QRadioButton(QStringLiteral("本地/直连 backend"), &dlg);
  auto* cloudMode = new QRadioButton(QStringLiteral("云端 gateway"), &dlg);
  directMode->setChecked(!cloud_gateway_mode_);
  cloudMode->setChecked(cloud_gateway_mode_);
  modeRow->addWidget(directMode);
  modeRow->addWidget(cloudMode);
  modeRow->addStretch();
  root->addLayout(modeRow);

  auto* directBox = new QWidget(&dlg);
  auto* directForm = new QFormLayout(directBox);
  auto* cloudBox = new QWidget(&dlg);
  auto* cloudForm = new QFormLayout(cloudBox);

  // IP 可选可输入
  auto ipEdit = new QComboBox(&dlg);
  ipEdit->setEditable(true);
  for (const QString& host : backend_host_history_) {
    if (!host.trimmed().isEmpty()) ipEdit->addItem(host);
  }
  ipEdit->setCurrentText(current_backend_host_);

  // 端口输入（校验 1-65535）
  auto portEdit = new QLineEdit(&dlg);
  portEdit->setText(QString::number(control_port_));
  portEdit->setValidator(new QIntValidator(1, 65535, portEdit));

  directForm->addRow("IP 地址", ipEdit);
  directForm->addRow("端口", portEdit);

  auto* cloudHostEdit = new QLineEdit(cloud_gateway_host_, &dlg);
  auto* cloudPortEdit = new QLineEdit(QString::number(cloud_gateway_port_), &dlg);
  cloudPortEdit->setValidator(new QIntValidator(1, 65535, cloudPortEdit));
  auto* cloudBoardEdit = new QComboBox(&dlg);
  cloudBoardEdit->setEditable(true);
  if (!cloud_gateway_board_id_.trimmed().isEmpty()) cloudBoardEdit->addItem(cloud_gateway_board_id_);
  for (const QJsonValue& value : cloud_gateway_boards_) {
    const QString boardId = value.toObject().value(QStringLiteral("boardId")).toString().trimmed();
    if (!boardId.isEmpty() && cloudBoardEdit->findText(boardId) < 0) cloudBoardEdit->addItem(boardId);
  }
  cloudBoardEdit->setCurrentText(cloud_gateway_board_id_);
  auto* cloudClientEdit = new QLineEdit(cloud_gateway_client_id_, &dlg);
  cloudClientEdit->setPlaceholderText(QStringLiteral("默认 uwb-host-01"));
  auto* cloudUserEdit = new QLineEdit(cloud_gateway_username_, &dlg);
  auto* cloudPasswordEdit = new QLineEdit(cloud_gateway_password_, &dlg);
  cloudPasswordEdit->setEchoMode(QLineEdit::Password);
  auto* cloudTokenEdit = new QLineEdit(cloud_gateway_token_, &dlg);
  cloudTokenEdit->setPlaceholderText(QStringLiteral("可选；填写后优先用 token 登录"));
  cloudForm->addRow("云端 IP", cloudHostEdit);
  cloudForm->addRow("云端端口", cloudPortEdit);
  cloudForm->addRow("开发板 boardId", cloudBoardEdit);
  cloudForm->addRow("宿主 clientId", cloudClientEdit);
  cloudForm->addRow("用户名", cloudUserEdit);
  cloudForm->addRow("密码", cloudPasswordEdit);
  cloudForm->addRow("Token", cloudTokenEdit);

  auto* modeStack = new QStackedWidget(&dlg);
  modeStack->addWidget(directBox);
  modeStack->addWidget(cloudBox);
  root->addWidget(modeStack);

  auto updateModeVisible = [directMode, modeStack, &dlg]() {
    modeStack->setCurrentIndex(directMode->isChecked() ? 0 : 1);
    QTimer::singleShot(0, &dlg, [&dlg]() { dlg.adjustSize(); });
  };
  QObject::connect(directMode, &QRadioButton::toggled, &dlg, updateModeVisible);
  updateModeVisible();

  auto buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
  root->addWidget(buttons);
  QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

  if (dlg.exec()==QDialog::Accepted){
    if (cloudMode->isChecked()) {
      const QString host = cloudHostEdit->text().trimmed();
      const QString boardId = cloudBoardEdit->currentText().trimmed();
      QString clientId = cloudClientEdit->text().trimmed();
      if (clientId.isEmpty()) clientId = QStringLiteral("uwb-host-01");
      bool portOk = false;
      const int port = cloudPortEdit->text().toInt(&portOk);
      if (host.isEmpty() || boardId.isEmpty() || !portOk) {
        appendLog(QStringLiteral("无效的云端地址、端口或 boardId"));
        return;
      }
      const bool modeOrTargetChanged =
        !cloud_gateway_mode_ ||
        cloud_gateway_host_ != host ||
        cloud_gateway_port_ != static_cast<quint16>(port) ||
        cloud_gateway_board_id_ != boardId ||
        cloud_gateway_client_id_ != clientId;
      if (modeOrTargetChanged) {
        resetConnectionRuntimeState(QStringLiteral("切换到云端 gateway"));
      }
      cloud_gateway_mode_ = true;
      cloud_gateway_logged_in_ = false;
      cloud_gateway_host_ = host;
      cloud_gateway_port_ = static_cast<quint16>(port);
      cloud_gateway_board_id_ = boardId;
      cloud_gateway_client_id_ = clientId;
      cloud_gateway_username_ = cloudUserEdit->text().trimmed();
      cloud_gateway_password_ = cloudPasswordEdit->text();
      cloud_gateway_token_ = cloudTokenEdit->text().trimmed();
      QSettings settings(QStringLiteral("dss"), QStringLiteral("uwb_station_lite"));
      settings.setValue(QStringLiteral("cloud/enabled"), true);
      settings.setValue(QStringLiteral("cloud/host"), cloud_gateway_host_);
      settings.setValue(QStringLiteral("cloud/port"), cloud_gateway_port_);
      settings.setValue(QStringLiteral("cloud/boardId"), cloud_gateway_board_id_);
      settings.setValue(QStringLiteral("cloud/clientId"), cloud_gateway_client_id_);
      settings.setValue(QStringLiteral("cloud/username"), cloud_gateway_username_);
      settings.setValue(QStringLiteral("cloud/password"), cloud_gateway_password_);
      settings.setValue(QStringLiteral("cloud/token"), cloud_gateway_token_);
      settings.sync();
      appendLog(QStringLiteral("连接模式已切换为云端 gateway：%1:%2 board=%3 clientId=%4")
        .arg(cloud_gateway_host_)
        .arg(cloud_gateway_port_)
        .arg(cloud_gateway_board_id_)
        .arg(cloud_gateway_client_id_));
      doConnect();
      return;
    }

    const QString ip = ipEdit->currentText().trimmed();
    bool ok=false; int p = portEdit->text().toInt(&ok);
    if (!ip.isEmpty() && ok){
      const quint16 parsedPort = static_cast<quint16>(p);
      const bool modeOrTargetChanged =
        cloud_gateway_mode_ ||
        current_backend_host_ != ip ||
        control_port_ != parsedPort;
      if (modeOrTargetChanged) {
        resetConnectionRuntimeState(QStringLiteral("切换到本地 backend"));
      }
      cloud_gateway_mode_ = false;
      cloud_gateway_logged_in_ = false;
      QSettings settings(QStringLiteral("dss"), QStringLiteral("uwb_station_lite"));
      settings.setValue(QStringLiteral("cloud/enabled"), false);
      settings.setValue(QStringLiteral("backend/host"), ip);
      settings.setValue(QStringLiteral("backend/port"), p);
      settings.sync();
      rememberBackendHost(ip);
      control_port_ = parsedPort;
      appendLog(QString("目标已更新为 %1:%2").arg(ip).arg(control_port_));
      doConnect();
    } else {
      appendLog("无效的 IP 或端口");
    }
  }
}

void AppWindow::onSendAll(){
  const QString rawInput = ui_.textEdit_3 ? ui_.textEdit_3->toPlainText().trimmed() : QString();
  if (rawInput.compare(QStringLiteral("SD_UPLOAD_MANIFEST"), Qt::CaseInsensitive) == 0) {
    prepareSdUploadDialogForNewUpload();
    QJsonObject params;
    params["applyToAll"] = true;
    params["packet_size"] = 15 * 1024;
    QJsonObject request;
    request["kind"] = "request";
    request["id"] = "ui-sd-manifest-all";
    request["action"] = "sd_upload_start";
    request["params"] = params;
    sendJson(request);
    appendLog(QStringLiteral("[SD] 已请求全部设备使用 Manifest 协议上传"));
    return;
  }
  const QByteArray bytes = parseHexTextEdit();
  if (bytes.isEmpty()){ appendLog("发送内容为空或格式错误"); return; }
  ParsedUiAtCommand parsedAt;
  const bool isStructuredAt = parseUiAtPacket(bytes, &parsedAt);
  const QString cmdName = isStructuredAt ? parsedAt.description : QStringLiteral("自定义/未知指令");
  // 若是 AT+FILE 0x1FFF，设置自动弹窗窗口的时间窗（90秒）
  if (isStructuredAt && parsedAt.templateName == QStringLiteral("AT+FILE") && parsedAt.paramValue == 0x1FFFu){
    prepareSdUploadDialogForNewUpload(90);
  }
  QJsonObject p;
  QJsonObject o;
  o["kind"] = "request";
  o["id"] = "ui-broadcast";
  if (isStructuredAt) {
    p["templateName"] = parsedAt.templateName;
    p["paramValue"] = parsedAt.paramToken;
    p["applyToAll"] = true;
    o["action"] = "send_sensor_at_command";
  } else {
    p["channel"] = "sensors";
    p["payload"] = QString::fromLatin1(bytes.toBase64());
    o["action"] = "broadcast_raw";
  }
  o["params"] = p;
  sendJson(o);
  const QString ts = QDateTime::currentDateTime().toString("HH:mm:ss");
  const QString msg = QStringLiteral("[%1] [Send All] 已请求后端%2 | 指令=%3 | 字节=%4")
                        .arg(ts)
                        .arg(isStructuredAt ? QStringLiteral("高层群发") : QStringLiteral("原始群发"))
                        .arg(cmdName)
                        .arg(bytes.size());
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(msg); else appendLog(msg);
}

QString AppWindow::pickTargetIp(){
  // 若已有在 ip_combo_2 里选择的目标，优先使用
  if (!selected_ip2_.isEmpty()) return selected_ip2_;
  // 简单弹窗选择/输入目标IP
  QDialog dlg(this); dlg.setWindowTitle("选择目标设备");
  QFormLayout form(&dlg);
  QComboBox cb(&dlg); cb.setEditable(true);
  const QVector<UwbDeviceEntry> devices = collectUwbDevices(true);
  for (const auto& device : devices) {
    const QString label = device.uuid6.isEmpty() ? device.ip : QStringLiteral("%1 (%2)").arg(device.uuid6, device.ip);
    cb.addItem(label, device.ip);
  }
  if (!devices.isEmpty()) {
    cb.setCurrentIndex(0);
    if (devices.front().uuid6.isEmpty()) cb.setCurrentText(devices.front().ip);
  } else cb.setCurrentText("");
  form.addRow("设备UUID", &cb);
  QDialogButtonBox btns(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
  form.addWidget(&btns);
  QObject::connect(&btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  QObject::connect(&btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  if (dlg.exec()==QDialog::Accepted){
    const QString selectedIp = normalizeDeviceKey(cb.currentData().toString());
    if (!selectedIp.isEmpty()) return selectedIp;
    const QString typed = cb.currentText().trimmed();
    const QString exactIp = normalizeDeviceKey(typed);
    if (lastSensors_.contains(exactIp)) return exactIp;
    const QString uuid6 = normalizeUuid6(typed);
    if (uuid6.size() == 6) {
      for (const auto& device : devices) {
        if (device.uuid6 == uuid6) return device.ip;
      }
    }
    return exactIp;
  }
  return QString();
}

QStringList AppWindow::resolveUiActionTargets(bool groupSend,
                                             bool promptWhenMissing,
                                             const QString& missingTargetTitle,
                                             const QString& missingTargetText) const {
  QStringList targets;
  if (groupSend) {
    for (const auto& ip : lastSensors_) {
      if (should_send_to_ip(ip)) targets << ip;
    }
  } else {
    targets = selected_ips2_;
    if (targets.isEmpty()) {
      if (!selected_ip2_.isEmpty()) targets << selected_ip2_;
      else {
        const QString ip = const_cast<AppWindow*>(this)->pickTargetIp();
        if (!ip.isEmpty()) targets << ip;
      }
    }
  }
  targets.removeAll(QString());
  targets.removeDuplicates();
  if (targets.isEmpty() && promptWhenMissing) {
    QMessageBox::warning(const_cast<AppWindow*>(this), missingTargetTitle, missingTargetText);
  }
  return targets;
}

bool AppWindow::sendStructuredSensorAtCommandRequest(const QString& templateName,
                                                    const QString& paramToken,
                                                    const QStringList& targets,
                                                    bool applyToAll,
                                                    const QString& requestId) {
  if (!(sock_ && sock_->state() == QAbstractSocket::ConnectedState)) {
    appendLog(QStringLiteral("backend 未连接，无法下发传感器 AT 指令"));
    return false;
  }
  QJsonObject params;
  params.insert(QStringLiteral("templateName"), templateName.trimmed());
  params.insert(QStringLiteral("paramValue"), paramToken.trimmed());
  if (applyToAll) {
    params.insert(QStringLiteral("applyToAll"), true);
  } else {
    params.insert(QStringLiteral("targets"), QJsonArray::fromStringList(targets));
  }
  QJsonObject request;
  request.insert(QStringLiteral("kind"), QStringLiteral("request"));
  request.insert(QStringLiteral("id"), requestId);
  request.insert(QStringLiteral("action"), QStringLiteral("send_sensor_at_command"));
  request.insert(QStringLiteral("params"), params);
  sendJson(request);
  return true;
}

void AppWindow::onSendOne(){
  const QString rawInput = ui_.textEdit_3 ? ui_.textEdit_3->toPlainText().trimmed() : QString();
  if (rawInput.compare(QStringLiteral("SD_UPLOAD_MANIFEST"), Qt::CaseInsensitive) == 0) {
    QStringList targets = selected_ips2_;
    if (targets.isEmpty() && !selected_ip2_.isEmpty()) targets << selected_ip2_;
    if (targets.isEmpty()) {
      const QString ip = pickTargetIp();
      if (!ip.isEmpty()) targets << ip;
    }
    targets.removeAll(QString());
    targets.removeDuplicates();
    if (targets.isEmpty()) {
      appendLog(QStringLiteral("[SD] 未选择目标设备"));
      return;
    }
    prepareSdUploadDialogForNewUpload();
    QJsonObject params;
    params["targets"] = QJsonArray::fromStringList(targets);
    params["packet_size"] = 15 * 1024;
    QJsonObject request;
    request["kind"] = "request";
    request["id"] = "ui-sd-manifest-one";
    request["action"] = "sd_upload_start";
    request["params"] = params;
    sendJson(request);
    appendLog(QStringLiteral("[SD] 已请求 %1 台设备使用 Manifest 协议上传").arg(targets.size()));
    return;
  }
  const QByteArray bytes = parseHexTextEdit();
  if (bytes.isEmpty()){ appendLog("发送内容为空或格式错误"); return; }
  QStringList targets = selected_ips2_;
  if (targets.isEmpty()){
    if (!selected_ip2_.isEmpty()) targets << selected_ip2_;
    else {
      const QString ip = pickTargetIp();
      if (!ip.isEmpty()) targets << ip;
    }
  }
  if (targets.isEmpty()){ appendLog("未选择目标设备"); return; }
  ParsedUiAtCommand parsedAt;
  const bool isStructuredAt = parseUiAtPacket(bytes, &parsedAt);
  const QString cmdName = isStructuredAt ? parsedAt.description : QStringLiteral("自定义/未知指令");
  // 若是 AT+FILE 0x1FFF，设置自动弹窗窗口的时间窗（90秒）
  if (isStructuredAt && parsedAt.templateName == QStringLiteral("AT+FILE") && parsedAt.paramValue == 0x1FFFu){
    prepareSdUploadDialogForNewUpload(90);
  }
  if (isStructuredAt) {
    QJsonObject p;
    p["templateName"] = parsedAt.templateName;
    p["paramValue"] = parsedAt.paramToken;
    p["targets"] = QJsonArray::fromStringList(targets);
    QJsonObject o;
    o["kind"] = "request";
    o["id"] = "ui-send";
    o["action"] = "send_sensor_at_command";
    o["params"] = p;
    sendJson(o);
  } else {
    for (const QString& ip : targets){
      QJsonObject p; p["channel"] = "sensors"; p["ip"] = ip; p["payload"] = QString::fromLatin1(bytes.toBase64());
      QJsonObject o; o["kind"]="request"; o["id"]="ui-send"; o["action"]="send_raw"; o["params"]=p;
      sendJson(o);
    }
  }
  for (const QString& ip : targets){
    const QString disp = ip_uuid_suffix_.value(ip, ip);
    const QString ts = QDateTime::currentDateTime().toString("HH:mm:ss");
    const QString line = QStringLiteral("[%1] [Send One] -> %2 | 模式=%3 | 指令=%4 | 字节=%5")
                           .arg(ts)
                           .arg(disp)
                           .arg(isStructuredAt ? QStringLiteral("高层 AT") : QStringLiteral("原始十六进制"))
                           .arg(cmdName)
                           .arg(bytes.size());
    if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(line); else appendLog(line);
  }
  const QString ts = QDateTime::currentDateTime().toString("HH:mm:ss");
  const QString sum = QStringLiteral("[%1] [Send One] 完成，目标数=%2，每台字节=%3，模式=%4，指令=%5")
                        .arg(ts)
                        .arg(targets.size())
                        .arg(bytes.size())
                        .arg(isStructuredAt ? QStringLiteral("高层 AT") : QStringLiteral("原始十六进制"))
                        .arg(cmdName);
  if (ui_.sys_status_texts_3) ui_.sys_status_texts_3->append(sum); else appendLog(sum);
}

QByteArray AppWindow::buildAtPacketFromText(const QString& text) const{
  ParsedUiAtCommand parsed;
  if (!parseUiAtCommandText(text, &parsed)) return {};

  const QString body = parsed.templateName.startsWith(QStringLiteral("AT+"), Qt::CaseInsensitive)
    ? parsed.templateName.mid(3) : parsed.templateName;
  if (body.isEmpty() || body.size() > 4) return {};

  QByteArray packet(19, 0);
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = 0;
  const QByteArray commandBytes = body.toUpper().toLatin1();
  for (int i = 0; i < commandBytes.size(); ++i) packet[4 + i] = commandBytes.at(i);

  if (body.compare(QStringLiteral("FILE"), Qt::CaseInsensitive) == 0
      && parsed.paramValue == 0x1FFFu) {
    for (int i = 8; i <= 14; ++i) packet[i] = static_cast<char>(0xFF);
    packet[15] = static_cast<char>(0x1F);
  } else {
    for (int i = 0; i < 8; ++i) {
      packet[8 + i] = static_cast<char>((parsed.paramValue >> (8 * i)) & 0xFFu);
    }
  }
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  return packet;
}

QByteArray AppWindow::parseHexTextEdit() const{
  if (!ui_.textEdit_3) return {};
  const QString t = ui_.textEdit_3->toPlainText().trimmed();
  if (t.isEmpty()) return {};
  QByteArray out; out.reserve(t.size()/2);
  int i=0; QString hex;
  while (i<t.size()){
    QChar c = t.at(i);
    if (c.isSpace()) { ++i; continue; }
    if ((i+1)<t.size()){
      QString b = QString(c) + t.at(i+1);
      bool ok=false; int v = b.toInt(&ok, 16);
      if (!ok) return buildAtPacketFromText(t);
      out.push_back(char(v)); i+=2;
    } else {
      // single nibble left -> invalid
      return {};
    }
  }
  return out;
}

void AppWindow::openIpPicker2AndApply(){
  // 设备选择：基于 lastSensors_ 列表（IP），后续可扩展显示 UUID
  QDialog dlg(this);
  dlg.setWindowTitle(QStringLiteral("选择设备"));
  auto layout = new QVBoxLayout(&dlg);
  auto hint = new QLabel(QStringLiteral("请选择在线设备（UUID后6位）"), &dlg);
  layout->addWidget(hint);
  auto search = new QLineEdit(&dlg);
  search->setPlaceholderText(QStringLiteral("输入UUID后缀或IP进行过滤"));
  layout->addWidget(search);
  auto table = new QTableWidget(&dlg);
  table->setColumnCount(1);
  table->horizontalHeader()->setVisible(false);
  table->verticalHeader()->setVisible(false);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setSelectionBehavior(QAbstractItemView::SelectRows);
  table->setSelectionMode(QAbstractItemView::MultiSelection);
  table->setAlternatingRowColors(true);
  auto fill = [this, table](const QString& f){
    const QString key = f.trimmed();
    QVector<UwbDeviceEntry> filteredDevices;
    for (const auto& device : collectUwbDevices(true)) {
      const QString suffix = device.uuid6;
      const QString disp = suffix.isEmpty() ? device.ip : suffix;
      if (!key.isEmpty()){
        if (!(disp.contains(key, Qt::CaseInsensitive) || device.ip.contains(key, Qt::CaseInsensitive) || suffix.contains(key, Qt::CaseInsensitive))) continue;
      }
      filteredDevices.push_back(device);
    }
    table->clearContents(); table->setRowCount(filteredDevices.size());
    for (int i=0;i<filteredDevices.size();++i){
      const auto& device = filteredDevices[i];
      const QString disp = device.uuid6.isEmpty()
        ? device.ip
        : QStringLiteral("%1  (%2)").arg(device.uuid6, device.ip);
      auto* cell = new QTableWidgetItem(disp);
      cell->setData(Qt::UserRole, device.ip);
      table->setItem(i, 0, cell);
      if (selected_ips2_.contains(device.ip) || device.ip==selected_ip2_) table->selectRow(i);
    }
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
  };
  fill(QString());
  QObject::connect(search, &QLineEdit::textChanged, &dlg, [fill](const QString& s){ fill(s); });
  table->setMinimumSize(QSize(420, 320));
  layout->addWidget(table);
  auto btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
  layout->addWidget(btns);
  QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  QObject::connect(table, &QTableWidget::itemDoubleClicked, &dlg, &QDialog::accept);
  dlg.resize(QSize(500, 380));
  if (dlg.exec()!=QDialog::Accepted) return;
  const auto selected = table->selectedItems();
  if (selected.isEmpty()) return;
  QStringList ips; ips.reserve(selected.size());
  for (auto* it : selected){ const QString ip = it->data(Qt::UserRole).toString(); if (!ip.isEmpty() && !ips.contains(ip)) ips.push_back(ip); }
  setSelectedIps2(ips);
}

void AppWindow::setSelectedIp2(const QString& ip){
  selected_ip2_ = ip.trimmed();
  selected_ips2_.clear();
  if (ui_.ip_combo_2){
    if (selected_ip2_.isEmpty()) ui_.ip_combo_2->setText(QStringLiteral("请选择设备"));
    else {
      const QString suffix = ip_uuid_suffix_.value(selected_ip2_);
      ui_.ip_combo_2->setText(suffix.isEmpty()? selected_ip2_ : suffix);
    }
  }
}

void AppWindow::setSelectedIps2(const QStringList& ips){
  selected_ips2_.clear();
  for (const auto& ip : ips){ const QString v=ip.trimmed(); if (!v.isEmpty() && !selected_ips2_.contains(v)) selected_ips2_.push_back(v); }
  if (selected_ips2_.isEmpty()) selected_ip2_.clear(); else selected_ip2_ = selected_ips2_.front();
  if (ui_.ip_combo_2){
    if (selected_ips2_.isEmpty()) ui_.ip_combo_2->setText(QStringLiteral("请选择设备"));
    else {
      QStringList suffixes; suffixes.reserve(selected_ips2_.size());
      for (const auto& ip : selected_ips2_){ const QString sfx = ip_uuid_suffix_.value(ip); suffixes.push_back(sfx.isEmpty()? ip : sfx); }
      QString text;
      if (suffixes.size()<=3) text = suffixes.join(", ");
      else text = suffixes.mid(0,3).join(", ") + QStringLiteral(" … 共%1台").arg(suffixes.size());
      ui_.ip_combo_2->setText(text);
    }
  }
}

void AppWindow::onChooseCmdTemplate(){
  QDialog dlg(this);
  dlg.setWindowTitle(QStringLiteral("选择AT指令"));
  auto layout = new QVBoxLayout(&dlg);
  auto hint = new QLabel(QStringLiteral("每个分类占一行深蓝色表头，下面每行显示 3 条指令；双击任意指令即可选择。"), &dlg);
  layout->addWidget(hint);

  auto searchEdit = new QLineEdit(&dlg);
  searchEdit->setPlaceholderText(QStringLiteral("搜索全部分类中的功能说明或指令模板（大小写不敏感）"));
  layout->addWidget(searchEdit);

  QStringList categories;
  for (const auto& item : cmd_templates) {
    const QString category = QString::fromStdString(item.category);
    if (!category.isEmpty() && !categories.contains(category)) categories.push_back(category);
  }

  auto table = new QTableWidget(&dlg);
  table->setColumnCount(3);
  table->horizontalHeader()->setVisible(false);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setSelectionBehavior(QAbstractItemView::SelectItems);
  table->setSelectionMode(QAbstractItemView::SingleSelection);
  table->setAlternatingRowColors(true);
  table->verticalHeader()->setVisible(false);
  table->setShowGrid(true);
  table->setStyleSheet(
    QStringLiteral("QTableWidget { background: #FFFFFF; alternate-background-color: #F7FAFC; "
                   "gridline-color: #D7E1EB; border: 1px solid #CAD8E6; "
                   "border-radius: 8px; padding: 4px; }"
                   "QTableWidget::item { padding: 10px 14px; }"
                   "QTableWidget::item:selected { background: #C7E3F7; color: #183B56; "
                   "border: 1px solid #78B5DC; }"));

  auto fillTable = [this, table, categories](const QString& filter){
    table->clearContents();
    table->clearSpans();
    struct CategoryGroup {
      QString category;
      std::vector<const CmdTemplate*> commands;
    };
    std::vector<CategoryGroup> groups;
    const QString f = filter.trimmed();
    for (const QString& category : categories) {
      CategoryGroup group{category, {}};
      for (const auto& t : cmd_templates){
        if (QString::fromStdString(t.category) != category) continue;
        const QString name = QString::fromStdString(t.name);
        const QString desc = QString::fromStdString(t.desc);
        const QString raw  = QString::fromStdString(t.raw);
        if (raw.isEmpty() || (tunnelCommand_ && !raw.startsWith(QStringLiteral("AT+"), Qt::CaseInsensitive))) continue;
        if (f.isEmpty() || name.contains(f, Qt::CaseInsensitive) || desc.contains(f, Qt::CaseInsensitive)
            || raw.contains(f, Qt::CaseInsensitive)) group.commands.push_back(&t);
      }
      if (!group.commands.empty()) groups.push_back(std::move(group));
    }

    int totalRows = 0;
    for (const auto& group : groups) {
      totalRows += 1 + (static_cast<int>(group.commands.size()) + 2) / 3;
    }
    table->setRowCount(totalRows);

    QTableWidgetItem* firstCommandCell = nullptr;
    int tableRow = 0;
    for (const auto& group : groups) {
      auto* categoryCell = new QTableWidgetItem(group.category);
      categoryCell->setTextAlignment(Qt::AlignCenter);
      categoryCell->setForeground(QBrush(Qt::white));
      categoryCell->setBackground(QColor(QStringLiteral("#14558A")));
      QFont categoryFont = categoryCell->font();
      categoryFont.setBold(true);
      categoryFont.setPointSize(17);
      categoryCell->setFont(categoryFont);
      categoryCell->setForeground(QBrush(Qt::white));
      categoryCell->setBackground(QColor(QStringLiteral("#23679A")));
      categoryCell->setFlags(categoryCell->flags() & ~Qt::ItemIsSelectable);
      table->setItem(tableRow, 0, categoryCell);
      table->setSpan(tableRow, 0, 1, 3);
      table->setRowHeight(tableRow, 46);
      ++tableRow;

      for (int index = 0; index < static_cast<int>(group.commands.size()); ++index) {
        const auto* tp = group.commands[static_cast<std::size_t>(index)];
        const QString display = QString::fromStdString(!tp->desc.empty() ? tp->desc : tp->name);
        const QString raw = QString::fromStdString(tp->raw);
        const QString tooltip = QStringLiteral("%1\n指令模板：%2").arg(display, raw);
        auto* cell = new QTableWidgetItem(display);
        cell->setTextAlignment(Qt::AlignCenter);
        QFont commandFont = cell->font();
        commandFont.setPointSize(13);
        cell->setFont(commandFont);
        cell->setToolTip(tooltip);
        cell->setData(Qt::UserRole, raw);
        table->setItem(tableRow + index / 3, index % 3, cell);
        if (!firstCommandCell) firstCommandCell = cell;
      }
      tableRow += (static_cast<int>(group.commands.size()) + 2) / 3;
      for (int row = tableRow - (static_cast<int>(group.commands.size()) + 2) / 3; row < tableRow; ++row) {
        table->setRowHeight(row, 58);
      }
    }
    if (firstCommandCell) table->setCurrentItem(firstCommandCell);
  };

  fillTable(QString());
  QObject::connect(searchEdit, &QLineEdit::textChanged, &dlg, [fillTable](const QString& s){ fillTable(s); });
  table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  table->verticalHeader()->setDefaultSectionSize(58);
  table->setMinimumSize(QSize(900, 500));
  layout->addWidget(table);

  auto btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
  layout->addWidget(btns);
  QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  QObject::connect(table, &QTableWidget::itemDoubleClicked, &dlg, [&dlg](QTableWidgetItem* item) {
    if (item && !item->data(Qt::UserRole).toString().isEmpty()) dlg.accept();
  });

  dlg.resize(QSize(1200, 800));
  const bool wasWaveProcessingPaused = ui_.multi_channel_wave
    && ui_.multi_channel_wave->property("pause_wave_processing").toBool();
  if (ui_.multi_channel_wave) {
    ui_.multi_channel_wave->setProperty("pause_wave_processing", true);
  }
  const int dialogResult = dlg.exec();
  if (ui_.multi_channel_wave) {
    ui_.multi_channel_wave->setProperty("pause_wave_processing", wasWaveProcessingPaused);
    if (!wasWaveProcessingPaused) scheduleWavePlotRefresh(true);
  }
  if (dialogResult != QDialog::Accepted) return;
  QTableWidgetItem* cur = table->currentItem();
  if (!cur){
    const auto selected = table->selectedItems();
    if (!selected.isEmpty()) cur = selected.first();
  }
  if (!cur) return;
  const QString raw = cur->data(Qt::UserRole).toString();
  if (raw.isEmpty()) return;
  if (tunnelCommand_) tunnelCommand_->setText(raw);
  else applyRawTemplateToTextEdit(raw);
}

void AppWindow::applyRawTemplateToTextEdit(const QString& raw){
  if (!ui_.textEdit_3){ return; }
  if (raw.isEmpty()) { ui_.textEdit_3->clear(); return; }
  if (raw.trimmed().compare(QStringLiteral("SD_UPLOAD_MANIFEST"), Qt::CaseInsensitive) == 0) {
    if (ui_.pushButton_3) {
      ui_.pushButton_3->setText(QStringLiteral("SD Manifest 协议上传"));
      ui_.pushButton_3->setToolTip(QStringLiteral("当前指令：SD Manifest 协议上传"));
    }
    ui_.textEdit_3->setText(QStringLiteral("SD_UPLOAD_MANIFEST"));
    return;
  }
  const QByteArray packet = buildAtPacketFromText(raw);
  if (packet.size() != 19) { ui_.textEdit_3->clear(); return; }

  ParsedUiAtCommand parsed;
  parseUiAtCommandText(raw, &parsed);
  const QString selectedName = parsed.description.isEmpty()
    ? describeUiAtCommand(parsed.templateName, parsed.paramValue) : parsed.description;
  const QStringList parts = raw.trimmed().split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
  QString displayCommand = parts.isEmpty() ? raw.trimmed() : parts.first();
  if (displayCommand.startsWith(QStringLiteral("AT+"), Qt::CaseInsensitive)) displayCommand = displayCommand.mid(3);
  if (parts.size() > 1) displayCommand += QStringLiteral(" ") + parts.at(1);

  if (ui_.pushButton_3) {
    ui_.pushButton_3->setText(selectedName.isEmpty() ? displayCommand : selectedName);
    ui_.pushButton_3->setToolTip(QStringLiteral("当前指令：%1\n发送时自动生成19字节AT帧").arg(raw));
  }
  if (QThread::currentThread() == qApp->thread()) {
    ui_.textEdit_3->setText(displayCommand);
  } else {
    QMetaObject::invokeMethod(ui_.textEdit_3, "setText", Qt::QueuedConnection, Q_ARG(QString, displayCommand));
  }
}
