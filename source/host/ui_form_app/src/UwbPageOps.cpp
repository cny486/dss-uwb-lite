#include "AppWindow.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScreen>
#include <QScrollArea>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>

namespace {

constexpr int kCalibrationAcceptedSampleCount = 3;
constexpr int kCalibrationNominalSampleCount = 5;
constexpr int kDefaultUwbRandomTargetsPerRound = 6;
constexpr int kMinUwbRandomTargetsPerRound = 1;
constexpr int kMaxUwbRandomTargetsPerRound = 64;

QString extractUwbUuidSuffix(QString text) {
  text = text.trimmed();
  if (text.isEmpty()) return QString();

  static const QRegularExpression legacyUuidRe(QStringLiteral("^[0-9A-Fa-f]{6}$"));
  if (legacyUuidRe.match(text).hasMatch()) return text.toUpper();

  static const QRegularExpression modernUuidRe(
    QStringLiteral("^(?:0+)?dss-[0-9]{4,6}-[A-Za-z0-9_-]+-[pPeEbB]-([0-9]{6})$"));
  const QRegularExpressionMatch modernMatch = modernUuidRe.match(text);
  if (modernMatch.hasMatch()) return modernMatch.captured(1);

  static const QRegularExpression fullHexRe(QStringLiteral("^[0-9A-Fa-f]{7,}$"));
  if (fullHexRe.match(text).hasMatch()) {
    text = text.toUpper();
    if (text.size() > 6) text = text.right(6);
    return text;
  }

  return QString();
}

QString formatElapsedDuration(qint64 elapsedMs) {
  const qint64 safeElapsedMs = std::max<qint64>(0, elapsedMs);
  const qint64 seconds = safeElapsedMs / 1000;
  const qint64 milliseconds = safeElapsedMs % 1000;
  return QStringLiteral("%1秒%2毫秒").arg(seconds).arg(milliseconds);
}

bool parseCalibrationChannelList(const QString& text, QVector<quint8>* channelsOut, QString* errorMessage = nullptr) {
  if (channelsOut) channelsOut->clear();
  if (errorMessage) errorMessage->clear();

  QString normalized = text;
  normalized.replace(QStringLiteral("，"), QStringLiteral(","));
  normalized.replace(QStringLiteral("；"), QStringLiteral(","));
  normalized.replace(QStringLiteral(";"), QStringLiteral(","));
  normalized.replace(QStringLiteral("/"), QStringLiteral(","));
  normalized.replace(QChar::fromLatin1('\n'), QChar::fromLatin1(','));
  normalized.replace(QChar::fromLatin1('\r'), QChar::fromLatin1(','));

  const QStringList rawParts = normalized.split(QStringLiteral(","), Qt::SkipEmptyParts);
  QVector<quint8> channels;
  QSet<int> seenChannels;
  for (QString part : rawParts) {
    part = part.trimmed();
    if (part.isEmpty()) continue;

    bool ok = false;
    const uint value = part.toUInt(&ok, 10);
    if (!ok || value > 255u) {
      if (errorMessage) *errorMessage = QStringLiteral("标定通道格式无效，请输入 0-255 之间的通道号，使用逗号分隔，例如 1,2,3,4。");
      return false;
    }
    if (seenChannels.contains(static_cast<int>(value))) continue;
    seenChannels.insert(static_cast<int>(value));
    channels.push_back(static_cast<quint8>(value & 0xFFu));
  }

  if (channels.isEmpty()) {
    if (errorMessage) *errorMessage = QStringLiteral("请至少填写一个标定通道，例如 1,2,3,4。");
    return false;
  }

  if (channelsOut) *channelsOut = channels;
  return true;
}

class RefreshingComboBox : public QComboBox {
public:
  using QComboBox::QComboBox;

  void setRefreshCallback(std::function<void()> callback) {
    refreshCallback_ = std::move(callback);
  }

protected:
  void showPopup() override {
    if (refreshCallback_) refreshCallback_();
    QComboBox::showPopup();
  }

private:
  std::function<void()> refreshCallback_;
};

QByteArray buildCalibrationModePacket(){
  QByteArray packet(19, '\0');
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = '\0';
  packet[4] = 'M'; packet[5] = 'O'; packet[6] = 'D'; packet[7] = 'E';
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  return packet;
}

QByteArray buildCalibrationDistancePacket(quint16 distanceMeters, const QString& normalizedUuid6){
  if (normalizedUuid6.size() != 6) return {};

  bool ok0 = false;
  bool ok1 = false;
  bool ok2 = false;
  const quint8 b0 = static_cast<quint8>(normalizedUuid6.mid(0, 2).toUInt(&ok0, 16));
  const quint8 b1 = static_cast<quint8>(normalizedUuid6.mid(2, 2).toUInt(&ok1, 16));
  const quint8 b2 = static_cast<quint8>(normalizedUuid6.mid(4, 2).toUInt(&ok2, 16));
  if (!(ok0 && ok1 && ok2)) return {};

  QByteArray packet(19, '\0');
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = '\0';
  packet[4] = 'D'; packet[5] = 'I'; packet[6] = 'S'; packet[7] = 'T';
  packet[8] = static_cast<char>(distanceMeters & 0xFF);
  packet[9] = static_cast<char>((distanceMeters >> 8) & 0xFF);
  packet[13] = static_cast<char>(b0);
  packet[14] = static_cast<char>(b1);
  packet[15] = static_cast<char>(b2);
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  return packet;
}

QByteArray buildUwbHostAtPacket(const char command[4], quint64 para = 0){
  QByteArray packet(19, '\0');
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = '\0';
  packet[4] = command[0]; packet[5] = command[1]; packet[6] = command[2]; packet[7] = command[3];
  for (int index = 0; index < 8; ++index) {
    packet[8 + index] = static_cast<char>((para >> (8 * index)) & 0xFF);
  }
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  return packet;
}

QByteArray buildCalibrationMeasureEndPacket(){
  QByteArray packet(19, '\0');
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = '\0';
  packet[4] = 'E'; packet[5] = 'N'; packet[6] = 'D'; packet[7] = '\x01';
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  return packet;
}

QByteArray buildCalibrationAllChannelsEndPacket(){
  QByteArray packet(19, '\0');
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = '\0';
  packet[4] = 'E'; packet[5] = 'N'; packet[6] = 'D'; packet[7] = '\x02';
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  return packet;
}

QByteArray buildCalibrationChannelPacket(quint32 totalChannelCount, quint32 currentChannel){
  const quint64 para = static_cast<quint64>(totalChannelCount)
    | (static_cast<quint64>(currentChannel) << 32);
  return buildUwbHostAtPacket("CHAN", para);
}

QByteArray buildUwbMeasureDonePacket(bool ok, int deviceCount, int distanceCount){
  QByteArray packet(19, '\0');
  packet[0] = 'A'; packet[1] = 'T'; packet[2] = '+'; packet[3] = '\0';
  packet[4] = 'U'; packet[5] = 'W'; packet[6] = 'B'; packet[7] = '1';
  packet[8] = ok ? 'O' : 'N';
  packet[9] = ok ? 'K' : 'O';
  packet[10] = static_cast<char>(std::clamp(deviceCount, 0, 255));
  packet[11] = static_cast<char>(std::clamp(distanceCount, 0, 255));
  packet[16] = 'E'; packet[17] = 'A'; packet[18] = 'T';
  return packet;
}

QString bytesToUpperHex(const QByteArray& data){
  QString hex;
  hex.reserve(data.size() * 3);
  for (unsigned char byte : data) {
    hex += QStringLiteral("%1 ").arg(byte, 2, 16, QLatin1Char('0')).toUpper();
  }
  return hex.trimmed();
}

bool parseUuidAddr24(QString uuid6, quint32* addrOut){
  uuid6 = extractUwbUuidSuffix(uuid6).trimmed().toUpper();
  if (uuid6.size() != 6) return false;
  bool ok = false;
  const quint32 value = uuid6.toUInt(&ok, 16);
  if (!ok || value > 0xFFFFFFu) return false;
  if (addrOut) *addrOut = value;
  return true;
}

} // namespace

void AppWindow::sendUwbHostControlPacket(const QByteArray& payload,
                                         const QString& requestId,
                                         const QString& responseLabel) {
  QJsonObject params;
  params["channel"] = "uwb";
  params["payload"] = QString::fromLatin1(payload.toBase64());

  QJsonObject req;
  req["kind"] = "request";
  req["id"] = requestId;
  req["action"] = "broadcast_raw";
  req["params"] = params;
  if (!responseLabel.isEmpty()) {
    pendingUwbHostControlRequests_[requestId] = responseLabel;
  }
  sendJson(req);
}

void AppWindow::sendUwbMeasureDoneNotification(bool ok,
                                               int deviceCount,
                                               int distanceCount,
                                               const QString& requestId,
                                               const QString& scopeTag,
                                               const QString& contextText) {
  const QByteArray packet = buildUwbMeasureDonePacket(ok, deviceCount, distanceCount);
  const QString responseLabel = contextText.isEmpty()
    ? QStringLiteral("UWB1 测距完成通知")
    : QStringLiteral("%1 UWB1 测距完成通知").arg(contextText);
  sendUwbHostControlPacket(packet, requestId, responseLabel);

  const QString prefix = scopeTag.isEmpty() ? QStringLiteral("[UWB]") : QStringLiteral("[%1]").arg(scopeTag);
  const QString message = QStringLiteral("%1 已发送 UWB1 -> ack=%2 device_count=%3 distance_count=%4 HEX=%5")
    .arg(prefix)
    .arg(ok ? QStringLiteral("OK") : QStringLiteral("NO"))
    .arg(deviceCount)
    .arg(distanceCount)
    .arg(bytesToUpperHex(packet));
  if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(message);
  else appendLog(message);
}

bool AppWindow::calibrationMeasurementsComplete() const {
  if (!calibrationSessionActive_ || calibrationUuidByCoord_.isEmpty()) return false;
  for (auto it = calibrationUuidByCoord_.constBegin(); it != calibrationUuidByCoord_.constEnd(); ++it) {
    if (calibrationSamplesByCoord_.value(it.key()).size() < kCalibrationNominalSampleCount) return false;
  }
  return true;
}

void AppWindow::scheduleCalibrationMeasureEnd(int delayMs) {
  if (!calibrationSessionActive_ || calibrationMeasureEndSent_ || calibrationMeasureEndPending_) {
    return;
  }
  calibrationMeasureEndPending_ = true;
  if (ui_.sys_status_texts_6) {
    ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 已安排在 %1ms 后发送标定结束指令 END1，避免与本轮结果回收/下一轮通道切换重叠。").arg(std::max(0, delayMs)));
  }
  QTimer::singleShot(std::max(0, delayMs), this, [this]() {
    calibrationMeasureEndPending_ = false;
    if (!calibrationSessionActive_ || calibrationMeasureEndSent_) {
      return;
    }
    sendCalibrationMeasureEnd(false);
  });
}

void AppWindow::sendCalibrationMeasureEnd(bool manualTrigger) {
  if (manualTrigger) {
    calibrationMeasureEndPending_ = false;
  }
  if (!manualTrigger && !calibrationSessionActive_) {
    return;
  }
  if (!manualTrigger && calibrationMeasureEndSent_) {
    const QString message = QStringLiteral("标定结束指令 END1 已发送，无需重复发送。");
    if (calibrationStatusLabel_) calibrationStatusLabel_->setText(message);
    if (ui_.sys_status_texts_6) ui_.sys_status_texts_6->append(QStringLiteral("[CAL] %1").arg(message));
    return;
  }

  const QByteArray endPacket = buildCalibrationMeasureEndPacket();
  sendUwbHostControlPacket(endPacket,
    manualTrigger ? QStringLiteral("ui-calibration-measure-done-manual")
                  : QStringLiteral("ui-calibration-measure-done-auto"),
    QStringLiteral("标定结束指令 END1"));
  if (!manualTrigger) calibrationMeasureEndSent_ = true;

  const QString message = manualTrigger
    ? QStringLiteral("已发送标定结束指令 END1。HEX=%1").arg(bytesToUpperHex(endPacket))
    : QStringLiteral("本轮标定测距已满足结束条件，已自动发送标定结束指令 END1。HEX=%1").arg(bytesToUpperHex(endPacket));
  if (calibrationStatusLabel_) calibrationStatusLabel_->setText(message);
  if (ui_.sys_status_texts_6) {
    ui_.sys_status_texts_6->append(QStringLiteral("[CAL] %1").arg(message));
  }
}

bool AppWindow::selectHammerModeTargets(const QVector<UwbDeviceEntry>& devices,
                                        const QString& anchorUuid,
                                        QVector<int>* stationTargetIndicesOut,
                                        QVector<int>* randomTargetIndicesOut,
                                        QStringList* stationUuidsOut,
                                        QStringList* randomUuidsOut,
                                        QString* errorMessage) const {
  if (stationTargetIndicesOut) stationTargetIndicesOut->clear();
  if (randomTargetIndicesOut) randomTargetIndicesOut->clear();
  if (stationUuidsOut) stationUuidsOut->clear();
  if (randomUuidsOut) randomUuidsOut->clear();
  if (errorMessage) errorMessage->clear();

  const QString normalizedAnchorUuid = normalizeUuid6(anchorUuid);
  if (normalizedAnchorUuid.size() != 6) {
    if (errorMessage) *errorMessage = QStringLiteral("请输入有效的锤击点 UUID。");
    return false;
  }

  const QStringList configuredStationUuids = effectiveKnownBaseStationUuids();

  if (configuredStationUuids.isEmpty()) {
    if (errorMessage) *errorMessage = QStringLiteral("请先在 choose_uuid 中记录基站，或先完成一次标定并保存基站，再进入锤击模式。");
    return false;
  }

  QHash<QString, int> indexByUuid;
  for (int index = 0; index < devices.size(); ++index) {
    indexByUuid.insert(normalizeUuid6(devices[index].uuid6), index);
  }

  QSet<QString> stationUuidSet;
  QVector<int> stationIndices;
  QStringList stationUuids;
  QStringList missingStations;
  for (const QString& rawStationUuid : configuredStationUuids) {
    const QString stationUuid = normalizeUuid6(rawStationUuid);
    if (stationUuid.size() != 6 || stationUuidSet.contains(stationUuid)) continue;
    stationUuidSet.insert(stationUuid);
    const auto it = indexByUuid.constFind(stationUuid);
    if (it == indexByUuid.constEnd()) {
      missingStations.push_back(stationUuid);
      continue;
    }
    if (stationUuid == normalizedAnchorUuid) continue;
    stationIndices.push_back(it.value());
    stationUuids.push_back(stationUuid);
  }

  if (!missingStations.isEmpty()) {
    if (errorMessage) {
      *errorMessage = QStringLiteral("以下基站当前不在线或未拿到 UUID：%1").arg(missingStations.join(QStringLiteral(", ")));
    }
    return false;
  }
  if (stationIndices.isEmpty()) {
    if (errorMessage) *errorMessage = QStringLiteral("当前没有可用于锤击测距的在线基站。锤击点不能作为唯一基站。");
    return false;
  }

  QVector<int> randomCandidates;
  for (int index = 0; index < devices.size(); ++index) {
    const QString uuid = normalizeUuid6(devices[index].uuid6);
    if (uuid == normalizedAnchorUuid || stationUuidSet.contains(uuid)) continue;
    randomCandidates.push_back(index);
  }

  for (int index = randomCandidates.size() - 1; index > 0; --index) {
    const int swapIndex = QRandomGenerator::global()->bounded(index + 1);
    randomCandidates.swapItemsAt(index, swapIndex);
  }

  QVector<int> randomIndices;
  QStringList randomUuids;
  for (int targetIndex : randomCandidates) {
    randomIndices.push_back(targetIndex);
    randomUuids.push_back(normalizeUuid6(devices[targetIndex].uuid6));
  }

  if (stationTargetIndicesOut) *stationTargetIndicesOut = stationIndices;
  if (randomTargetIndicesOut) *randomTargetIndicesOut = randomIndices;
  if (stationUuidsOut) *stationUuidsOut = stationUuids;
  if (randomUuidsOut) *randomUuidsOut = randomUuids;
  return true;
}

int AppWindow::uwbRandomTargetsPerRound() const {
  QSettings settings(QStringLiteral("dss"), QStringLiteral("uwb_station_lite"));
  const int configured = settings.value(QStringLiteral("uwb/randomTargetsPerRound"), kDefaultUwbRandomTargetsPerRound).toInt();
  return std::clamp(configured, kMinUwbRandomTargetsPerRound, kMaxUwbRandomTargetsPerRound);
}

void AppWindow::setUwbRandomTargetsPerRound(int value) {
  const int clamped = std::clamp(value, kMinUwbRandomTargetsPerRound, kMaxUwbRandomTargetsPerRound);
  QSettings settings(QStringLiteral("dss"), QStringLiteral("uwb_station_lite"));
  settings.setValue(QStringLiteral("uwb/randomTargetsPerRound"), clamped);
  settings.sync();
}

void AppWindow::onChooseUuidClicked(){
  requestList();
  QEventLoop listLoop;
  QTimer::singleShot(350, &listLoop, &QEventLoop::quit);
  listLoop.exec();

  const QVector<UwbDeviceEntry> devices = collectUwbDevices();
  constexpr int kMaxStationCount = 8;

  QDialog dlg(this);
  dlg.setWindowTitle(QStringLiteral("选择 UWB 基站 UUID"));
  dlg.resize(980, 520);
  dlg.setMinimumSize(980, 520);

  auto* root = new QVBoxLayout(&dlg);
  auto* tip = new QLabel(QStringLiteral("将按你本次实际填写的行数应用一套 UWB 基站坐标，并直接下发给内嵌 UWB 视图；当前支持最多 8 行。窗口每次打开均为空白，不记录或自动回填上一次的基站。未填写 UUID 的行不会应用，手动输入 UUID 时优先使用手动值。"), &dlg);
  tip->setWordWrap(true);
  root->addWidget(tip);

  auto* grid = new QGridLayout();
  grid->addWidget(new QLabel(QStringLiteral("基站"), &dlg), 0, 0);
  grid->addWidget(new QLabel(QStringLiteral("UUID 下拉框"), &dlg), 0, 1);
  grid->addWidget(new QLabel(QStringLiteral("X"), &dlg), 0, 2);
  grid->addWidget(new QLabel(QStringLiteral("Y"), &dlg), 0, 3);
  grid->addWidget(new QLabel(QStringLiteral("手动输入 UUID"), &dlg), 0, 4);

  QComboBox* uuidCombos[kMaxStationCount] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
  QDoubleSpinBox* xSpins[kMaxStationCount] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
  QDoubleSpinBox* ySpins[kMaxStationCount] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
  QLineEdit* manualEdits[kMaxStationCount] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

  for (int row = 0; row < kMaxStationCount; ++row) {
    auto* baseLabel = new QLabel(QStringLiteral("基站%1：").arg(row + 1), &dlg);
    auto* combo = new QComboBox(&dlg);
    auto* xSpin = new QDoubleSpinBox(&dlg);
    auto* ySpin = new QDoubleSpinBox(&dlg);
    auto* manualEdit = new QLineEdit(&dlg);

    combo->setMinimumWidth(220);
    combo->addItem(QStringLiteral("请选择 UUID"), QString());
    if (devices.isEmpty()) {
      combo->addItem(QStringLiteral("无可用 UUID，请手动输入"), QString());
    } else {
      for (const auto& dev : devices) {
        combo->addItem(QStringLiteral("%1 (%2)").arg(dev.uuid6, dev.ip), dev.uuid6);
      }
    }

    xSpin->setDecimals(6);
    ySpin->setDecimals(6);
    xSpin->setRange(-1000000.0, 1000000.0);
    ySpin->setRange(-1000000.0, 1000000.0);
    manualEdit->setPlaceholderText(QStringLiteral("例如 123456"));

    uuidCombos[row] = combo;
    xSpins[row] = xSpin;
    ySpins[row] = ySpin;
    manualEdits[row] = manualEdit;

    grid->addWidget(baseLabel, row + 1, 0);
    grid->addWidget(combo, row + 1, 1);
    grid->addWidget(xSpin, row + 1, 2);
    grid->addWidget(ySpin, row + 1, 3);
    grid->addWidget(manualEdit, row + 1, 4);
  }

  root->addLayout(grid);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, Qt::Horizontal, &dlg);
  buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("应用并下发到内嵌 UWB"));
  root->addWidget(buttons);
  QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

  if (dlg.exec() != QDialog::Accepted) return;

  QVector<QJsonObject> stationParams;
  stationParams.reserve(kMaxStationCount);
  QSet<QString> seenStationUuids;
  for (int stationIndex = 0; stationIndex < kMaxStationCount; ++stationIndex) {
    const QString manualUuid = normalizeUuid6(manualEdits[stationIndex]->text());
    const QString comboUuid = normalizeUuid6(uuidCombos[stationIndex]->currentData().toString());
    const QString finalUuid = manualUuid.isEmpty() ? comboUuid : manualUuid;
    if (finalUuid.isEmpty()) continue;
    if (finalUuid.size() != 6) {
      showSafeWarning(this, QStringLiteral("UUID 无效"), QStringLiteral("基站%1 的 UUID 必须是 6 位十六进制，未填写则留空." ).arg(stationIndex + 1));
      return;
    }
    if (seenStationUuids.contains(finalUuid)) {
      showSafeWarning(this, QStringLiteral("UUID 重复"), QStringLiteral("基站 UUID 不能重复，请重新选择。"));
      return;
    }
    seenStationUuids.insert(finalUuid);
    QJsonObject station;
    station["station_id"] = QString::number(stationIndex);
    station["uuid6"] = finalUuid;
    station["x"] = xSpins[stationIndex]->value();
    station["y"] = ySpins[stationIndex]->value();
    stationParams.push_back(station);
  }

  if (stationParams.isEmpty()) {
    showSafeWarning(this, QStringLiteral("缺少基站"), QStringLiteral("请至少填写一行基站 UUID 后再发送。"));
    return;
  }

  uwbBaseStationUuids_.clear();
  uwbBaseStations_.clear();
  for (const auto& station : stationParams) {
    const QString uuid6 = station.value("uuid6").toString();
    uwbBaseStationUuids_.push_back(uuid6);

    UwbBaseStationConfig baseStation;
    baseStation.uuid6 = uuid6;
    baseStation.x = station.value("x").toDouble();
    baseStation.y = station.value("y").toDouble();
    uwbBaseStations_.push_back(baseStation);
  }
  uwbCloudSolveSessionId_ = QStringLiteral("%1-solve-%2")
    .arg(uwbCloudSessionId_.isEmpty() ? QStringLiteral("ui-uwb") : uwbCloudSessionId_)
    .arg(QDateTime::currentMSecsSinceEpoch());
  uwbCloudMeasureSessionId_ = QStringLiteral("%1-measure-0").arg(uwbCloudSolveSessionId_);
  uwbCloudRangeSeq_ = 0;
  uwbViewConfigApplied_ = false;
  applyUwbViewConfig();
  const bool embeddedConfigReady = uwbBaseStations_.size() >= 3 && uwbViewConfigApplied_;

  if (ui_.sys_status_texts_6) {
    ui_.sys_status_texts_6->append(embeddedConfigReady
      ? QStringLiteral("[UWB_CFG] 本次已应用 %1 个基站坐标，并已下发给内嵌 UWB 视图。").arg(uwbBaseStations_.size())
      : QStringLiteral("[UWB_CFG] 本次已应用 %1 个基站坐标；内嵌 UWB 视图至少需要 3 个有效基站后才会生效。").arg(uwbBaseStations_.size()));
    ui_.sys_status_texts_6->append(QStringLiteral("[UWB_CFG] 本次基站 UUID：%1；send_uwb 勾选基站优先模式时将在本次运行中使用")
      .arg(uwbBaseStationUuids_.join(QStringLiteral(", "))));
    for (const auto& station : stationParams) {
      ui_.sys_status_texts_6->append(QStringLiteral("[UWB_CFG] 基站%1 -> UUID=%2 X=%3 Y=%4")
        .arg(station.value("station_id").toString())
        .arg(station.value("uuid6").toString())
        .arg(QString::number(station.value("x").toDouble(), 'f', 6))
        .arg(QString::number(station.value("y").toDouble(), 'f', 6)));
    }
  }
}

void AppWindow::onCalibrationModeClicked(){
  if (tunnelMeasuring_ || !tunnelTrackedRobots_.isEmpty()) {
    showSafeWarning(this, QStringLiteral("设备正在测距"), QStringLiteral("请先停止连续定位并等待当前测距结束，再进入标定模式。"));
    return;
  }
  waitForUwbUuidRefresh();
  const QVector<UwbDeviceEntry> devices = collectUwbDevices();
  clearCalibrationUwb2Feedback();

  auto sendUwbBroadcastPacket = [this](const QByteArray& payload, const QString& requestId){
    QJsonObject params;
    params["channel"] = "uwb";
    params["payload"] = QString::fromLatin1(payload.toBase64());

    QJsonObject req;
    req["kind"] = "request";
    req["id"] = requestId;
    req["action"] = "broadcast_raw";
    req["params"] = params;
    sendJson(req);
  };

  auto setBackendCalibrationMode = [this](bool active, const QString& requestId) {
    QJsonObject params;
    params.insert(QStringLiteral("active"), active);
    if (active) {
      params.insert(QStringLiteral("ttl_ms"), 30 * 60 * 1000);
    }
    QJsonObject req;
    req.insert(QStringLiteral("kind"), QStringLiteral("request"));
    req.insert(QStringLiteral("id"), requestId);
    req.insert(QStringLiteral("action"), QStringLiteral("set_uwb_calibration_mode"));
    req.insert(QStringLiteral("params"), params);
    sendJson(req);
  };

  const QByteArray modePacket = buildCalibrationModePacket();
  (void)modePacket;
  if (false && ui_.sys_status_texts_6) {
    ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 已进入标定流程；旧版外部上位机兼容指令已在后台尝试发送"));
    ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 内嵌标定主流程不下发/等待 MODE/DIST/CHAN；后续由 UI 触发测距，backend 计算标定。"));
  }
  if (ui_.sys_status_texts_6) {
    ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 已进入内嵌标定流程；点击“发送全部标定距离”后，UI 将触发 0m 锚点到各距离点的测距，backend 计算并保存标定结果。"));
  }

  auto* dlg = new QDialog(this);
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  // Keep the Lite positioning and control pages idle until calibration closes.
  dlg->setWindowModality(tunnelTabs_ ? Qt::WindowModal : Qt::NonModal);
  dlg->setWindowTitle(QStringLiteral("标定模式距离下发"));
  const QRect available = (screen() ? screen()->availableGeometry() : QApplication::primaryScreen()->availableGeometry());
  const int dialogWidth = std::min(1040, std::max(860, available.width() - 80));
  const int dialogHeight = std::min(760, std::max(520, available.height() - 80));
  dlg->resize(dialogWidth, dialogHeight);
  dlg->setMinimumSize(std::min(860, dialogWidth), std::min(520, dialogHeight));
  dlg->move(available.center() - dlg->rect().center());

  connect(dlg, &QDialog::destroyed, this, [this, setBackendCalibrationMode]() {
    setBackendCalibrationMode(false, QStringLiteral("ui-calibration-dialog-destroyed"));
    calibrationSessionActive_ = false;
    calibrationStatusLabel_ = nullptr;
    calibrationMeasureEndSent_ = false;
    calibrationMeasureEndPending_ = false;
    calibrationAnchorUuid_.clear();
    calibrationExpectedCoords_.clear();
    calibrationCoordByTargetAddr_.clear();
    calibrationUuidByCoord_.clear();
    calibrationSamplesByCoord_.clear();
    calibrationArchiveMeasurements_.clear();
    calibrationUwb2ResultsByCoord_.clear();
    calibrationBackendResultsByKey_.clear();
    calibrationUwb2BatchReported_ = false;
  });

  auto* root = new QVBoxLayout(dlg);
  auto* tip = new QLabel(QStringLiteral("已进入标定流程。下面 8 行分别对应 0m、3m、6m、9m、12m、15m、18m、21m；每行可从 UUID 下拉框选择，也可手动输入 6 位 UUID。每个通道内每个距离点最多测 5 组，其中拿到 3 组有效结果就视为该点通过。旧版外部上位机 DIST 兼容指令会在后台尝试发送。"), dlg);
  tip->setWordWrap(true);
  root->addWidget(tip);

  auto* scrollArea = new QScrollArea(dlg);
  scrollArea->setWidgetResizable(true);
  scrollArea->setFrameShape(QFrame::NoFrame);
  root->addWidget(scrollArea, 1);

  auto* content = new QWidget(scrollArea);
  auto* contentLayout = new QVBoxLayout(content);
  contentLayout->setContentsMargins(0, 0, 0, 0);
  contentLayout->setSpacing(10);
  scrollArea->setWidget(content);

  auto* grid = new QGridLayout();
  grid->addWidget(new QLabel(QStringLiteral("距离"), dlg), 0, 0);
  grid->addWidget(new QLabel(QStringLiteral("UUID 下拉框"), dlg), 0, 1);
  grid->addWidget(new QLabel(QStringLiteral("手动输入 UUID6"), dlg), 0, 2);

  const QVector<int> distances = {0, 3, 6, 9, 12, 15, 18, 21};
  QVector<QComboBox*> uuidCombos;
  QVector<QLineEdit*> manualEdits;
  uuidCombos.reserve(distances.size());
  manualEdits.reserve(distances.size());
  for (int row = 0; row < distances.size(); ++row) {
    const int distanceMeters = distances[row];
    auto* distanceLabel = new QLabel(QStringLiteral("%1m").arg(distanceMeters), dlg);
    auto* uuidCombo = new QComboBox(dlg);
    auto* manualEdit = new QLineEdit(dlg);

    uuidCombo->setMinimumWidth(240);
    uuidCombo->addItem(QStringLiteral("请选择 UUID"), QString());
    for (const auto& dev : devices) {
      uuidCombo->addItem(QStringLiteral("%1 (%2)").arg(dev.uuid6, dev.ip), dev.uuid6);
    }

    manualEdit->setPlaceholderText(QStringLiteral("例如 123456，手动输入优先"));
    uuidCombos.push_back(uuidCombo);
    manualEdits.push_back(manualEdit);

    grid->addWidget(distanceLabel, row + 1, 0);
    grid->addWidget(uuidCombo, row + 1, 1);
    grid->addWidget(manualEdit, row + 1, 2);
  }

  contentLayout->addLayout(grid);

  auto* statusLabel = new QLabel(QStringLiteral("请先填写 0m 锚点和至少一个目标 UUID，然后统一发送。每个通道内每个距离点按 5 取 3 判定通过。"), dlg);
  statusLabel->setWordWrap(true);
  contentLayout->addWidget(statusLabel);

  auto* channelRow = new QHBoxLayout();
  auto* calibrationChannelLabel = new QLabel(QStringLiteral("标定通道:"), dlg);
  auto* calibrationChannelEdit = new QLineEdit(dlg);
  calibrationChannelEdit->setPlaceholderText(QStringLiteral("例如 1,2,3,4"));
  calibrationChannelEdit->setText(QStringLiteral("4"));
  calibrationChannelEdit->setToolTip(QStringLiteral("手动填写本次参与标定的通道号，使用逗号分隔。"));
  channelRow->addWidget(calibrationChannelLabel);
  channelRow->addWidget(calibrationChannelEdit, 1);
  contentLayout->addLayout(channelRow);

  auto* channelHintLabel = new QLabel(QStringLiteral("可手动填写本次参与标定的通道列表，例如 1,2,3,4。后续开始标定前会先校验这些通道。"), dlg);
  channelHintLabel->setWordWrap(true);
  contentLayout->addWidget(channelHintLabel);

  auto* validateDeviceCountCheck = new QCheckBox(QStringLiteral("校验 UWB0 device_count 必须等于 DIST 下发数量"), dlg);
  validateDeviceCountCheck->setChecked(false);
  validateDeviceCountCheck->setToolTip(QStringLiteral("默认不校验；勾选后，只有当 UWB0 的 device_count 与本次 DIST 下发条数一致时，才视为 ACK 成功。"));
  contentLayout->addWidget(validateDeviceCountCheck);

  struct CalibrationSelection {
    int distanceMeters = 0;
    QString uuid;
    int deviceIndex = -1;
  };

  auto cachedSelections = std::make_shared<QVector<CalibrationSelection>>();
  auto cachedAnchorIndex = std::make_shared<int>(-1);
  auto cachedCalibrationChannels = std::make_shared<QVector<quint8>>();

  auto* buttons = new QDialogButtonBox(Qt::Horizontal, dlg);
  auto* sendAllButton = buttons->addButton(QStringLiteral("发送全部标定距离"), QDialogButtonBox::ActionRole);
  auto* resendDistButton = buttons->addButton(QStringLiteral("重发 DIST"), QDialogButtonBox::ActionRole);
  auto* endMeasureButton = buttons->addButton(QStringLiteral("发送标定完成通知"), QDialogButtonBox::ActionRole);
  auto* closeButton = buttons->addButton(QDialogButtonBox::Close);
  Q_UNUSED(closeButton);
  resendDistButton->setEnabled(false);

  auto collectSelections = [this, distances, uuidCombos, manualEdits, devices](QVector<CalibrationSelection>* selectionsOut,
                                                                                int* anchorIndexOut) -> bool {
    QVector<CalibrationSelection> selections;
    selections.reserve(distances.size());
    QHash<QString, int> deviceIndexByUuid;
    for (int index = 0; index < devices.size(); ++index) {
      const QString uuid = normalizeUuid6(devices[index].uuid6);
      if (uuid.size() == 6 && !deviceIndexByUuid.contains(uuid)) deviceIndexByUuid.insert(uuid, index);
    }

    QSet<QString> seenUuids;
    for (int index = 0; index < distances.size(); ++index) {
      const int distanceMeters = distances[index];
      const QString manualUuid = normalizeUuid6(manualEdits[index]->text());
      const QString comboUuid = normalizeUuid6(uuidCombos[index]->currentData().toString());
      const QString finalUuid = manualUuid.isEmpty() ? comboUuid : manualUuid;
      if (finalUuid.isEmpty()) continue;
      if (finalUuid.size() != 6) {
        showSafeWarning(this, QStringLiteral("UUID 无效"), QStringLiteral("%1m 这一行的 UUID 无效，必须是 6 位十六进制。").arg(distanceMeters));
        return false;
      }
      if (seenUuids.contains(finalUuid)) {
        showSafeWarning(this, QStringLiteral("UUID 重复"), QStringLiteral("UUID %1 被重复填写，请保证每一行设备唯一。").arg(finalUuid));
        return false;
      }
      const auto deviceIt = deviceIndexByUuid.constFind(finalUuid);
      if (deviceIt == deviceIndexByUuid.constEnd()) {
        const QString offlineMessage = distanceMeters == 0
          ? QStringLiteral("0m 基站 UUID=%1 当前不在线，可能发送了错误的基站ID。").arg(finalUuid)
          : QStringLiteral("%1m 这一行的 UUID=%2 当前不在线或尚未刷新到列表中。").arg(distanceMeters).arg(finalUuid);
        showSafeWarning(this,
          distanceMeters == 0 ? QStringLiteral("基站不在线") : QStringLiteral("设备不在线"),
          offlineMessage);
        return false;
      }

      seenUuids.insert(finalUuid);
      CalibrationSelection selection;
      selection.distanceMeters = distanceMeters;
      selection.uuid = finalUuid;
      selection.deviceIndex = deviceIt.value();
      selections.push_back(selection);
    }

    if (selections.isEmpty()) {
      showSafeInformation(this, QStringLiteral("没有可发送项"), QStringLiteral("请至少填写一行 UUID 后再统一发送。"));
      return false;
    }

    int anchorIndex = -1;
    for (int index = 0; index < selections.size(); ++index) {
      if (selections[index].distanceMeters == 0) {
        anchorIndex = index;
        break;
      }
    }
    if (anchorIndex < 0) {
      showSafeWarning(this, QStringLiteral("缺少 0m 锚点"), QStringLiteral("开始标定测距前，必须先填写 0m 这一行的 UUID。"));
      return false;
    }
    if (selections.size() < 2) {
      showSafeWarning(this, QStringLiteral("目标不足"), QStringLiteral("除了 0m 锚点外，至少还要再选择一个目标 UUID 才能开始标定测距。"));
      return false;
    }

    if (anchorIndexOut) *anchorIndexOut = anchorIndex;
    if (selectionsOut) *selectionsOut = selections;
    return true;
  };

  auto sendSelections = [this, sendUwbBroadcastPacket](const QVector<CalibrationSelection>& selections) {
    int sentCount = 0;
    for (const auto& selection : selections) {
      const QByteArray distPacket = buildCalibrationDistancePacket(static_cast<quint16>(selection.distanceMeters), selection.uuid);
      if (distPacket.isEmpty()) return -1;

      sendUwbBroadcastPacket(distPacket, QStringLiteral("ui-calibration-dist-%1-%2").arg(selection.distanceMeters).arg(selection.uuid));
      ++sentCount;
      if (ui_.sys_status_texts_6) {
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 已发送 DIST -> 距离=%1m UUID=%2").arg(selection.distanceMeters).arg(selection.uuid));
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] DIST HEX -> %1").arg(bytesToUpperHex(distPacket)));
      }
    }
    return sentCount;
  };

  auto waitForDistAck = [this, statusLabel, sendSelections, validateDeviceCountCheck](const QVector<CalibrationSelection>& selections,
                                                                                      bool allowAutoRetry,
                                                                                      int* sentCountOut = nullptr) {
    int sentCount = 0;
    int receivedCount = -1;
    QString ackText;
    QString ackHex;
    QString failureMessage;
    const int maxAttempts = allowAutoRetry ? 2 : 1;
    const bool requireDeviceCountMatch = validateDeviceCountCheck && validateDeviceCountCheck->isChecked();

    for (int sendAttempt = 1; sendAttempt <= maxAttempts; ++sendAttempt) {
      calibrationAckReceived_ = false;
      calibrationAckDeviceCount_ = -1;
      calibrationAckText_.clear();
      calibrationAckHex_.clear();

      sentCount = sendSelections(selections);
      if (sentCount <= 0) {
        failureMessage = QStringLiteral("标定 DIST 指令组包失败，请检查 UUID。");
        break;
      }

      if (ui_.sys_status_texts_6) {
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1次下发完成，共发送 %2 条 DIST 指令，等待 UWB0 OK/NOK 回包").arg(sendAttempt).arg(sentCount));
      }

      statusLabel->setText(sendAttempt == 1
        ? QStringLiteral("已发送 %1 条 DIST，等待 UWB0 OK/NOK 回包；若长时间无响应，可点击“重发 DIST”。").arg(sentCount)
        : QStringLiteral("已自动重发 1 次，继续等待 UWB0 OK/NOK 回包；若仍无响应，可点击“重发 DIST”。"));
      qApp->processEvents();

      const bool matched = waitForCalibrationAck(sentCount,
        10000,
        requireDeviceCountMatch,
        &receivedCount,
        &ackText,
        &ackHex);
      if (matched) {
        if (sentCountOut) *sentCountOut = sentCount;
        return true;
      }

      if (receivedCount < 0) {
        failureMessage = sendAttempt == 1
          ? QStringLiteral("等待 UWB0 OK/NOK 回包超时 10 秒。")
          : QStringLiteral("等待 UWB0 OK/NOK 回包超时 10 秒，自动重发后仍未收到有效回复。");
      } else if (requireDeviceCountMatch) {
        failureMessage = sendAttempt == 1
          ? QStringLiteral("UWB0 回包数量=%1，与下发数量=%2 不一致。").arg(receivedCount).arg(sentCount)
          : QStringLiteral("UWB0 回包数量=%1，与下发数量=%2 仍不一致。").arg(receivedCount).arg(sentCount);
      } else {
        failureMessage = sendAttempt == 1
          ? QStringLiteral("已收到 UWB0 回包，但 ACK 结果不是 OK。")
          : QStringLiteral("已收到 UWB0 回包，但自动重发后 ACK 结果仍不是 OK。");
      }
      statusLabel->setText(failureMessage + QStringLiteral(" 可点击“重发 DIST”继续尝试。"));
      if (ui_.sys_status_texts_6) {
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] %1").arg(failureMessage));
        if (!ackText.isEmpty()) ui_.sys_status_texts_6->append(QStringLiteral("[CAL] ACK 文本 -> %1").arg(ackText));
        if (!ackHex.isEmpty()) ui_.sys_status_texts_6->append(QStringLiteral("[CAL] ACK HEX -> %1").arg(ackHex));
      }
    }

    if (sentCountOut) *sentCountOut = sentCount;
    return false;
  };

  auto rebuildSelectionsAgainstOnlineDevices = [this](const QVector<CalibrationSelection>& sourceSelections,
                                                      QVector<UwbDeviceEntry>* currentDevicesOut,
                                                      QVector<CalibrationSelection>* rebuiltSelectionsOut,
                                                      QString* errorMessageOut) {
    waitForUwbUuidRefresh(1000);
    const QVector<UwbDeviceEntry> currentDevices = collectUwbDevices();
    QHash<QString, int> deviceIndexByUuid;
    for (int index = 0; index < currentDevices.size(); ++index) {
      const QString uuid = normalizeUuid6(currentDevices[index].uuid6);
      if (uuid.size() == 6 && !deviceIndexByUuid.contains(uuid)) deviceIndexByUuid.insert(uuid, index);
    }

    QVector<CalibrationSelection> rebuiltSelections;
    rebuiltSelections.reserve(sourceSelections.size());
    QStringList missingRows;
    QStringList missingBaseStations;
    for (const auto& selection : sourceSelections) {
      const auto it = deviceIndexByUuid.constFind(selection.uuid);
      if (it == deviceIndexByUuid.constEnd()) {
        if (selection.distanceMeters == 0) {
          missingBaseStations.push_back(selection.uuid);
        } else {
          missingRows.push_back(QStringLiteral("%1m(%2)").arg(selection.distanceMeters).arg(selection.uuid));
        }
        continue;
      }
      CalibrationSelection rebuilt = selection;
      rebuilt.deviceIndex = it.value();
      rebuiltSelections.push_back(rebuilt);
    }

    if (!missingBaseStations.isEmpty() || !missingRows.isEmpty()) {
      if (errorMessageOut) {
        QStringList errorParts;
        for (const QString& uuid : missingBaseStations) {
          errorParts.push_back(QStringLiteral("0m 基站 UUID=%1 当前不在线，可能发送了错误的基站ID").arg(uuid));
        }
        if (!missingRows.isEmpty()) {
          errorParts.push_back(QStringLiteral("以下 DIST UUID 当前不在线，不能开始测距：%1").arg(missingRows.join(QStringLiteral("，"))));
        }
        *errorMessageOut = errorParts.join(QStringLiteral("；"));
      }
      return false;
    }

    if (currentDevicesOut) *currentDevicesOut = currentDevices;
    if (rebuiltSelectionsOut) *rebuiltSelectionsOut = rebuiltSelections;
    if (errorMessageOut) errorMessageOut->clear();
    return true;
  };

  auto buildCalibrationSchedule = [](const QVector<CalibrationSelection>& selections,
                                     int anchorIndex,
                                     const QSet<int>& coordsToRun,
                                     const QHash<int, QVector<double>>& sampleCache) {
    QVector<AutoUwbScheduleItem> schedule;
    if (anchorIndex < 0 || anchorIndex >= selections.size()) return schedule;

    const int anchorDeviceIndex = selections[anchorIndex].deviceIndex;
    int groupIndex = 0;
    int roundIndex = 0;
    for (int index = 0; index < selections.size(); ++index) {
      if (index == anchorIndex) continue;
      const int coord = selections[index].distanceMeters;
      if (!coordsToRun.isEmpty() && !coordsToRun.contains(coord)) continue;

      const int existingCount = sampleCache.value(coord).size();
      const int requiredCount = std::max(1, kCalibrationNominalSampleCount - existingCount);
      ++roundIndex;
      for (int sampleIndex = 0; sampleIndex < requiredCount; ++sampleIndex) {
        AutoUwbScheduleItem item;
        item.round = roundIndex;
        item.group = ++groupIndex;
        item.senderIndex = anchorDeviceIndex;
        item.targetIndex = selections[index].deviceIndex;
        schedule.push_back(item);
      }
    }
    return schedule;
  };

  auto describeTargets = [](const QVector<CalibrationSelection>& selections,
                            int anchorIndex,
                            const QSet<int>& coordsToRun,
                            const QHash<int, QVector<double>>& sampleCache) {
    QStringList parts;
    if (anchorIndex < 0 || anchorIndex >= selections.size()) return QString();
    const QString anchorLabel = QStringLiteral("%1m(%2)").arg(selections[anchorIndex].distanceMeters).arg(selections[anchorIndex].uuid);
    for (int index = 0; index < selections.size(); ++index) {
      if (index == anchorIndex) continue;
      const int coord = selections[index].distanceMeters;
      if (!coordsToRun.isEmpty() && !coordsToRun.contains(coord)) continue;
      const int existingCount = sampleCache.value(coord).size();
      const int requiredCount = std::max(1, kCalibrationNominalSampleCount - existingCount);
      parts.push_back(QStringLiteral("%1 -> %2m(%3) x%4")
        .arg(anchorLabel)
        .arg(coord)
        .arg(selections[index].uuid)
        .arg(requiredCount));
    }
    return parts.join(QStringLiteral("，"));
  };

  auto waitForUwb2 = [this](const QSet<int>& expectedCoords, int timeoutMs) {
    const qint64 deadlineMs = QDateTime::currentMSecsSinceEpoch() + timeoutMs;
    while (QDateTime::currentMSecsSinceEpoch() < deadlineMs) {
      bool allReceived = true;
      for (int coord : expectedCoords) {
        if (!calibrationUwb2ResultsByCoord_.contains(coord)) {
          allReceived = false;
          break;
        }
      }
      if (allReceived) return true;
      qApp->processEvents(QEventLoop::AllEvents, 50);
    }
    return false;
  };

  auto collectMissingCoordsBySamples = [this](const QSet<int>& expectedCoords) {
    QSet<int> missingCoords;
    for (int coord : expectedCoords) {
      if (calibrationSamplesByCoord_.value(coord).size() < kCalibrationAcceptedSampleCount) missingCoords.insert(coord);
    }
    return missingCoords;
  };

  auto collectMissingCoordsByUwb2 = [this](const QSet<int>& expectedCoords) {
    QSet<int> missingCoords;
    for (int coord : expectedCoords) {
      if (!calibrationUwb2ResultsByCoord_.contains(coord)) missingCoords.insert(coord);
    }
    return missingCoords;
  };

  auto countCollectedSamples = [this](const QSet<int>& expectedCoords) {
    int totalCount = 0;
    for (int coord : expectedCoords) totalCount += calibrationSamplesByCoord_.value(coord).size();
    return totalCount;
  };

  auto runCalibrationMeasurement = [this,
                                    dlg,
                                    statusLabel,
                                    buildCalibrationSchedule,
                                    describeTargets,
                                    waitForUwb2,
                                    collectMissingCoordsBySamples,
                                    collectMissingCoordsByUwb2,
                                    countCollectedSamples,
                                    setBackendCalibrationMode](const QVector<UwbDeviceEntry>& currentDevices,
                                                                  const QVector<CalibrationSelection>& selections,
                                                                  int anchorIndex,
                                                                  const QVector<quint8>& calibrationChannels) {
    QPointer<QDialog> safeDlg(dlg);
    QPointer<QLabel> safeStatusLabel(statusLabel);
    calibrationSessionActive_ = true;
    setBackendCalibrationMode(true, QStringLiteral("ui-calibration-sampling-start"));
    calibrationStatusLabel_ = statusLabel;
    calibrationMeasureEndSent_ = false;
    calibrationAnchorUuid_.clear();
    calibrationExpectedCoords_.clear();
    calibrationCoordByTargetAddr_.clear();
    calibrationUuidByCoord_.clear();
    calibrationSamplesByCoord_.clear();
    calibrationArchiveMeasurements_.clear();
    loadCalibrationArchiveMeasurements();
    calibrationUwb2ResultsByCoord_.clear();
    calibrationBackendResultsByKey_.clear();
    calibrationUwb2BatchReported_ = false;

    auto cleanupCalibrationSession = [this]() {
      QJsonObject params;
      params.insert(QStringLiteral("active"), false);
      QJsonObject req;
      req.insert(QStringLiteral("kind"), QStringLiteral("request"));
      req.insert(QStringLiteral("id"), QStringLiteral("ui-calibration-sampling-stop"));
      req.insert(QStringLiteral("action"), QStringLiteral("set_uwb_calibration_mode"));
      req.insert(QStringLiteral("params"), params);
      sendJson(req);
      calibrationSessionActive_ = false;
      calibrationStatusLabel_ = nullptr;
      calibrationMeasureEndSent_ = false;
      calibrationMeasureEndPending_ = false;
      calibrationAnchorUuid_.clear();
      calibrationExpectedCoords_.clear();
      calibrationCoordByTargetAddr_.clear();
      calibrationUuidByCoord_.clear();
    calibrationSamplesByCoord_.clear();
    calibrationArchiveMeasurements_.clear();
    calibrationUwb2ResultsByCoord_.clear();
      calibrationBackendResultsByKey_.clear();
      calibrationUwb2BatchReported_ = false;
    };

    if (anchorIndex < 0 || anchorIndex >= selections.size()) {
      cleanupCalibrationSession();
      return false;
    }
    calibrationAnchorUuid_ = selections[anchorIndex].uuid;

    QSet<int> expectedCoords;
    for (int index = 0; index < selections.size(); ++index) {
      if (index == anchorIndex) continue;
      const int coord = selections[index].distanceMeters;
      expectedCoords.insert(coord);
      calibrationUuidByCoord_[coord] = selections[index].uuid;
      quint32 targetAddr = 0;
      const bool okAddr = parseUuidAddr24(selections[index].uuid, &targetAddr);
      if (okAddr) calibrationCoordByTargetAddr_[targetAddr] = coord;
    }
    calibrationExpectedCoords_ = expectedCoords;

    auto restoreCalibrationDialogOnce = [safeDlg]() {
      if (safeDlg.isNull()) return;
      if (!safeDlg->isVisible()) safeDlg->show();
    };

    auto waitBriefly = [](int delayMs) {
      int remainingMs = std::max(0, delayMs);
      while (remainingMs > 0) {
        const int sliceMs = std::min(remainingMs, 100);
        QEventLoop loop;
        QTimer::singleShot(sliceMs, &loop, &QEventLoop::quit);
        loop.exec();
        remainingMs -= sliceMs;
      }
    };

    QHash<int, QHash<int, double>> aggregatedResultsByChannel;
    QStringList allChannelTexts;
    for (quint8 channel : calibrationChannels) allChannelTexts << QString::number(channel);

    for (int roundIndex = 0; roundIndex < calibrationChannels.size(); ++roundIndex) {
      const quint8 currentChannel = calibrationChannels[roundIndex];
      calibrationMeasureEndSent_ = false;
      calibrationSamplesByCoord_.clear();
      calibrationUwb2ResultsByCoord_.clear();
      calibrationUwb2BatchReported_ = false;

      const QByteArray channelPacket = buildCalibrationChannelPacket(static_cast<quint32>(calibrationChannels.size()), static_cast<quint32>(currentChannel));
      QString channelAckText;
      QString channelAckHex;
      if (false) sendUwbHostControlPacket(channelPacket,
        QStringLiteral("ui-calibration-chan-%1-%2-compat").arg(roundIndex + 1).arg(currentChannel),
        QStringLiteral("标定轮次通道通知 CHAN"));
      if (ui_.sys_status_texts_6) {
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1/%2轮：通道=%3；内嵌标定由 UI/backend 完成，不等待 CHAN 回显。")
          .arg(roundIndex + 1)
          .arg(calibrationChannels.size())
          .arg(currentChannel));
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 内嵌标定：不下发/等待 CHAN；直接按当前通道触发 UI/backend 测距。"));
      }
      bool channelAckMatched = true;
      for (int sendAttempt = 1; sendAttempt <= 2 && !channelAckMatched; ++sendAttempt) {
        prepareCalibrationChannelAckWait(bytesToUpperHex(channelPacket));
        sendUwbHostControlPacket(channelPacket,
          QStringLiteral("ui-calibration-chan-%1-%2-attempt-%3").arg(roundIndex + 1).arg(currentChannel).arg(sendAttempt),
          QStringLiteral("标定轮次通道通知 CHAN"));
        if (ui_.sys_status_texts_6) {
          ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1/%2轮：第%5次发送 CHAN，total_channel=%3 current_channel=%4")
            .arg(roundIndex + 1)
            .arg(calibrationChannels.size())
            .arg(calibrationChannels.size())
            .arg(currentChannel)
            .arg(sendAttempt));
          ui_.sys_status_texts_6->append(QStringLiteral("[CAL] CHAN HEX -> %1").arg(bytesToUpperHex(channelPacket)));
        }
        if (safeStatusLabel) {
          safeStatusLabel->setText(sendAttempt == 1
            ? QStringLiteral("第%1/%2轮：已发送 CHAN 通道通知，当前通道=%3，等待回包后开始测距...")
                .arg(roundIndex + 1)
                .arg(calibrationChannels.size())
                .arg(currentChannel)
            : QStringLiteral("第%1/%2轮：CHAN 10 秒未回包，已自动补发 1 次；当前通道=%3，继续等待回包...")
                .arg(roundIndex + 1)
                .arg(calibrationChannels.size())
                .arg(currentChannel));
        }
        qApp->processEvents();
        channelAckMatched = waitForCalibrationChannelAck(bytesToUpperHex(channelPacket), 10000, &channelAckText, &channelAckHex);
      }
      if (!channelAckMatched) {
        if (safeStatusLabel) {
          safeStatusLabel->setText(QStringLiteral("第%1/%2轮通道%3等待 CHAN 回包超时 10 秒，自动补发后仍未开始本轮测距。")
            .arg(roundIndex + 1)
            .arg(calibrationChannels.size())
            .arg(currentChannel));
        }
        if (ui_.sys_status_texts_6) {
          ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1/%2轮通道%3等待 CHAN 原包回显超时 10 秒，自动补发后仍失败，停止进入本轮测距。")
            .arg(roundIndex + 1)
            .arg(calibrationChannels.size())
            .arg(currentChannel));
        }
        cleanupCalibrationSession();
        return false;
      }
      if (ui_.sys_status_texts_6) {
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1/%2轮通道%3已收到 CHAN 回包，开始本轮测距。")
          .arg(roundIndex + 1)
          .arg(calibrationChannels.size())
          .arg(currentChannel));
        if (!channelAckText.isEmpty()) {
          ui_.sys_status_texts_6->append(QStringLiteral("[CAL] CHAN ACK 文本 -> %1").arg(channelAckText));
        }
        if (!channelAckHex.isEmpty()) {
          ui_.sys_status_texts_6->append(QStringLiteral("[CAL] CHAN ACK HEX -> %1").arg(channelAckHex));
        }
      }
      if (safeStatusLabel) {
        safeStatusLabel->setText(QStringLiteral("第%1/%2轮：已收到 CHAN 回包，当前通道=%3，开始测距...")
          .arg(roundIndex + 1)
          .arg(calibrationChannels.size())
          .arg(currentChannel));
      }
      qApp->processEvents();

      QVector<AutoUwbScheduleItem> calibrationSchedule = buildCalibrationSchedule(selections, anchorIndex, expectedCoords, calibrationSamplesByCoord_);
      for (auto& item : calibrationSchedule) item.measureChannel = currentChannel;
      if (calibrationSchedule.isEmpty()) {
        restoreCalibrationDialogOnce();
        cleanupCalibrationSession();
        return false;
      }

      const QString description = QStringLiteral("标定模式：第%1/%2轮，通道=%3；按 0m 锚点依次对其余距离设备测距。任务=%4")
        .arg(roundIndex + 1)
        .arg(calibrationChannels.size())
        .arg(currentChannel)
        .arg(describeTargets(selections, anchorIndex, expectedCoords, calibrationSamplesByCoord_));
      if (ui_.sys_status_texts_6) {
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1/%2轮测距开始：%3")
          .arg(roundIndex + 1)
          .arg(calibrationChannels.size())
          .arg(description));
      }

      if (safeStatusLabel) {
        safeStatusLabel->setText(QStringLiteral("第%1/%2轮：UWB0 已确认，开始通道%3测距...")
          .arg(roundIndex + 1)
          .arg(calibrationChannels.size())
          .arg(currentChannel));
      }
      qApp->processEvents();

      if (roundIndex > 0) {
        waitBriefly(100);
      }
      runAutoUwbRanging(currentDevices, 4, false, true, true, calibrationSchedule, description, currentChannel);
      waitBriefly(100);
      if (auto* autoFeedbackDialog = uwbAutoFeedbackDialog_.data()) {
        if (!autoFeedbackDialog->isVisible()) autoFeedbackDialog->show();
        autoFeedbackDialog->raise();
        autoFeedbackDialog->activateWindow();
      }

      if (calibrationMeasurementsComplete()) {
        scheduleCalibrationMeasureEnd(100);
      }

      const QSet<int> missingCoords = collectMissingCoordsBySamples(expectedCoords);
      QSet<int> remainingMissingCoords = missingCoords;
      if (!remainingMissingCoords.isEmpty()) {
        QStringList missingParts;
        for (int coord : remainingMissingCoords) missingParts.push_back(QStringLiteral("%1m").arg(coord));
        const QString missingText = missingParts.join(QStringLiteral("，"));
        if (safeStatusLabel) {
          safeStatusLabel->setText(QStringLiteral("第%1/%2轮通道%3仍有距离点有效结果不足 3 组，请在测距反馈窗口手动点击失败项补发；补齐后会自动继续下一通道。当前缺失：%4")
            .arg(roundIndex + 1)
            .arg(calibrationChannels.size())
            .arg(currentChannel)
            .arg(missingText));
        }
        if (ui_.sys_status_texts_6) {
          ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1/%2轮通道%3仍有距离点有效结果不足 3 组，不再自动补测；请手动在测距反馈窗口补发失败项。当前缺失：%4")
            .arg(roundIndex + 1)
            .arg(calibrationChannels.size())
            .arg(currentChannel)
            .arg(missingText));
        }
        restoreCalibrationDialogOnce();
        if (auto* autoFeedbackDialog = uwbAutoFeedbackDialog_.data()) {
          if (!autoFeedbackDialog->isVisible()) autoFeedbackDialog->show();
          autoFeedbackDialog->raise();
          autoFeedbackDialog->activateWindow();
        }

        int observedRetrySerial = uwbAutoRetryCompletionSerial_;
        int observedSampleCount = countCollectedSamples(expectedCoords);
        qint64 lastProgressMs = QDateTime::currentMSecsSinceEpoch();
        const qint64 waitDeadlineMs = lastProgressMs + 10 * 60 * 1000;
        while (QDateTime::currentMSecsSinceEpoch() < waitDeadlineMs) {
          qApp->processEvents(QEventLoop::AllEvents, 50);

          const QSet<int> currentMissingCoords = collectMissingCoordsBySamples(expectedCoords);
          if (currentMissingCoords.isEmpty()) {
            remainingMissingCoords.clear();
            break;
          }

          const int currentSampleCount = countCollectedSamples(expectedCoords);
          const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
          if (currentSampleCount != observedSampleCount) {
            observedSampleCount = currentSampleCount;
            lastProgressMs = nowMs;
          }
          if (uwbAutoRetryCompletionSerial_ != observedRetrySerial) {
            observedRetrySerial = uwbAutoRetryCompletionSerial_;
            lastProgressMs = nowMs;

            QStringList retryMissingParts;
            for (int coord : currentMissingCoords) retryMissingParts.push_back(QStringLiteral("%1m").arg(coord));
            const QString retryMissingText = retryMissingParts.join(QStringLiteral("，"));
            if (safeStatusLabel) {
              safeStatusLabel->setText(QStringLiteral("第%1/%2轮通道%3补发已结束，继续检查结果；当前仍缺：%4")
                .arg(roundIndex + 1)
                .arg(calibrationChannels.size())
                .arg(currentChannel)
                .arg(retryMissingText));
            }
          }

          if (uwbAutoCancelled_ || nowMs - lastProgressMs >= 60000) {
            remainingMissingCoords = currentMissingCoords;
            break;
          }
        }

        if (!remainingMissingCoords.isEmpty()) {
          restoreCalibrationDialogOnce();
          cleanupCalibrationSession();
          return false;
        }

        if (safeStatusLabel) {
          safeStatusLabel->setText(QStringLiteral("第%1/%2轮通道%3手动补发后已满足 3 组有效结果，继续结束当前通道并准备下一通道...")
            .arg(roundIndex + 1)
            .arg(calibrationChannels.size())
            .arg(currentChannel));
        }
        if (ui_.sys_status_texts_6) {
          ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1/%2轮通道%3手动补发后已满足 3 组有效结果，继续结束当前通道并进入下一轮。")
            .arg(roundIndex + 1)
            .arg(calibrationChannels.size())
            .arg(currentChannel));
        }
      }

      if (!calibrationMeasureEndSent_) {
        sendCalibrationMeasureEnd(false);
      }

      waitForUwb2(expectedCoords, 3000);
      waitBriefly(100);
      const QSet<int> finalMissingCoords = collectMissingCoordsByUwb2(expectedCoords);
      if (!finalMissingCoords.isEmpty()) {
        QStringList missingParts;
        for (int coord : finalMissingCoords) missingParts.push_back(QStringLiteral("%1m").arg(coord));
        const QString missingText = missingParts.join(QStringLiteral("，"));
        if (safeStatusLabel) {
          safeStatusLabel->setText(QStringLiteral("第%1/%2轮通道%3测距已结束，但 UWB2 仍缺少：%4。请在测距反馈窗口手动点击失败项补发。")
            .arg(roundIndex + 1)
            .arg(calibrationChannels.size())
            .arg(currentChannel)
            .arg(missingText));
        }
        if (ui_.sys_status_texts_6) {
          ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1/%2轮通道%3测距后 UWB2 仍缺少：%4；不再自动补测，等待手动补发。")
            .arg(roundIndex + 1)
            .arg(calibrationChannels.size())
            .arg(currentChannel)
            .arg(missingText));
        }
        restoreCalibrationDialogOnce();
        cleanupCalibrationSession();
        return false;
      }

      aggregatedResultsByChannel.insert(static_cast<int>(currentChannel), calibrationUwb2ResultsByCoord_);
      if (ui_.sys_status_texts_6) {
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 第%1/%2轮通道%3已完成，已收齐 %4 个坐标结果。")
          .arg(roundIndex + 1)
          .arg(calibrationChannels.size())
          .arg(currentChannel)
          .arg(calibrationUwb2ResultsByCoord_.size()));
      }
    }

    clearCalibrationUwb2Feedback();
    appendCalibrationUwb2Feedback(QStringLiteral("[%1] 已完成全部 %2 轮标定，通道=%3")
      .arg(QDateTime::currentDateTime().toString("HH:mm:ss"))
      .arg(calibrationChannels.size())
      .arg(allChannelTexts.join(QStringLiteral(","))));
    QVector<QStringList> summaryRows;
    QList<QJsonObject> backendResults = calibrationBackendResultsByKey_.values();
    std::sort(backendResults.begin(), backendResults.end(), [](const QJsonObject& lhs, const QJsonObject& rhs) {
      const int leftChannel = lhs.value(QStringLiteral("channel")).toInt();
      const int rightChannel = rhs.value(QStringLiteral("channel")).toInt();
      if (leftChannel != rightChannel) return leftChannel < rightChannel;
      return lhs.value(QStringLiteral("coord_meters")).toInt() < rhs.value(QStringLiteral("coord_meters")).toInt();
    });
    for (const QJsonObject& result : backendResults) {
      const int channel = result.value(QStringLiteral("channel")).toInt();
      const int coord = result.value(QStringLiteral("coord_meters")).toInt();
      summaryRows.push_back(QStringList()
        << QString::number(channel)
        << QStringLiteral("%1m").arg(coord)
        << normalizeUuid6(result.value(QStringLiteral("uuid6")).toString())
        << QString::number(result.value(QStringLiteral("sample_count")).toInt())
        << QStringLiteral("%1m").arg(QString::number(result.value(QStringLiteral("average_meters")).toDouble(), 'f', 6))
        << QStringLiteral("%1m").arg(QString::number(result.value(QStringLiteral("offset_meters")).toDouble(), 'f', 6))
        << QStringLiteral("%1m").arg(QString::number(
             result.contains(QStringLiteral("final_dis"))
               ? result.value(QStringLiteral("final_dis")).toDouble()
               : result.value(QStringLiteral("average_meters")).toDouble() + result.value(QStringLiteral("offset_meters")).toDouble(), 'f', 6))
        << result.value(QStringLiteral("updated_at")).toString());
    }
    if (summaryRows.isEmpty()) {
      QList<int> orderedChannels = aggregatedResultsByChannel.keys();
      std::sort(orderedChannels.begin(), orderedChannels.end());
      for (int channel : orderedChannels) {
        QList<int> orderedCoords = aggregatedResultsByChannel.value(channel).keys();
        std::sort(orderedCoords.begin(), orderedCoords.end());
        for (int coord : orderedCoords) {
          const double averageMeters = aggregatedResultsByChannel.value(channel).value(coord);
          summaryRows.push_back(QStringList()
            << QString::number(channel)
            << QStringLiteral("%1m").arg(coord)
            << calibrationUuidByCoord_.value(coord)
            << QString()
            << QStringLiteral("%1m").arg(QString::number(averageMeters, 'f', 6))
            << QStringLiteral("%1m").arg(QString::number(static_cast<double>(coord) - averageMeters, 'f', 6))
            << QStringLiteral("%1m").arg(QString::number(static_cast<double>(coord), 'f', 6))
            << QString());
        }
      }
    }
    setCalibrationUwb2SummaryRows(summaryRows);

    const QByteArray end2Packet = buildCalibrationAllChannelsEndPacket();
    sendUwbHostControlPacket(end2Packet,
      QStringLiteral("ui-calibration-all-channels-done-end2"),
      QStringLiteral("标定彻底结束指令 END2"));
    if (ui_.sys_status_texts_6) {
      ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 全部通道标定结束，已发送标定彻底结束指令 END2。HEX=%1")
        .arg(bytesToUpperHex(end2Packet)));
    }

    cleanupCalibrationSession();
    restoreCalibrationDialogOnce();
    if (safeStatusLabel) {
      safeStatusLabel->setText(QStringLiteral("标定距离指令已确认，%1 个通道的测距与结果回收已完成，并已发送 END2 标定彻底结束指令。")
        .arg(calibrationChannels.size()));
    }
    return true;
  };

  connect(sendAllButton, &QPushButton::clicked, dlg, [this,
                                                      dlg,
                                                      statusLabel,
                                                      sendAllButton,
                                                      resendDistButton,
                                                      cachedSelections,
                                                      cachedAnchorIndex,
                                                      cachedCalibrationChannels,
                                                      collectSelections,
                                                      waitForDistAck,
                                                      rebuildSelectionsAgainstOnlineDevices,
                                                      runCalibrationMeasurement,
                                                      calibrationChannelEdit]() {
    QPointer<QDialog> safeDlg(dlg);
    QPointer<QLabel> safeStatusLabel(statusLabel);
    QPointer<QPushButton> safeSendAllButton(sendAllButton);
    QPointer<QPushButton> safeResendDistButton(resendDistButton);
    QVector<CalibrationSelection> selections;
    int anchorIndex = -1;
    if (!collectSelections(&selections, &anchorIndex)) return;

    QVector<quint8> calibrationChannels;
    QString channelError;
    if (!parseCalibrationChannelList(calibrationChannelEdit ? calibrationChannelEdit->text() : QString(), &calibrationChannels, &channelError)) {
      showSafeWarning(this, QStringLiteral("标定通道无效"), channelError);
      return;
    }

    *cachedSelections = selections;
    *cachedAnchorIndex = anchorIndex;
    *cachedCalibrationChannels = calibrationChannels;
    if (safeResendDistButton) safeResendDistButton->setEnabled(true);

    if (safeSendAllButton) safeSendAllButton->setEnabled(false);
    if (safeResendDistButton) safeResendDistButton->setEnabled(false);

    int sentCount = selections.size();
    if (sentCount <= 0) {
      if (safeSendAllButton) safeSendAllButton->setEnabled(true);
      if (safeResendDistButton) safeResendDistButton->setEnabled(true);
      showSafeWarning(this, QStringLiteral("等待回包失败"), QStringLiteral("已发送 %1 条 DIST，但未收到匹配的 UWB0 OK/NOK 回包，可点击“重发 DIST”继续尝试。").arg(sentCount));
      return;
    }

    if (ui_.sys_status_texts_6) {
      ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 已读取 %1 个标定距离点；不下发/等待 DIST，开始 UI/backend 标定测距。").arg(sentCount));
    }
    if (safeStatusLabel) {
      safeStatusLabel->setText(QStringLiteral("已读取 %1 个标定距离点；开始 0m 锚点到各距离点的标定测距。").arg(sentCount));
    }

    if (false && sentCount > 0) {
      if (ui_.sys_status_texts_6) {
        ui_.sys_status_texts_6->append(QStringLiteral("[CAL] 未收到 UWB0 OK/NOK 回包，但 DIST 已下发 %1 条；按内嵌 UWB 兼容模式继续进入 backend 标定采样。").arg(sentCount));
      }
      if (safeStatusLabel) {
        safeStatusLabel->setText(QStringLiteral("DIST 已下发 %1 条；未收到旧协议 ACK，按内嵌 UWB 兼容模式继续标定测距。").arg(sentCount));
      }
    }

    QVector<UwbDeviceEntry> currentDevices;
    QVector<CalibrationSelection> rebuiltSelections;
    QString onlineError;
    if (!rebuildSelectionsAgainstOnlineDevices(selections, &currentDevices, &rebuiltSelections, &onlineError)) {
      if (safeSendAllButton) safeSendAllButton->setEnabled(true);
      if (safeResendDistButton) safeResendDistButton->setEnabled(true);
      if (safeStatusLabel) safeStatusLabel->setText(onlineError);
      showSafeWarning(this, QStringLiteral("设备不在线"), onlineError);
      return;
    }

    int rebuiltAnchorIndex = -1;
    for (int index = 0; index < rebuiltSelections.size(); ++index) {
      if (rebuiltSelections[index].distanceMeters == 0) {
        rebuiltAnchorIndex = index;
        break;
      }
    }
    if (rebuiltAnchorIndex < 0) {
      if (safeSendAllButton) safeSendAllButton->setEnabled(true);
      if (safeResendDistButton) safeResendDistButton->setEnabled(true);
      showSafeWarning(this, QStringLiteral("缺少 0m 锚点"), QStringLiteral("在线复核后未找到有效的 0m 锚点。"));
      return;
    }

    if (ui_.sys_status_texts_6) {
      QStringList channelTexts;
      for (quint8 channel : calibrationChannels) channelTexts << QString::number(channel);
      ui_.sys_status_texts_6->append(QStringLiteral("[CAL] UWB0 OK，开始测距前已再次完成 UUID 在线检查。当前标定通道=%1")
        .arg(channelTexts.join(QStringLiteral(","))));
    }
    runCalibrationMeasurement(currentDevices, rebuiltSelections, rebuiltAnchorIndex, calibrationChannels);

    if (!safeDlg) return;
    if (safeSendAllButton) safeSendAllButton->setEnabled(true);
    if (safeResendDistButton) safeResendDistButton->setEnabled(true);
  });

  connect(resendDistButton, &QPushButton::clicked, dlg, [this,
                                                         statusLabel,
                                                         sendAllButton,
                                                         resendDistButton,
                                                         cachedSelections,
                                                         waitForDistAck]() {
    if (cachedSelections->isEmpty()) {
      showSafeInformation(this, QStringLiteral("无可重发配置"), QStringLiteral("请先至少发送一次 DIST 配置，再使用“重发 DIST”。"));
      return;
    }

    sendAllButton->setEnabled(false);
    resendDistButton->setEnabled(false);
    int sentCount = 0;
    const bool ackMatched = waitForDistAck(*cachedSelections, false, &sentCount);
    sendAllButton->setEnabled(true);
    resendDistButton->setEnabled(true);
    if (!ackMatched) {
      showSafeWarning(this, QStringLiteral("重发失败"), QStringLiteral("已重发 %1 条 DIST，但仍未收到匹配的 UWB0 OK/NOK 回包。").arg(sentCount));
      return;
    }
    statusLabel->setText(QStringLiteral("DIST 已重发并收到匹配的 UWB0 OK 回包，可继续开始测距或再次检查配置。"));
  });
  connect(endMeasureButton, &QPushButton::clicked, dlg, [this]() {
    sendCalibrationMeasureEnd(true);
  });
  connect(buttons, &QDialogButtonBox::rejected, dlg, &QDialog::close);
  root->addWidget(buttons);

  dlg->show();
  dlg->raise();
  dlg->activateWindow();
}

void AppWindow::onHammerModeClicked(){
  const bool refreshed = waitForUwbUuidRefresh();
  const QVector<UwbDeviceEntry> devices = collectUwbDevices();
  if (devices.isEmpty()) {
    showSafeWarning(this,
                         QStringLiteral("无可用设备"),
                         refreshed ? QStringLiteral("已刷新设备列表，但当前没有带 UUID 的在线设备。")
                                   : QStringLiteral("当前没有带 UUID 的在线设备，请稍后重试。"));
    return;
  }

  const QByteArray hammerPacket = buildUwbHostAtPacket("HAMR", 0);
  sendUwbHostControlPacket(hammerPacket,
    QStringLiteral("ui-hammer-mode-enter"),
    QStringLiteral("进入锤击模式指令 HAMR"));
  if (ui_.sys_status_texts_6) {
    ui_.sys_status_texts_6->append(QStringLiteral("[HAMMER] 已进入锤击流程；旧版外部上位机兼容指令已在后台尝试发送"));
    ui_.sys_status_texts_6->append(QStringLiteral("[HAMMER] HAMR HEX -> %1").arg(bytesToUpperHex(hammerPacket)));
  }

  auto* dlg = new QDialog(this);
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  dlg->setModal(false);
  dlg->setWindowModality(Qt::NonModal);
  dlg->setWindowTitle(QStringLiteral("锤击模式测距"));
  dlg->resize(620, 320);
  dlg->setMinimumSize(560, 260);

  auto* root = new QVBoxLayout(dlg);
  auto* tip = new QLabel(QStringLiteral("进入锤击模式后，选择锤击点 UUID。开始测距时将测该锤击点与所有在线基站，以及所有在线非基站设备之间的距离；非基站设备按配置数量分轮执行，每轮结束后可暂停或停止。"), dlg);
  tip->setWordWrap(true);
  root->addWidget(tip);

  auto currentDevices = std::make_shared<QVector<UwbDeviceEntry>>(devices);
  auto* form = new QFormLayout();
  auto* hammerCombo = new RefreshingComboBox(dlg);
  auto* hammerEdit = new QLineEdit(dlg);
  auto* channelEdit = new QLineEdit(dlg);
  auto* randomBatchSpin = new QSpinBox(dlg);
  auto* selectionPreview = new QLabel(dlg);
  randomBatchSpin->setRange(kMinUwbRandomTargetsPerRound, kMaxUwbRandomTargetsPerRound);
  randomBatchSpin->setValue(uwbRandomTargetsPerRound());
  randomBatchSpin->setToolTip(QStringLiteral("Random non-base-station targets per ranging round."));
  hammerEdit->setPlaceholderText(QStringLiteral("手动输入 6 位 UUID，优先于下拉框"));
  channelEdit->setText(QStringLiteral("4"));
  channelEdit->setPlaceholderText(QStringLiteral("测距信道，支持十进制或 0x 前缀十六进制"));
  selectionPreview->setWordWrap(true);
  form->addRow(QStringLiteral("锤击点 UUID:"), hammerCombo);
  form->addRow(QStringLiteral("手动输入 UUID:"), hammerEdit);
  form->addRow(QStringLiteral("测距信道:"), channelEdit);
  form->addRow(QStringLiteral("每轮随机设备数:"), randomBatchSpin);
  root->addLayout(form);
  root->addWidget(selectionPreview);

  auto parseHammerMeasureChannel = [channelEdit](quint8* channelOut, QString* errorMessage) -> bool {
    if (errorMessage) errorMessage->clear();
    const QString channelText = channelEdit->text().trimmed();
    if (channelText.isEmpty()) {
      if (errorMessage) *errorMessage = QStringLiteral("请输入测距信道。" );
      return false;
    }

    bool ok = false;
    quint32 channelValue = 0;
    if (channelText.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
      channelValue = channelText.mid(2).toUInt(&ok, 16);
    } else {
      channelValue = channelText.toUInt(&ok, 10);
    }
    if (!ok || channelValue > 0xFFu) {
      if (errorMessage) *errorMessage = QStringLiteral("测距信道格式无效，请输入 0-255，支持十进制或 0x 前缀十六进制。" );
      return false;
    }

    if (channelOut) *channelOut = static_cast<quint8>(channelValue & 0xFFu);
    return true;
  };

  auto populateHammerCombo = std::make_shared<std::function<void()>>();
  *populateHammerCombo = [this, currentDevices, hammerCombo]() {
    const QString previousUuid = normalizeUuid6(hammerCombo->currentData().toString());
    QSignalBlocker blocker(hammerCombo);
    hammerCombo->clear();
    hammerCombo->addItem(QStringLiteral("请选择锤击点 UUID"), QString());
    for (const auto& device : *currentDevices) {
      const QString uuid6 = normalizeUuid6(device.uuid6);
      hammerCombo->addItem(QStringLiteral("%1 (%2)").arg(uuid6, device.ip), uuid6);
    }
    if (!previousUuid.isEmpty()) {
      const int index = hammerCombo->findData(previousUuid);
      if (index >= 0) hammerCombo->setCurrentIndex(index);
    }
  };

  auto updatePreview = std::make_shared<std::function<void()>>();
  *updatePreview = [this, currentDevices, hammerCombo, hammerEdit, randomBatchSpin, selectionPreview]() {
    const QString anchorUuid = normalizeUuid6(hammerEdit->text().trimmed().isEmpty()
                                              ? hammerCombo->currentData().toString()
                                              : hammerEdit->text());
    if (anchorUuid.size() != 6) {
      selectionPreview->setText(QStringLiteral("请选择或输入一个有效的锤击点 UUID。"));
      return;
    }

    QVector<int> stationIndices;
    QVector<int> randomIndices;
    QStringList stationUuids;
    QStringList randomUuids;
    QString errorMessage;
    if (!selectHammerModeTargets(*currentDevices, anchorUuid, &stationIndices, &randomIndices, &stationUuids, &randomUuids, &errorMessage)) {
      selectionPreview->setText(errorMessage);
      return;
    }

    const QString stationText = stationUuids.isEmpty() ? QStringLiteral("无") : stationUuids.join(QStringLiteral(", "));
    const QString randomText = randomUuids.isEmpty() ? QStringLiteral("无") : randomUuids.join(QStringLiteral(", "));
    selectionPreview->setText(QStringLiteral("本次将以 %1 作为锤击点，测距目标包括 %2 台基站：%3；补充 %4 台其他设备：%5。")
                              .arg(anchorUuid)
                              .arg(stationUuids.size())
                              .arg(stationText)
                              .arg(randomUuids.size())
                              .arg(randomText));
    const int batchSize = randomBatchSpin ? randomBatchSpin->value() : uwbRandomTargetsPerRound();
    const int randomRoundCount = randomUuids.isEmpty() ? 0 : ((randomUuids.size() + batchSize - 1) / batchSize);
    selectionPreview->setText(selectionPreview->text() + QStringLiteral("\n随机设备按每轮最多 %1 台执行，预计 %2 轮；每轮结束后可暂停或停止，未停止会继续直到全部测完。")
      .arg(batchSize)
      .arg(randomRoundCount));
  };

  auto refreshHammerDevices = std::make_shared<std::function<bool()>>();
  *refreshHammerDevices = [this, currentDevices, populateHammerCombo, updatePreview]() {
    waitForUwbUuidRefresh();
    *currentDevices = collectUwbDevices();
    (*populateHammerCombo)();
    (*updatePreview)();
    return !currentDevices->isEmpty();
  };

  (*populateHammerCombo)();
  hammerCombo->setRefreshCallback([refreshHammerDevices]() {
    (*refreshHammerDevices)();
  });

  QObject::connect(hammerCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), dlg, [updatePreview](int) {
    (*updatePreview)();
  });
  QObject::connect(hammerEdit, &QLineEdit::textChanged, dlg, [updatePreview](const QString&) {
    (*updatePreview)();
  });
  QObject::connect(randomBatchSpin, QOverload<int>::of(&QSpinBox::valueChanged), dlg, [this, updatePreview](int value) {
    setUwbRandomTargetsPerRound(value);
    (*updatePreview)();
  });
  (*updatePreview)();

  auto* buttonRow = new QHBoxLayout();
  buttonRow->addStretch();
  auto* startMeasureBtn = new QPushButton(QStringLiteral("开始测距"), dlg);
  auto* endMeasureBtn = new QPushButton(QStringLiteral("发送测距结束"), dlg);
  auto* closeBtn = new QPushButton(QStringLiteral("关闭"), dlg);
  buttonRow->addWidget(startMeasureBtn);
  buttonRow->addWidget(endMeasureBtn);
  buttonRow->addWidget(closeBtn);
  root->addLayout(buttonRow);

  QObject::connect(startMeasureBtn, &QPushButton::clicked, dlg, [this, currentDevices, refreshHammerDevices, dlg, hammerCombo, hammerEdit, randomBatchSpin, parseHammerMeasureChannel]() {
    if (uwbAutoSessionActive_) {
      showSafeInformation(dlg, QStringLiteral("测距进行中"), QStringLiteral("当前已有一轮 UWB 自动测距在运行，请先等待结束或取消。"));
      return;
    }

    if (!(*refreshHammerDevices)()) {
      showSafeWarning(dlg, QStringLiteral("设备未就绪"), QStringLiteral("已刷新设备列表，但当前没有带 UUID 的在线设备。"));
      return;
    }

    const QString anchorUuid = normalizeUuid6(hammerEdit->text().trimmed().isEmpty()
                                              ? hammerCombo->currentData().toString()
                                              : hammerEdit->text());
    if (anchorUuid.size() != 6) {
      showSafeWarning(dlg, QStringLiteral("参数缺失"), QStringLiteral("请选择或输入有效的锤击点 UUID。"));
      return;
    }

    quint8 measureChannel = 0;
    QString channelError;
    if (!parseHammerMeasureChannel(&measureChannel, &channelError)) {
      showSafeWarning(dlg, QStringLiteral("参数错误"), channelError);
      return;
    }

    int anchorIndex = -1;
    for (int index = 0; index < currentDevices->size(); ++index) {
      if (normalizeUuid6(currentDevices->at(index).uuid6) == anchorUuid) {
        anchorIndex = index;
        break;
      }
    }
    if (anchorIndex < 0) {
      showSafeWarning(dlg, QStringLiteral("设备不在线"), QStringLiteral("当前没有匹配该 UUID 的在线设备。"));
      return;
    }

    QVector<int> stationIndices;
    QVector<int> randomIndices;
    QStringList stationUuids;
    QStringList randomUuids;
    QString errorMessage;
    if (!selectHammerModeTargets(*currentDevices, anchorUuid, &stationIndices, &randomIndices, &stationUuids, &randomUuids, &errorMessage)) {
      showSafeWarning(dlg, QStringLiteral("无法开始测距"), errorMessage);
      return;
    }

    const int randomTargetsPerRound = randomBatchSpin ? randomBatchSpin->value() : uwbRandomTargetsPerRound();
    setUwbRandomTargetsPerRound(randomTargetsPerRound);
    QVector<AutoUwbScheduleItem> customSchedule = buildAnchoredAutoUwbSchedule(anchorIndex, stationIndices, randomIndices, randomTargetsPerRound);
    for (auto& item : customSchedule) item.measureChannel = measureChannel;
    if (customSchedule.isEmpty()) {
      showSafeWarning(dlg, QStringLiteral("无法开始测距"), QStringLiteral("当前没有生成任何锤击测距任务。"));
      return;
    }

    const QString description = QStringLiteral("锤击模式：锤击点 %1，对 %2 台基站和 %3 台其他设备测距，通道=%4")
      .arg(anchorUuid)
      .arg(stationUuids.size())
      .arg(randomUuids.size())
      .arg(measureChannel)
      + QStringLiteral("；每轮随机设备数=%1").arg(randomTargetsPerRound);
    if (ui_.sys_status_texts_6) {
      ui_.sys_status_texts_6->append(QStringLiteral("[HAMMER] %1").arg(description));
    }
    QTimer::singleShot(0, this, [this, currentDevices, customSchedule, description, measureChannel]() {
      runAutoUwbRanging(*currentDevices, 4, false, true, true, customSchedule, description, measureChannel);
    });
  });

  QObject::connect(endMeasureBtn, &QPushButton::clicked, dlg, [this, dlg]() {
    const QByteArray endPacket = buildUwbHostAtPacket("END0", 0);
    sendUwbHostControlPacket(endPacket,
      QStringLiteral("ui-hammer-mode-end"),
      QStringLiteral("测距结束指令 END0"));
    if (ui_.sys_status_texts_6) {
      ui_.sys_status_texts_6->append(QStringLiteral("[HAMMER] 已发送测距结束通知；旧版外部上位机兼容指令已在后台尝试发送"));
      ui_.sys_status_texts_6->append(QStringLiteral("[HAMMER] END0 HEX -> %1").arg(bytesToUpperHex(endPacket)));
    }
    showSafeInformation(dlg, QStringLiteral("已发送"), QStringLiteral("已发送测距结束指令 END0。"));
  });

  QObject::connect(closeBtn, &QPushButton::clicked, dlg, &QDialog::close);
  dlg->show();
  dlg->raise();
  dlg->activateWindow();
}

void AppWindow::onScanModeClicked(){
  if (scanModeDialog_) {
    scanModeDialog_->show();
    scanModeDialog_->raise();
    scanModeDialog_->activateWindow();
    return;
  }

  const bool refreshed = waitForUwbUuidRefresh();
  const QVector<UwbDeviceEntry> onlineDevices = collectUwbDevices();

  QSet<QString> stationUuidSet;
  for (const QString& rawStationUuid : effectiveKnownBaseStationUuids()) {
    const QString stationUuid = normalizeUuid6(rawStationUuid);
    if (stationUuid.size() == 6) stationUuidSet.insert(stationUuid);
  }

  QVector<UwbDeviceEntry> candidateDevices;
  candidateDevices.reserve(onlineDevices.size());
  for (const auto& device : onlineDevices) {
    const QString uuid6 = normalizeUuid6(device.uuid6);
    if (uuid6.size() != 6) continue;
    if (stationUuidSet.contains(uuid6)) continue;
    candidateDevices.push_back(device);
  }

  if (candidateDevices.size() < 2) {
    showSafeWarning(this,
      QStringLiteral("无可用设备"),
      refreshed
        ? QStringLiteral("已刷新设备列表，但当前可用于扫描模式的非基站在线设备不足 2 台。")
        : QStringLiteral("当前可用于扫描模式的非基站在线设备不足 2 台。"));
    return;
  }

  auto* dlg = new QDialog(this);
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  dlg->setModal(false);
  dlg->setWindowModality(Qt::NonModal);
  dlg->setWindowTitle(QStringLiteral("扫描模式"));
  dlg->resize(760, 560);
  dlg->setMinimumSize(680, 480);
  scanModeDialog_ = dlg;
  QObject::connect(dlg, &QDialog::destroyed, this, [this]() {
    scanModeDialog_ = nullptr;
  });

  auto* root = new QVBoxLayout(dlg);
  auto* tip = new QLabel(QStringLiteral("扫描模式会从当前在线的非基站设备中随机抽取 N 台，先跑串行测距，再跑并行测距，对比总时间、测试组数、成功数和失败数，最后输出报告。"), dlg);
  tip->setWordWrap(true);
  root->addWidget(tip);

  auto* form = new QFormLayout();
  auto* countSpin = new QSpinBox(dlg);
  auto* channelEdit = new QLineEdit(dlg);
  countSpin->setRange(2, static_cast<int>(candidateDevices.size()));
  countSpin->setValue(std::min(6, static_cast<int>(candidateDevices.size())));
  channelEdit->setText(QStringLiteral("4"));
  channelEdit->setPlaceholderText(QStringLiteral("测距信道，支持十进制或 0x 前缀十六进制"));
  form->addRow(QStringLiteral("随机设备数 N:"), countSpin);
  form->addRow(QStringLiteral("测距信道:"), channelEdit);
  root->addLayout(form);

  auto* previewLabel = new QLabel(dlg);
  previewLabel->setWordWrap(true);
  root->addWidget(previewLabel);

  auto* reportText = new QPlainTextEdit(dlg);
  reportText->setReadOnly(true);
  root->addWidget(reportText, 1);

  auto* buttonRow = new QHBoxLayout();
  buttonRow->addStretch();
  auto* randomizeBtn = new QPushButton(QStringLiteral("重新随机"), dlg);
  auto* startBtn = new QPushButton(QStringLiteral("开始扫描"), dlg);
  auto* closeBtn = new QPushButton(QStringLiteral("关闭"), dlg);
  buttonRow->addWidget(randomizeBtn);
  buttonRow->addWidget(startBtn);
  buttonRow->addWidget(closeBtn);
  root->addLayout(buttonRow);

  auto selectedDevices = std::make_shared<QVector<UwbDeviceEntry>>();

  auto parseMeasureChannel = [channelEdit](quint8* channelOut, QString* errorMessage) -> bool {
    bool ok = true;
    quint32 channelValue = 0;
    const QString channelText = channelEdit->text().trimmed();
    if (!channelText.isEmpty()) {
      if (channelText.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        channelValue = channelText.mid(2).toUInt(&ok, 16);
      } else {
        channelValue = channelText.toUInt(&ok, 10);
      }
      if (!ok) {
        if (errorMessage) *errorMessage = QStringLiteral("测距信道解析失败，请输入十进制或 0x 前缀十六进制。");
        return false;
      }
      if (channelValue > 0xFFu) {
        if (errorMessage) *errorMessage = QStringLiteral("测距信道超出范围，必须在 0-255 之间。");
        return false;
      }
    }
    if (channelOut) *channelOut = static_cast<quint8>(channelValue & 0xFFu);
    return true;
  };

  auto rerollSelection = [this, countSpin, previewLabel, selectedDevices, candidateDevices]() {
    QVector<UwbDeviceEntry> shuffled = candidateDevices;
    for (int index = shuffled.size() - 1; index > 0; --index) {
      const int swapIndex = QRandomGenerator::global()->bounded(index + 1);
      shuffled.swapItemsAt(index, swapIndex);
    }

    const int pickCount = std::min(countSpin->value(), static_cast<int>(shuffled.size()));
    selectedDevices->clear();
    selectedDevices->reserve(pickCount);
    QStringList chosenUuids;
    for (int index = 0; index < pickCount; ++index) {
      selectedDevices->push_back(shuffled[index]);
      chosenUuids.push_back(QStringLiteral("%1(%2)").arg(shuffled[index].uuid6, shuffled[index].ip));
    }

    const QVector<AutoUwbScheduleItem> sequentialSchedule = buildSequentialAutoUwbSchedule(selectedDevices->size());
    const QVector<AutoUwbScheduleItem> parallelSchedule = buildParallelAutoUwbSchedule(*selectedDevices);
    const int sequentialRounds = sequentialSchedule.isEmpty() ? 0 : sequentialSchedule.constLast().round;
    const int parallelRounds = parallelSchedule.isEmpty() ? 0 : parallelSchedule.constLast().round;
    previewLabel->setText(QStringLiteral("本次随机抽取 %1 台设备：%2\n串行预估：%3 组，%4 轮。并行预估：%5 组，%6 轮。")
      .arg(selectedDevices->size())
      .arg(chosenUuids.join(QStringLiteral(", ")))
      .arg(sequentialSchedule.size())
      .arg(sequentialRounds)
      .arg(parallelSchedule.size())
      .arg(parallelRounds));
  };

  auto formatRunStatus = [](const UwbAutoRunReport& report) {
    return report.cancelled
      ? QStringLiteral("用户取消")
      : (report.completed ? QStringLiteral("完成") : QStringLiteral("未完成"));
  };

  auto formatRunReport = [this, formatRunStatus](const QString& modeName, const UwbAutoRunReport& report) {
    if (!report.started) {
      return QStringLiteral("%1：未启动。%2")
        .arg(modeName, report.note.isEmpty() ? QStringLiteral("没有生成任务") : report.note);
    }

    QStringList lines;
    lines << QStringLiteral("%1").arg(modeName);
    lines << QStringLiteral("总时间：%1").arg(formatElapsedDuration(report.elapsedMs));
    lines << QStringLiteral("测试组数：%1").arg(report.totalTaskCount);
    lines << QStringLiteral("轮数：%1").arg(report.totalRoundCount);
    lines << QStringLiteral("成功：%1").arg(report.successCount);
    lines << QStringLiteral("失败：%1").arg(report.failedCount);
    lines << QStringLiteral("状态：%1").arg(formatRunStatus(report));
    if (!report.note.isEmpty()) lines << QStringLiteral("备注：%1").arg(report.note);
    return lines.join(QStringLiteral("\n"));
  };

  auto buildRunReportHtml = [formatRunStatus](const QString& modeName, const UwbAutoRunReport& report) {
    QStringList rows;
    rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>模式</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td></tr>")
              .arg(modeName.toHtmlEscaped());

    if (!report.started) {
      rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>状态</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>未启动</td></tr>");
      rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>说明</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td></tr>")
                .arg((report.note.isEmpty() ? QStringLiteral("没有生成任务") : report.note).toHtmlEscaped());
    } else {
      rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>总时间</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td></tr>")
                .arg(formatElapsedDuration(report.elapsedMs).toHtmlEscaped());
      rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>测试组数</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td></tr>")
                .arg(report.totalTaskCount);
      rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>轮数</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td></tr>")
                .arg(report.totalRoundCount);
      rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>成功</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td></tr>")
                .arg(report.successCount);
      rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>失败</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td></tr>")
                .arg(report.failedCount);
      rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>状态</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td></tr>")
                .arg(formatRunStatus(report).toHtmlEscaped());
      if (!report.note.isEmpty()) {
        rows << QStringLiteral("<tr><td style='padding:8px 12px;border:1px solid #d7dee7;'>备注</td><td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td></tr>")
                  .arg(report.note.toHtmlEscaped());
      }
    }

    return QStringLiteral(
      "<div style='margin-top:18px;'>"
      "<div style='font-size:18px;font-weight:700;color:#1f2937;margin-bottom:8px;'>%1</div>"
      "<table cellspacing='0' cellpadding='0' style='width:100%%;border-collapse:collapse;background:#ffffff;'>%2</table>"
      "</div>")
      .arg(modeName.toHtmlEscaped(), rows.join(QString()));
  };

  auto showFormalScanReportDialog = [this](const QString& reportHtml, const QString& reportTitle) {
    auto* reportDlg = scanModeReportDialog_.data();
    auto* browser = scanModeReportBrowser_.data();
    if (!reportDlg || !browser) {
      reportDlg = new QDialog(this);
      reportDlg->setAttribute(Qt::WA_DeleteOnClose);
      reportDlg->setModal(false);
      reportDlg->setWindowModality(Qt::NonModal);
      reportDlg->resize(900, 700);
      reportDlg->setMinimumSize(760, 560);

      auto* layout = new QVBoxLayout(reportDlg);
      browser = new QTextBrowser(reportDlg);
      browser->setOpenExternalLinks(false);
      layout->addWidget(browser, 1);

      auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, Qt::Horizontal, reportDlg);
      QObject::connect(buttons, &QDialogButtonBox::rejected, reportDlg, &QDialog::close);
      layout->addWidget(buttons);

      scanModeReportDialog_ = reportDlg;
      scanModeReportBrowser_ = browser;
      QObject::connect(reportDlg, &QDialog::destroyed, this, [this]() {
        scanModeReportDialog_ = nullptr;
        scanModeReportBrowser_ = nullptr;
      });
    }

    reportDlg->setWindowTitle(reportTitle);
    browser->setHtml(reportHtml);
    reportDlg->show();
    reportDlg->raise();
    reportDlg->activateWindow();
  };

  rerollSelection();

  QObject::connect(countSpin, QOverload<int>::of(&QSpinBox::valueChanged), dlg, [rerollSelection](int) {
    rerollSelection();
  });
  QObject::connect(randomizeBtn, &QPushButton::clicked, dlg, [rerollSelection]() {
    rerollSelection();
  });
  QObject::connect(closeBtn, &QPushButton::clicked, dlg, &QDialog::close);

  QPointer<QDialog> safeDlg(dlg);
  QPointer<QSpinBox> safeCountSpin(countSpin);
  QPointer<QLineEdit> safeChannelEdit(channelEdit);
  QPointer<QPushButton> safeRandomizeBtn(randomizeBtn);
  QPointer<QPushButton> safeStartBtn(startBtn);
  QPointer<QPushButton> safeCloseBtn(closeBtn);
  QPointer<QPlainTextEdit> safeReportText(reportText);
  QPointer<QLabel> safePreviewLabel(previewLabel);

  QObject::connect(startBtn, &QPushButton::clicked, dlg, [this,
                                                          safeDlg,
                                                          safeCountSpin,
                                                          safeChannelEdit,
                                                          safeRandomizeBtn,
                                                          safeStartBtn,
                                                          safeCloseBtn,
                                                          safeReportText,
                                                          safePreviewLabel,
                                                          selectedDevices,
                                                          parseMeasureChannel,
                                                          formatRunReport,
                                                          buildRunReportHtml,
                                                          showFormalScanReportDialog]() {
    if (uwbAutoSessionActive_) {
      showSafeInformation(safeDlg, QStringLiteral("测距进行中"), QStringLiteral("当前已有一轮 UWB 自动测距在运行，请先等待结束或取消。"));
      return;
    }
    if (selectedDevices->size() < 2) {
      showSafeWarning(safeDlg, QStringLiteral("设备不足"), QStringLiteral("当前随机选中的设备不足 2 台，无法开始扫描。"));
      return;
    }

    quint8 measureChannel = 0;
    QString channelError;
    if (!parseMeasureChannel(&measureChannel, &channelError)) {
      showSafeWarning(safeDlg, QStringLiteral("参数错误"), channelError);
      return;
    }

    if (safeCountSpin) safeCountSpin->setEnabled(false);
    if (safeChannelEdit) safeChannelEdit->setEnabled(false);
    if (safeRandomizeBtn) safeRandomizeBtn->setEnabled(false);
    if (safeStartBtn) safeStartBtn->setEnabled(false);
    if (safeCloseBtn) safeCloseBtn->setEnabled(false);
    if (safeReportText) {
      safeReportText->clear();
      safeReportText->appendPlainText(QStringLiteral("开始扫描模式测试，请查看一键测距进度窗口。"));
    }
    qApp->processEvents();

    UwbAutoRunReport serialReport;
    runAutoUwbRanging(*selectedDevices,
      4,
      false,
      true,
      true,
      {},
      QStringLiteral("扫描模式：串行基准"),
      measureChannel,
      &serialReport);

    UwbAutoRunReport parallelReport;
    if (!serialReport.cancelled && serialReport.started) {
      runAutoUwbRanging(*selectedDevices,
        4,
        true,
        true,
        true,
        {},
        QStringLiteral("扫描模式：并行基准"),
        measureChannel,
        &parallelReport);
    } else {
      parallelReport.note = QStringLiteral("串行阶段未完成，未继续执行并行阶段。");
    }

    QStringList reportLines;
    QStringList deviceLines;
    for (const auto& device : *selectedDevices) {
      deviceLines << QStringLiteral("%1(%2)").arg(device.uuid6, device.ip);
    }
    reportLines << QStringLiteral("扫描模式报告");
    reportLines << QStringLiteral("抽样设备数：%1").arg(selectedDevices->size());
    reportLines << QStringLiteral("测距信道：%1").arg(measureChannel);
    reportLines << QStringLiteral("设备列表：%1").arg(deviceLines.join(QStringLiteral(", ")));
    reportLines << QString();
    reportLines << formatRunReport(QStringLiteral("串行测距"), serialReport);
    reportLines << QString();
    reportLines << formatRunReport(QStringLiteral("并行测距"), parallelReport);
    reportLines << QString();

    if (serialReport.started && parallelReport.started && serialReport.completed && parallelReport.completed) {
      if (serialReport.elapsedMs < parallelReport.elapsedMs) {
        reportLines << QStringLiteral("结论：本次串行测距更快，快了 %1。")
          .arg(formatElapsedDuration(parallelReport.elapsedMs - serialReport.elapsedMs));
      } else if (parallelReport.elapsedMs < serialReport.elapsedMs) {
        reportLines << QStringLiteral("结论：本次并行测距更快，快了 %1。")
          .arg(formatElapsedDuration(serialReport.elapsedMs - parallelReport.elapsedMs));
      } else {
        reportLines << QStringLiteral("结论：本次串行和并行总时间相同。");
      }
    } else {
      reportLines << QStringLiteral("结论：本次扫描未拿到完整的串行/并行对比结果，请检查失败项和取消状态。");
    }

    QString conclusionText;
    if (serialReport.started && parallelReport.started && serialReport.completed && parallelReport.completed) {
      if (serialReport.elapsedMs < parallelReport.elapsedMs) {
        conclusionText = QStringLiteral("本次串行测距更快，快了 %1。")
          .arg(formatElapsedDuration(parallelReport.elapsedMs - serialReport.elapsedMs));
      } else if (parallelReport.elapsedMs < serialReport.elapsedMs) {
        conclusionText = QStringLiteral("本次并行测距更快，快了 %1。")
          .arg(formatElapsedDuration(serialReport.elapsedMs - parallelReport.elapsedMs));
      } else {
        conclusionText = QStringLiteral("本次串行和并行总时间相同。");
      }
    } else {
      conclusionText = QStringLiteral("本次扫描未拿到完整的串行/并行对比结果，请检查失败项和取消状态。");
    }

    reportLines.removeLast();
    reportLines << QStringLiteral("结论：%1").arg(conclusionText);

    const QString finalReport = reportLines.join(QStringLiteral("\n"));
    if (safeReportText) safeReportText->setPlainText(finalReport);

    const QString generatedAt = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd hh:mm:ss"));
    const QString overviewTable = QStringLiteral(
      "<table cellspacing='0' cellpadding='0' style='width:100%%;border-collapse:collapse;background:#ffffff;margin-top:16px;'>"
      "<tr>"
      "<td style='padding:8px 12px;border:1px solid #d7dee7;background:#f6f8fb;color:#4b5563;width:160px;'>生成时间</td>"
      "<td style='padding:8px 12px;border:1px solid #d7dee7;'>%1</td>"
      "</tr>"
      "<tr>"
      "<td style='padding:8px 12px;border:1px solid #d7dee7;background:#f6f8fb;color:#4b5563;'>抽样设备数</td>"
      "<td style='padding:8px 12px;border:1px solid #d7dee7;'>%2</td>"
      "</tr>"
      "<tr>"
      "<td style='padding:8px 12px;border:1px solid #d7dee7;background:#f6f8fb;color:#4b5563;'>测距信道</td>"
      "<td style='padding:8px 12px;border:1px solid #d7dee7;'>%3</td>"
      "</tr>"
      "<tr>"
      "<td style='padding:8px 12px;border:1px solid #d7dee7;background:#f6f8fb;color:#4b5563;'>设备列表</td>"
      "<td style='padding:8px 12px;border:1px solid #d7dee7;'>%4</td>"
      "</tr>"
      "</table>")
      .arg(generatedAt.toHtmlEscaped())
      .arg(selectedDevices->size())
      .arg(measureChannel)
      .arg(deviceLines.join(QStringLiteral("<br/> ")).toHtmlEscaped().replace(QStringLiteral("&lt;br/&gt; "), QStringLiteral("<br/>")));

    const QString conclusionCard = QStringLiteral(
      "<div style='margin-top:18px;padding:16px 18px;background:#eef6ff;border:1px solid #b8d3f0;'>"
      "<div style='font-size:18px;font-weight:700;color:#123a63;margin-bottom:8px;'>结论</div>"
      "<div style='font-size:15px;line-height:1.7;color:#1f2937;'>%1</div>"
      "</div>")
      .arg(conclusionText.toHtmlEscaped());

    const QString reportHtml = QStringLiteral(
      "<html><body style='font-family:""Microsoft YaHei"",sans-serif;background:#f3f5f7;color:#1f2937;padding:20px;'>"
      "<div style='max-width:820px;margin:0 auto;background:#ffffff;border:1px solid #d7dee7;padding:24px 28px;'>"
      "<div style='font-size:26px;font-weight:700;color:#14213d;'>扫描模式测试报告</div>"
      "<div style='margin-top:6px;font-size:13px;color:#6b7280;'>对随机抽样设备执行串行与并行测距，并输出本次测试对比结果。</div>"
      "%1%2%3%4"
      "</div></body></html>")
      .arg(overviewTable,
           buildRunReportHtml(QStringLiteral("串行测距"), serialReport),
           buildRunReportHtml(QStringLiteral("并行测距"), parallelReport),
           conclusionCard);

    showFormalScanReportDialog(reportHtml, QStringLiteral("扫描模式测试报告"));

    const QString flatReport = QString(finalReport).replace(QStringLiteral("\n"), QStringLiteral(" | "));
    if (ui_.sys_status_texts_6) {
      ui_.sys_status_texts_6->append(QStringLiteral("[SCAN] %1").arg(flatReport));
    } else {
      appendLog(finalReport);
    }
    if (safePreviewLabel) safePreviewLabel->setText(QStringLiteral("扫描完成，可重新随机设备再次测试。"));

    if (safeCountSpin) safeCountSpin->setEnabled(true);
    if (safeChannelEdit) safeChannelEdit->setEnabled(true);
    if (safeRandomizeBtn) safeRandomizeBtn->setEnabled(true);
    if (safeStartBtn) safeStartBtn->setEnabled(true);
    if (safeCloseBtn) safeCloseBtn->setEnabled(true);
  });

  dlg->show();
  dlg->raise();
  dlg->activateWindow();
}

void AppWindow::onSendUwbClicked(){
  const bool refreshed = waitForUwbUuidRefresh();
  QStringList onlineIps;
  QSet<QString> seenIps;
  for (const auto& ip : lastSensors_) {
    if (seenIps.contains(ip)) continue;
    seenIps.insert(ip);
    onlineIps.push_back(ip);
  }
  const QVector<UwbDeviceEntry> devices = collectUwbDevices();
  if (onlineIps.isEmpty()){
    appendUwbLog(refreshed
      ? QStringLiteral("[UWB] 已刷新在线设备列表，但当前没有在线设备")
      : QStringLiteral("[UWB] 当前无在线设备，请稍后重试"));
    return;
  }

  QStringList missingUuidIps;
  QSet<QString> readyIps;
  for (const auto& dev : devices) readyIps.insert(dev.ip);
  for (const auto& ip : onlineIps){
    if (!readyIps.contains(ip)) missingUuidIps << ip;
  }

  auto* dlg = new QDialog(this);
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  dlg->setModal(false);
  dlg->setWindowModality(Qt::NonModal);
  dlg->setWindowTitle(QStringLiteral("UWB控制面板(0-5；BROD 7-10)"));
  dlg->resize(780, 560);
  dlg->setMinimumSize(720, 420);

  auto* outerLayout = new QVBoxLayout(dlg);
  outerLayout->setContentsMargins(8, 8, 8, 8);
  outerLayout->setSpacing(0);
  auto* scrollArea = new QScrollArea(dlg);
  scrollArea->setWidgetResizable(true);
  scrollArea->setFrameShape(QFrame::NoFrame);
  scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  outerLayout->addWidget(scrollArea);
  auto* content = new QWidget(scrollArea);
  scrollArea->setWidget(content);

  auto* root = new QVBoxLayout(content);
  root->setContentsMargins(8, 8, 8, 8);
  root->setSpacing(10);
  auto* tip = new QLabel(QStringLiteral("当前按设备侧 uwb_control(uint64_t para) 对齐发送。para 拆分方式为：低16位 target_addr，中间16位 command_code，测距信道放在 [39:32]，高24位保留为 0；本面板默认信道为 4。"), content);
  tip->setWordWrap(true);
  root->addWidget(tip);

  auto* descLabel = new QLabel(QStringLiteral("UWB命令定义：0 关闭UWB，1 reset->idle，2 授时主机，3 授时从机，4 测距发起端，5 测距接收端。另有 BROD 广播参数 7 开启Wi-Fi、8 关闭Wi-Fi、9 重启TCP、10 关闭TCP，均发送给所有在线设备。原有单次/一键测距流程保留。"), content);
  descLabel->setWordWrap(true);
  root->addWidget(descLabel);

  auto* taskInfoLabel = new QLabel(content);
  taskInfoLabel->setWordWrap(true);
  root->addWidget(taskInfoLabel);

  if (!missingUuidIps.isEmpty()){
    auto* missingLabel = new QLabel(QStringLiteral("以下在线设备暂未收到 UUID，目标地址请手动输入或等待 UUID 刷新：%1").arg(missingUuidIps.join(", ")), content);
    missingLabel->setWordWrap(true);
    root->addWidget(missingLabel);
  }

  auto* form = new QFormLayout();
  auto* senderCombo = new QComboBox(content);
  auto* targetCombo = new QComboBox(content);
  auto* targetEdit = new QLineEdit(content);
  auto* flagSpin = new QSpinBox(content);
  auto* stationPriorityCheck = new QCheckBox(QStringLiteral("基站优先 + 随机6台"), content);
  auto* parallelGroupsCheck = new QCheckBox(QStringLiteral("每组同时发送测距指令"), content);
  auto* skipResetBeforeCheck = new QCheckBox(QStringLiteral("关闭测距前 reset"), content);
  auto* skipResetAfterCheck = new QCheckBox(QStringLiteral("关闭测距后 reset"), content);
  auto* parallelHintLabel = new QLabel(QStringLiteral("不勾选：每组每一对按顺序测距；勾选：同一轮内各组按50ms间隔并发发送。"), content);
  auto* stationHintLabel = new QLabel(content);
  auto* remainParaEdit = new QLineEdit(content);
  auto* statusLabel = new QLabel(content);
  senderCombo->setEditable(false);
  targetCombo->setEditable(false);
  targetCombo->addItem(QStringLiteral("不指定目标(发送 0/1 时可用)"), QString());
  targetEdit->setPlaceholderText(QStringLiteral("手动输入目标UUID，优先于下拉框，例如 123456"));
  flagSpin->setRange(0, 10);
  flagSpin->setValue(4);
  flagSpin->setToolTip(QStringLiteral("0-5 作为 UWB 命令码；7-10 作为 BROD 广播参数（Wi-Fi/TCP 控制）。"));
  stationPriorityCheck->setChecked(false);
  stationPriorityCheck->setToolTip(QStringLiteral("勾选后，一键测距仍沿用默认自动流程，只是会缩小测距任务集合：优先包含与已记录基站相关的设备对，并补充随机设备对。"));
  parallelGroupsCheck->setChecked(false);
  parallelGroupsCheck->setToolTip(QStringLiteral("不勾选时按顺序逐对测距，勾选后同一轮各组按50ms间隔并发发送。"));
  skipResetBeforeCheck->setChecked(true);
  skipResetAfterCheck->setChecked(true);
  skipResetBeforeCheck->setEnabled(false);
  skipResetAfterCheck->setEnabled(false);
  skipResetBeforeCheck->setToolTip(QStringLiteral("当前版本已取消测距前双端 reset 逻辑。"));
  skipResetAfterCheck->setToolTip(QStringLiteral("当前版本已取消测距后双端 reset 逻辑。"));
  parallelHintLabel->setWordWrap(true);
  stationHintLabel->setWordWrap(true);
  remainParaEdit->setPlaceholderText(QStringLiteral("可输入十进制或 0x 前缀十六进制；测距信道常用 0/2/4/5"));
  remainParaEdit->setText(QStringLiteral("4"));
  statusLabel->setWordWrap(true);
  statusLabel->setText(QStringLiteral("请选择发送对象；UWB 4 需要目标UUID，UWB 5 使用 target_addr=0；BROD 7-10 不需要选择目标。"));

  auto parseMeasureChannel = [remainParaEdit](quint8* channelOut, QString* errorMessage) -> bool {
    bool ok = true;
    quint32 channelValue = 0;
    const QString channelText = remainParaEdit->text().trimmed();
    if (!channelText.isEmpty()) {
      if (channelText.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        channelValue = channelText.mid(2).toUInt(&ok, 16);
      } else {
        channelValue = channelText.toUInt(&ok, 10);
      }
      if (!ok) {
        if (errorMessage) *errorMessage = QStringLiteral("[UWB] 测距信道解析失败，请输入十进制或 0x 前缀十六进制。");
        return false;
      }
      if (channelValue > 0xFFu) {
        if (errorMessage) *errorMessage = QStringLiteral("[UWB] 测距信道超出范围，必须在 0-255 之间。");
        return false;
      }
    }
    if (channelOut) *channelOut = static_cast<quint8>(channelValue & 0xFFu);
    return true;
  };

  const QVector<AutoUwbScheduleItem> parallelSchedule = buildParallelAutoUwbSchedule(devices);
  const QVector<AutoUwbScheduleItem> sequentialSchedule = buildSequentialAutoUwbSchedule(devices.size());

  auto effectiveBaseStationUuids = [this]() {
    return effectiveKnownBaseStationUuids();
  };

  auto selectStationPriorityTargets = [this, devices](const QString& anchorUuid,
                                                       QVector<int>* stationIndicesOut,
                                                       QVector<int>* randomIndicesOut,
                                                       QStringList* stationUuidsOut,
                                                       QStringList* randomUuidsOut,
                                                       QString* errorMessage,
                                                       const QStringList& configuredStationUuids) {
    if (stationIndicesOut) stationIndicesOut->clear();
    if (randomIndicesOut) randomIndicesOut->clear();
    if (stationUuidsOut) stationUuidsOut->clear();
    if (randomUuidsOut) randomUuidsOut->clear();
    if (errorMessage) errorMessage->clear();

    const QString normalizedAnchorUuid = normalizeUuid6(anchorUuid);
    if (normalizedAnchorUuid.size() != 6) {
      if (errorMessage) *errorMessage = QStringLiteral("请先选择有效的发送对象 UUID。");
      return false;
    }
    if (configuredStationUuids.size() < 2) {
      if (errorMessage) *errorMessage = QStringLiteral("请先在 choose_uuid 中记录基站，或先完成一次标定并保存至少 2 台基站。");
      return false;
    }

    QHash<QString, int> indexByUuid;
    for (int index = 0; index < devices.size(); ++index) {
      indexByUuid.insert(normalizeUuid6(devices[index].uuid6), index);
    }

    QSet<QString> stationUuidSet;
    QVector<int> stationIndices;
    QStringList stationUuids;
    QStringList missingStations;
    for (const QString& rawStationUuid : configuredStationUuids) {
      const QString stationUuid = normalizeUuid6(rawStationUuid);
      if (stationUuid.size() != 6 || stationUuidSet.contains(stationUuid)) continue;
      stationUuidSet.insert(stationUuid);
      const auto it = indexByUuid.constFind(stationUuid);
      if (it == indexByUuid.constEnd()) {
        missingStations.push_back(stationUuid);
        continue;
      }
      if (stationUuid == normalizedAnchorUuid) continue;
      stationIndices.push_back(it.value());
      stationUuids.push_back(stationUuid);
    }

    if (!missingStations.isEmpty()) {
      if (errorMessage) *errorMessage = QStringLiteral("以下已标记基站当前不在线或未获取 UUID：%1").arg(missingStations.join(QStringLiteral(", ")));
      return false;
    }
    if (stationIndices.isEmpty()) {
      if (errorMessage) *errorMessage = QStringLiteral("当前锚点之外没有可用在线基站，无法执行基站优先模式。");
      return false;
    }

    QVector<int> randomCandidates;
    for (int index = 0; index < devices.size(); ++index) {
      const QString uuid = normalizeUuid6(devices[index].uuid6);
      if (uuid == normalizedAnchorUuid || stationUuidSet.contains(uuid)) continue;
      randomCandidates.push_back(index);
    }

    for (int index = randomCandidates.size() - 1; index > 0; --index) {
      const int swapIndex = QRandomGenerator::global()->bounded(index + 1);
      randomCandidates.swapItemsAt(index, swapIndex);
    }

    const int randomPickCount = std::min<int>(6, static_cast<int>(randomCandidates.size()));
    QVector<int> randomIndices;
    QStringList randomUuids;
    for (int index = 0; index < randomPickCount; ++index) {
      randomIndices.push_back(randomCandidates[index]);
      randomUuids.push_back(devices[randomCandidates[index]].uuid6);
    }

    if (stationIndicesOut) *stationIndicesOut = stationIndices;
    if (randomIndicesOut) *randomIndicesOut = randomIndices;
    if (stationUuidsOut) *stationUuidsOut = stationUuids;
    if (randomUuidsOut) *randomUuidsOut = randomUuids;
    return true;
  };

  auto buildStationPrioritySchedule = [this,
                                       devices,
                                       parallelSchedule,
                                       sequentialSchedule,
                                       effectiveBaseStationUuids,
                                       selectStationPriorityTargets](bool sendGroupsInParallel,
                                                                     QString* errorMessage,
                                                                     int* activeAnchorCountOut,
                                                                     int* totalStationTaskCountOut,
                                                                     int* totalRandomTaskCountOut) {
    if (errorMessage) errorMessage->clear();
    if (activeAnchorCountOut) *activeAnchorCountOut = 0;
    if (totalStationTaskCountOut) *totalStationTaskCountOut = 0;
    if (totalRandomTaskCountOut) *totalRandomTaskCountOut = 0;

    QSet<quint64> selectedPairs;
    int activeAnchorCount = 0;
    int totalStationTaskCount = 0;
    int totalRandomTaskCount = 0;

    auto makePairKey = [](int lhs, int rhs) -> quint64 {
      const int first = std::min(lhs, rhs);
      const int second = std::max(lhs, rhs);
      return (static_cast<quint64>(static_cast<quint32>(first)) << 32)
           | static_cast<quint32>(second);
    };

    const QStringList configuredStationUuids = effectiveBaseStationUuids();

    for (int anchorIndex = 0; anchorIndex < devices.size(); ++anchorIndex) {
      QVector<int> stationIndices;
      QVector<int> randomIndices;
      QStringList stationUuids;
      QStringList randomUuids;
      QString oneError;
      if (!selectStationPriorityTargets(devices[anchorIndex].uuid6,
                                        &stationIndices,
                                        &randomIndices,
                                        &stationUuids,
                                        &randomUuids,
                                        &oneError,
                                        configuredStationUuids)) {
        if (errorMessage) {
          *errorMessage = QStringLiteral("设备 %1 无法加入基站优先自动流程：%2")
            .arg(normalizeUuid6(devices[anchorIndex].uuid6), oneError);
        }
        return QVector<AutoUwbScheduleItem>();
      }

      for (int targetIndex : stationIndices) {
        if (targetIndex < 0 || targetIndex == anchorIndex) continue;
        selectedPairs.insert(makePairKey(anchorIndex, targetIndex));
      }
      for (int targetIndex : randomIndices) {
        if (targetIndex < 0 || targetIndex == anchorIndex) continue;
        selectedPairs.insert(makePairKey(anchorIndex, targetIndex));
      }

      ++activeAnchorCount;
      totalStationTaskCount += stationIndices.size();
      totalRandomTaskCount += randomIndices.size();
    }

    const auto& baseSchedule = sequentialSchedule;
    QVector<AutoUwbScheduleItem> filteredSchedule;
    filteredSchedule.reserve(baseSchedule.size());
    for (const auto& item : baseSchedule) {
      if (selectedPairs.contains(makePairKey(item.senderIndex, item.targetIndex))) {
        filteredSchedule.push_back(item);
      }
    }

    if (filteredSchedule.isEmpty()) {
      if (errorMessage) *errorMessage = QStringLiteral("当前基站优先模式没有生成任何测距任务。");
      return QVector<AutoUwbScheduleItem>();
    }

    if (activeAnchorCountOut) *activeAnchorCountOut = activeAnchorCount;
    if (totalStationTaskCountOut) *totalStationTaskCountOut = totalStationTaskCount;
    if (totalRandomTaskCountOut) *totalRandomTaskCountOut = totalRandomTaskCount;
    return filteredSchedule;
  };

  auto updateAutoUwbTaskDescription = [this,
                                       taskInfoLabel,
                                       parallelHintLabel,
                                       stationHintLabel,
                                       stationPriorityCheck,
                                       parallelGroupsCheck,
                                       devices,
                                       parallelSchedule,
                                       sequentialSchedule,
                                       effectiveBaseStationUuids,
                                       buildStationPrioritySchedule]() {
    const bool stationPriorityMode = stationPriorityCheck && stationPriorityCheck->isChecked();
    const bool sendGroupsInParallel = parallelGroupsCheck && parallelGroupsCheck->isChecked();
    const QStringList configuredStationUuids = effectiveBaseStationUuids();
    if (!stationPriorityMode) {
      const auto& activeSchedule = sendGroupsInParallel ? parallelSchedule : sequentialSchedule;
      const int roundCount = activeSchedule.isEmpty() ? 0 : activeSchedule.constLast().round;
      taskInfoLabel->setText(activeSchedule.isEmpty()
        ? QStringLiteral("当前可用设备 %1 台；当前模式下没有生成可执行的一键测距任务。")
            .arg(devices.size())
        : QStringLiteral("当前可用设备 %1 台；本次一键测距将生成 %2 对任务，共 %3 轮；当前模式：%4。")
            .arg(devices.size())
            .arg(activeSchedule.size())
            .arg(roundCount)
            .arg(sendGroupsInParallel ? QStringLiteral("固定通道分组并发") : QStringLiteral("按组合顺序逐对测距")));
      parallelHintLabel->setText(sendGroupsInParallel
        ? QStringLiteral("已勾选：会先排除基站，再把其余设备固定分到 1/2/3/4 四个通道组；每轮每个通道只发送本组 1 对设备，组内只和同组设备测距。")
        : QStringLiteral("未勾选：严格按组合顺序逐对测距，例如 a-b, a-c, a-d, b-c, b-d, c-d。"));
      stationHintLabel->setText(configuredStationUuids.isEmpty()
        ? QStringLiteral("未记录基站。若要启用基站优先模式，请先在 choose_uuid 中选择基站，或先完成一次标定并保存基站。")
        : QStringLiteral("当前可用基站 UUID：%1").arg(configuredStationUuids.join(QStringLiteral(", "))));
      return;
    }

    QString errorMessage;
    int activeAnchorCount = 0;
    int totalStationTaskCount = 0;
    int totalRandomTaskCount = 0;
    const QVector<AutoUwbScheduleItem> activeSchedule = buildStationPrioritySchedule(sendGroupsInParallel,
                                                                                      &errorMessage,
                                                                                      &activeAnchorCount,
                                                                                      &totalStationTaskCount,
                                                                                      &totalRandomTaskCount);
    const bool ok = !activeSchedule.isEmpty();
    const int roundCount = activeSchedule.isEmpty() ? 0 : activeSchedule.constLast().round;
    taskInfoLabel->setText(ok
      ? QStringLiteral("当前可用设备 %1 台；基站优先模式保留默认一键测距流程，仅将任务缩减为 %5 组、%6 轮；这些任务由 %2 台设备引出的基站测距 %3 次和随机补充 %4 次组成。")
          .arg(devices.size())
          .arg(activeAnchorCount)
          .arg(totalStationTaskCount)
          .arg(totalRandomTaskCount)
          .arg(activeSchedule.size())
          .arg(roundCount)
      : QStringLiteral("当前可用设备 %1 台；基站优先模式暂不可用。")
          .arg(devices.size()));
    parallelHintLabel->setText(sendGroupsInParallel
      ? QStringLiteral("已勾选：基站优先模式当前仍按筛选后的任务顺序执行，不接入固定通道并行分组。")
      : QStringLiteral("未勾选：基站优先模式下仍按默认的逐对顺序执行，只是跳过未选中的设备对。"));
    stationHintLabel->setText(ok
      ? QStringLiteral("当前可用基站 UUID：%1。勾选后只改变一键测距的任务数量，不改变默认执行流程；上方发送对象选择仍可用于单次测距和发送标志位参数。")
          .arg(configuredStationUuids.join(QStringLiteral(", ")))
      : errorMessage);
  };

  auto appendAutoUwbPlanSummary = [this, devices, sequentialSchedule, parallelSchedule, effectiveBaseStationUuids]() {
    const QStringList configuredStationUuids = effectiveBaseStationUuids();
    QSet<QString> onlineStationUuids;
    for (const QString& rawStationUuid : configuredStationUuids) {
      const QString stationUuid = normalizeUuid6(rawStationUuid);
      if (stationUuid.size() != 6) continue;
      for (const auto& device : devices) {
        if (normalizeUuid6(device.uuid6) == stationUuid) {
          onlineStationUuids.insert(stationUuid);
          break;
        }
      }
    }

    QHash<int, QSet<int>> channelDeviceIndices;
    QHash<int, int> channelPairCounts;
    for (const auto& item : parallelSchedule) {
      const int channel = static_cast<int>(item.measureChannel);
      if (channel <= 0) continue;
      channelDeviceIndices[channel].insert(item.senderIndex);
      channelDeviceIndices[channel].insert(item.targetIndex);
      channelPairCounts[channel] = channelPairCounts.value(channel, 0) + 1;
    }

    QStringList channelLines;
    QList<int> channels = channelDeviceIndices.keys();
    std::sort(channels.begin(), channels.end());
    int totalParallelPairs = 0;
    for (int channel : channels) {
      const int deviceCount = channelDeviceIndices.value(channel).size();
      const int pairCount = channelPairCounts.value(channel, 0);
      totalParallelPairs += pairCount;
      channelLines << QStringLiteral("通道%1：%2台设备，%3对测试组合")
        .arg(channel)
        .arg(deviceCount)
        .arg(pairCount);
    }

    QStringList lines;
    lines << QStringLiteral("[UWB_PLAN] 共%1台基站，%2台设备。")
      .arg(onlineStationUuids.size())
      .arg(devices.size());
    lines << QStringLiteral("[UWB_PLAN] 串行测试共%1组。")
      .arg(sequentialSchedule.size());
    lines << QStringLiteral("[UWB_PLAN] 并行测试分成了%1个通道。")
      .arg(channels.size());
    for (const QString& channelLine : channelLines) {
      lines << QStringLiteral("[UWB_PLAN] %1。" ).arg(channelLine);
    }
    lines << QStringLiteral("[UWB_PLAN] %1个通道总共有%2个结果。")
      .arg(channels.size())
      .arg(totalParallelPairs);

    if (ui_.sys_status_texts_6) {
      for (const QString& line : lines) {
        ui_.sys_status_texts_6->append(line);
      }
    } else {
      for (const QString& line : lines) {
        appendLog(line);
      }
    }
  };

  auto collectKnownStationOnlineState = [this, devices, effectiveBaseStationUuids](QStringList* configuredStationUuidsOut,
                                                                                    QStringList* onlineStationUuidsOut,
                                                                                    QStringList* offlineStationUuidsOut) {
    if (configuredStationUuidsOut) configuredStationUuidsOut->clear();
    if (onlineStationUuidsOut) onlineStationUuidsOut->clear();
    if (offlineStationUuidsOut) offlineStationUuidsOut->clear();

    const QStringList configuredStationUuids = effectiveBaseStationUuids();
    QSet<QString> onlineDeviceUuidSet;
    for (const auto& device : devices) {
      const QString uuid = normalizeUuid6(device.uuid6);
      if (uuid.size() == 6) onlineDeviceUuidSet.insert(uuid);
    }

    QStringList onlineStationUuids;
    QStringList offlineStationUuids;
    for (const QString& rawStationUuid : configuredStationUuids) {
      const QString stationUuid = normalizeUuid6(rawStationUuid);
      if (stationUuid.size() != 6) continue;
      if (onlineDeviceUuidSet.contains(stationUuid)) {
        onlineStationUuids.push_back(stationUuid);
      } else {
        offlineStationUuids.push_back(stationUuid);
      }
    }

    if (configuredStationUuidsOut) *configuredStationUuidsOut = configuredStationUuids;
    if (onlineStationUuidsOut) *onlineStationUuidsOut = onlineStationUuids;
    if (offlineStationUuidsOut) *offlineStationUuidsOut = offlineStationUuids;
  };

  auto buildKnownStationFirstFullSchedule = [this, devices](const QStringList& onlineStationUuids,
                                                            int* stationTaskCountOut,
                                                            int* otherTaskCountOut) {
    if (stationTaskCountOut) *stationTaskCountOut = 0;
    if (otherTaskCountOut) *otherTaskCountOut = 0;

    QSet<QString> stationUuidSet;
    for (const QString& rawStationUuid : onlineStationUuids) {
      const QString stationUuid = normalizeUuid6(rawStationUuid);
      if (stationUuid.size() == 6) stationUuidSet.insert(stationUuid);
    }
    if (stationUuidSet.isEmpty()) return QVector<AutoUwbScheduleItem>();

    QSet<int> stationDeviceIndices;
    for (int index = 0; index < devices.size(); ++index) {
      if (stationUuidSet.contains(normalizeUuid6(devices[index].uuid6))) {
        stationDeviceIndices.insert(index);
      }
    }
    if (stationDeviceIndices.isEmpty()) return QVector<AutoUwbScheduleItem>();

    QVector<AutoUwbScheduleItem> stationTasks;
    QVector<AutoUwbScheduleItem> otherTasks;
    for (int senderIndex = 0; senderIndex < devices.size(); ++senderIndex) {
      for (int targetIndex = senderIndex + 1; targetIndex < devices.size(); ++targetIndex) {
        AutoUwbScheduleItem item;
        item.senderIndex = senderIndex;
        item.targetIndex = targetIndex;
        if (stationDeviceIndices.contains(senderIndex) || stationDeviceIndices.contains(targetIndex)) {
          stationTasks.push_back(item);
        } else {
          otherTasks.push_back(item);
        }
      }
    }

    QVector<AutoUwbScheduleItem> schedule;
    schedule.reserve(stationTasks.size() + otherTasks.size());
    schedule += stationTasks;
    schedule += otherTasks;
    for (int index = 0; index < schedule.size(); ++index) {
      schedule[index].round = 1;
      schedule[index].group = index + 1;
      schedule[index].measureChannel = 0;
    }

    if (stationTaskCountOut) *stationTaskCountOut = stationTasks.size();
    if (otherTaskCountOut) *otherTaskCountOut = otherTasks.size();
    return schedule;
  };

  const QVector<UwbDeviceEntry> senderDevices = collectUwbDevices(true);
  for (const auto& dev : senderDevices){
    const QString uuid6 = normalizeUuid6(dev.uuid6);
    const QString label = uuid6.isEmpty()
      ? QStringLiteral("%1").arg(dev.ip)
      : QStringLiteral("%1  (%2)").arg(uuid6, dev.ip);
    senderCombo->addItem(label, dev.ip);
    senderCombo->setItemData(senderCombo->count() - 1, uuid6, Qt::UserRole + 1);
  }
  for (const auto& dev : devices){
    const QString label = QStringLiteral("%1  (%2)").arg(dev.uuid6, dev.ip);
    targetCombo->addItem(label, dev.uuid6);
    targetCombo->setItemData(targetCombo->count() - 1, dev.ip, Qt::UserRole + 1);
  }
  if (senderCombo->count() > 0 && targetCombo->count() == 1) {
    targetEdit->setText(normalizeUuid6(senderCombo->currentData(Qt::UserRole + 1).toString()));
  }

  updateAutoUwbTaskDescription();

  form->addRow(QStringLiteral("发送对象:"), senderCombo);
  form->addRow(QStringLiteral("测距对象下拉:"), targetCombo);
  form->addRow(QStringLiteral("测距对象手填:"), targetEdit);
  form->addRow(QStringLiteral("UWB命令码(0-5) / BROD参数(7-10):"), flagSpin);
  form->addRow(QStringLiteral("一键策略:"), stationPriorityCheck);
  form->addRow(QStringLiteral("发送方式:"), parallelGroupsCheck);
  form->addRow(QStringLiteral("流程开关:"), skipResetBeforeCheck);
  form->addRow(QStringLiteral(""), skipResetAfterCheck);
  form->addRow(QStringLiteral("测距信道:"), remainParaEdit);
  root->addLayout(form);
  root->addWidget(parallelHintLabel);
  root->addWidget(stationHintLabel);
  root->addWidget(statusLabel);

  QObject::connect(parallelGroupsCheck, &QCheckBox::toggled, dlg, [updateAutoUwbTaskDescription](bool) {
    updateAutoUwbTaskDescription();
  });
  QObject::connect(stationPriorityCheck, &QCheckBox::toggled, dlg, [updateAutoUwbTaskDescription](bool) {
    updateAutoUwbTaskDescription();
  });
  QObject::connect(senderCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), dlg, [updateAutoUwbTaskDescription](int) {
    updateAutoUwbTaskDescription();
  });

  auto* measureButtonRow = new QHBoxLayout();
  measureButtonRow->addStretch();
  auto* singleSendBtn = new QPushButton(QStringLiteral("发送单次测距"), content);
  auto* sendFlagBtn = new QPushButton(QStringLiteral("发送标志位参数"), content);
  auto* autoSendBtn = new QPushButton(QStringLiteral("一键发送测距"), content);
  auto* endMeasureBtn = new QPushButton(QStringLiteral("发送测距结束"), content);
  auto* resetAllBtn = new QPushButton(QStringLiteral("一键 reset"), content);
  measureButtonRow->addWidget(singleSendBtn);
  measureButtonRow->addWidget(sendFlagBtn);
  measureButtonRow->addWidget(autoSendBtn);
  measureButtonRow->addWidget(endMeasureBtn);
  measureButtonRow->addWidget(resetAllBtn);
  root->addLayout(measureButtonRow);

  auto* directControlLabel = new QLabel(QStringLiteral("下方按钮直接发送 UWB 0-5；6 UWB广播会先选择授时主机，再自动给其它设备发送授时从机。BROD 7-10 为 Wi-Fi/TCP 广播控制，点击后发送给所有在线设备。"), content);
  directControlLabel->setWordWrap(true);
  root->addWidget(directControlLabel);

  auto* buttonGrid = new QGridLayout();
  const struct {
    quint16 code;
    const char* text;
  } commandButtons[] = {
    {0, "0 关闭UWB"},
    {1, "1 reset->idle"},
    {2, "2 授时主机"},
    {3, "3 授时从机"},
    {4, "4 测距发起端"},
    {5, "5 测距接收端"},
    {7, "BROD 7 开启Wi-Fi"},
    {8, "BROD 8 关闭Wi-Fi"},
    {9, "BROD 9 重启TCP"},
    {10, "BROD 10 关闭TCP"},
  };
  int buttonIndex = 0;
  for (const auto& item : commandButtons) {
    auto* cmdBtn = new QPushButton(QString::fromUtf8(item.text), content);
    cmdBtn->setToolTip(describeUwbCommand(item.code));
    buttonGrid->addWidget(cmdBtn, buttonIndex / 3, buttonIndex % 3);
    QObject::connect(cmdBtn, &QPushButton::clicked, dlg, [this, dlg, senderCombo, targetCombo, targetEdit, statusLabel, item, onlineIps, parseMeasureChannel]() {
      if (item.code >= 7 && item.code <= 10) {
        const auto reply = QMessageBox::question(
          dlg,
          QStringLiteral("发送 BROD 广播"),
          QStringLiteral("是否发送 AT+BROD %1 给所有在线设备？").arg(item.code),
          QMessageBox::Yes | QMessageBox::No,
          QMessageBox::No);
        if (reply != QMessageBox::Yes) return;
        const QString requestId = QStringLiteral("ui-uwb-brod-%1").arg(item.code);
        const bool ok = sendStructuredSensorAtCommandRequest(
          QStringLiteral("AT+BROD"), QString::number(item.code), QStringList(), true, requestId);
        const QString message = ok
          ? QStringLiteral("已发送 AT+BROD %1 给所有在线设备。%2").arg(item.code).arg(describeUwbCommand(item.code))
          : QStringLiteral("AT+BROD %1 发送失败，请检查 backend 连接。").arg(item.code);
        statusLabel->setText(message);
        appendUwbLog(QStringLiteral("[BROD] %1").arg(message), true);
        return;
      }
      const QString senderIp = senderCombo->currentData().toString();
      const QString senderUuid = normalizeUuid6(senderCombo->currentData(Qt::UserRole + 1).toString());
      QString targetUuid = normalizeUuid6(targetEdit->text());
      if (targetUuid.isEmpty()) targetUuid = normalizeUuid6(targetCombo->currentData().toString());
      if (targetUuid.isEmpty() && item.code <= 1) targetUuid = senderUuid;

      quint8 measureChannel = 0;
      QString channelError;
      if (!parseMeasureChannel(&measureChannel, &channelError)) {
        statusLabel->setText(channelError);
        appendUwbLog(channelError);
        return;
      }

      const bool supportsBroadcastConfirm = (item.code == 0 || item.code == 1 || item.code == 3);
      if (supportsBroadcastConfirm) {
        const auto reply = QMessageBox::question(
          dlg,
          QStringLiteral("发送方式确认"),
          QStringLiteral("是否将 %1 群发给所有在线设备？").arg(describeUwbCommand(item.code)),
          QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel,
          QMessageBox::No);
        if (reply == QMessageBox::Cancel) return;
        if (reply == QMessageBox::Yes) {
          int sentCount = 0;
          for (const QString& ip : onlineIps) {
            if (ip.isEmpty()) continue;
            if (item.code == 3 && !uwbTimeSyncMasterIp_.isEmpty() && ip == uwbTimeSyncMasterIp_) {
              appendUwbLog(QStringLiteral("[UWB] 群发授时从机时已自动跳过当前授时主机：%1")
                .arg(uwbTimeSyncMasterUuid_.isEmpty() ? ip_uuid_suffix_.value(ip, ip) : QStringLiteral("%1(%2)").arg(uwbTimeSyncMasterUuid_, ip)));
              continue;
            }
            const QString currentUuid = normalizeUuid6(ip_uuid_suffix_.value(ip));

            QString sendError;
            QString effectiveTargetUuid = targetUuid;
            if (effectiveTargetUuid.isEmpty() && item.code <= 1) effectiveTargetUuid = currentUuid;
            if (!sendUwbCommand(ip, effectiveTargetUuid, item.code, measureChannel, &sendError)) {
              appendUwbLog(QStringLiteral("[UWB] 群发跳过 %1：%2").arg(ip_uuid_suffix_.value(ip, ip), sendError));
              continue;
            }
            ++sentCount;
          }

          const QString targetDisplay = targetUuid.isEmpty() ? QStringLiteral("N/A") : targetUuid;
          QString extraInfo;
          if (item.code == 3 && !uwbTimeSyncMasterIp_.isEmpty()) {
            extraInfo = QStringLiteral("，已排除授时主机=%1")
              .arg(uwbTimeSyncMasterUuid_.isEmpty()
                ? ip_uuid_suffix_.value(uwbTimeSyncMasterIp_, uwbTimeSyncMasterIp_)
                : QStringLiteral("%1(%2)").arg(uwbTimeSyncMasterUuid_, uwbTimeSyncMasterIp_));
          }
          statusLabel->setText(QStringLiteral("已群发 %1，成功下发 %2 台，目标=%3, channel=%4%5")
            .arg(describeUwbCommand(item.code))
            .arg(sentCount)
            .arg(targetDisplay)
            .arg(QString::number(measureChannel))
            .arg(extraInfo));
          return;
        }
      }

      QString errorMessage;
      if (!sendUwbCommand(senderIp, targetUuid, item.code, measureChannel, &errorMessage)) {
        statusLabel->setText(errorMessage);
        return;
      }

      const QString senderDisplay = normalizeUuid6(senderUuid).isEmpty()
        ? senderIp
        : QStringLiteral("%1(%2)").arg(senderUuid, senderIp);
      const QString targetDisplay = (targetUuid.isEmpty() || item.code == 5) ? QStringLiteral("0x0000") : targetUuid;
      if (item.code == 2) {
        uwbTimeSyncMasterIp_ = senderIp;
        uwbTimeSyncMasterUuid_ = senderUuid;
      }
      statusLabel->setText(QStringLiteral("已发送 %1 -> 发送对象=%2, 目标=%3, channel=%4")
        .arg(describeUwbCommand(item.code))
        .arg(senderDisplay)
        .arg(targetDisplay)
        .arg(QString::number(measureChannel)));
      if (item.code == 2) {
        appendUwbLog(QStringLiteral("[UWB] 已记录授时主机：%1")
          .arg(senderDisplay));
      }
    });
    ++buttonIndex;
  }

  auto* uwbBroadcastBtn = new QPushButton(QStringLiteral("6 UWB广播"), content);
  uwbBroadcastBtn->setToolTip(QStringLiteral("选择一台设备作为授时主机：先单发 2 授时主机，100ms 后对其它在线设备发送 3 授时从机"));
  buttonGrid->addWidget(uwbBroadcastBtn, buttonIndex / 3, buttonIndex % 3);
  QObject::connect(uwbBroadcastBtn, &QPushButton::clicked, dlg, [this, dlg, statusLabel, onlineIps]() {
    QVector<UwbDeviceEntry> selectableDevices = collectUwbDevices(true);
    if (selectableDevices.isEmpty()) {
      showSafeWarning(dlg, QStringLiteral("无在线设备"), QStringLiteral("当前没有可选择的 UWB 设备，请先刷新设备列表并确认设备在线。"));
      return;
    }
    if (selectableDevices.size() < 2) {
      showSafeWarning(dlg, QStringLiteral("设备数量不足"), QStringLiteral("UWB广播至少需要 2 台在线设备：1 台授时主机，其余设备作为授时从机。"));
      return;
    }

    QDialog picker(dlg);
    picker.setWindowTitle(QStringLiteral("选择授时主机"));
    picker.setModal(true);
    picker.resize(420, 180);
    auto* pickerLayout = new QVBoxLayout(&picker);
    auto* tipLabel = new QLabel(QStringLiteral("请选择 1 台设备作为授时主机。确认后会自动发送：2 授时主机 -> 延时100ms -> 其它设备 3 授时从机。"), &picker);
    tipLabel->setWordWrap(true);
    auto* masterCombo = new QComboBox(&picker);
    for (const auto& dev : selectableDevices) {
      const QString uuid6 = normalizeUuid6(dev.uuid6);
      const QString label = uuid6.isEmpty()
        ? dev.ip
        : QStringLiteral("%1  (%2)").arg(uuid6, dev.ip);
      masterCombo->addItem(label, dev.ip);
      masterCombo->setItemData(masterCombo->count() - 1, uuid6, Qt::UserRole + 1);
    }
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &picker);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("开始发送"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    pickerLayout->addWidget(tipLabel);
    pickerLayout->addWidget(masterCombo);
    pickerLayout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &picker, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &picker, &QDialog::reject);
    if (picker.exec() != QDialog::Accepted) return;

    const QString masterIp = masterCombo->currentData().toString();
    const QString masterUuid = normalizeUuid6(masterCombo->currentData(Qt::UserRole + 1).toString());
    if (masterIp.isEmpty()) {
      showSafeWarning(dlg, QStringLiteral("未选择设备"), QStringLiteral("请选择一台在线设备作为授时主机。"));
      return;
    }

    if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+DATA"),
                                              QStringLiteral("0"),
                                              QStringList(),
                                              true,
                                              QStringLiteral("ui-uwb-broadcast-stop-sampling"))) {
      const QString errorText = QStringLiteral("6 UWB广播失败：停止采样指令群发失败，请确认 backend 已连接。");
      statusLabel->setText(errorText);
      showSafeWarning(dlg, QStringLiteral("发送失败"), errorText);
      appendUwbLog(QStringLiteral("[UWB] %1").arg(errorText));
      return;
    }
    statusLabel->setText(QStringLiteral("已向所有在线设备群发停止采样，100ms 后发送 2 授时主机。"));
    appendUwbLog(QStringLiteral("[UWB] 6 UWB广播：已先群发 AT+DATA 0 停止采样"));
    QEventLoop stopDelayLoop;
    QTimer::singleShot(300, &stopDelayLoop, &QEventLoop::quit);
    stopDelayLoop.exec();

    QString errorMessage;
    if (!sendUwbCommandWithRequestId(masterIp,
                                     QString(),
                                     2,
                                     0,
                                     QStringLiteral("ui-uwb-broadcast-master"),
                                     &errorMessage)) {
      statusLabel->setText(errorMessage);
      showSafeWarning(dlg, QStringLiteral("发送失败"), QStringLiteral("授时主机指令发送失败：%1").arg(errorMessage));
      return;
    }

    uwbTimeSyncMasterIp_ = masterIp;
    uwbTimeSyncMasterUuid_ = masterUuid;
    const QString masterDisplay = masterUuid.isEmpty()
      ? ip_uuid_suffix_.value(masterIp, masterIp)
      : QStringLiteral("%1(%2)").arg(masterUuid, masterIp);
    statusLabel->setText(QStringLiteral("已发送 2 授时主机 -> %1；100ms 后发送 3 授时从机。").arg(masterDisplay));
    appendUwbLog(QStringLiteral("[UWB] 6 UWB广播：授时主机=%1，已发送 2 授时主机").arg(masterDisplay));

    const QPointer<QLabel> statusGuard(statusLabel);
    const QPointer<QDialog> dialogGuard(dlg);
    QTimer::singleShot(500, this, [this, statusGuard, dialogGuard, onlineIps, masterIp, masterDisplay]() {
      if (false) {
      const QStringList masterTargets{masterIp};
      if (!sendStructuredSensorAtCommandRequest(QStringLiteral("AT+BROD"),
                                                QStringLiteral("1"),
                                                masterTargets,
                                                false,
                                                QStringLiteral("ui-uwb-broadcast-time"))) {
        const QString errorText = QStringLiteral("6 UWB广播失败：主机=%1；AT+BROD 1 广播时间发送失败。").arg(masterDisplay);
        if (statusGuard) statusGuard->setText(errorText);
        appendUwbLog(QStringLiteral("[UWB] %1").arg(errorText));
        return;
      }
      if (statusGuard) {
        statusGuard->setText(QStringLiteral("已发送 AT+BROD 1 广播时间 -> %1；100ms 后发送 3 授时从机。").arg(masterDisplay));
      }
      appendUwbLog(QStringLiteral("[UWB] 6 UWB广播：已向主机 %1 单发 AT+BROD 1 广播时间").arg(masterDisplay));

      }

      QEventLoop delayLoop;
      QTimer::singleShot(500, &delayLoop, &QEventLoop::quit);
      delayLoop.exec();

      int sentCount = 0;
      int skippedCount = 0;
      for (const QString& ip : onlineIps) {
        const QString normalizedIp = ip.trimmed();
        if (normalizedIp.isEmpty()) continue;
        if (normalizedIp == masterIp) {
          ++skippedCount;
          continue;
        }

        QString oneError;
        if (!sendUwbCommandWithRequestId(normalizedIp,
                                         QString(),
                                         3,
                                         0,
                                         QStringLiteral("ui-uwb-broadcast-slave-") + normalizedIp,
                                         &oneError)) {
          appendUwbLog(QStringLiteral("[UWB] 6 UWB广播：授时从机发送失败 %1，%2")
            .arg(ip_uuid_suffix_.value(normalizedIp, normalizedIp), oneError));
          continue;
        }
        ++sentCount;
      }

      if (statusGuard) {
        statusGuard->setText(QStringLiteral("已发送 3 授时从机 %1 台；500ms 后给主机发送 AT+BROD 1 广播时间。").arg(sentCount));
      }
      appendUwbLog(QStringLiteral("[UWB] 6 UWB广播：已发送 3 授时从机，成功=%1，跳过主机=%2").arg(sentCount).arg(skippedCount));

      QEventLoop slaveSettleLoop;
      QTimer::singleShot(500, &slaveSettleLoop, &QEventLoop::quit);
      slaveSettleLoop.exec();

      const QStringList masterTargets{masterIp};
      bool firstTimeOk = sendStructuredSensorAtCommandRequest(QStringLiteral("AT+BROD"),
                                                              QStringLiteral("1"),
                                                              masterTargets,
                                                              false,
                                                              QStringLiteral("ui-uwb-broadcast-time"));
      if (firstTimeOk) {
        appendUwbLog(QStringLiteral("[UWB] 6 UWB广播：已向主机 %1 第一次单发 AT+BROD 1 广播时间").arg(masterDisplay));
      } else {
        appendUwbLog(QStringLiteral("[UWB] 6 UWB广播：第一次 AT+BROD 1 广播时间发送失败，主机=%1").arg(masterDisplay));
      }

      QEventLoop fallbackLoop;
      QTimer::singleShot(1000, &fallbackLoop, &QEventLoop::quit);
      fallbackLoop.exec();

      const bool fallbackOk = sendStructuredSensorAtCommandRequest(QStringLiteral("AT+BROD"),
                                                                   QStringLiteral("1"),
                                                                   masterTargets,
                                                                   false,
                                                                   QStringLiteral("ui-uwb-broadcast-time-fallback"));
      if (fallbackOk) {
        appendUwbLog(QStringLiteral("[UWB] 6 UWB广播：兜底再次向主机 %1 单发 AT+BROD 1 广播时间").arg(masterDisplay));
      } else {
        appendUwbLog(QStringLiteral("[UWB] 6 UWB广播：兜底 AT+BROD 1 广播时间发送失败，主机=%1").arg(masterDisplay));
      }

      const QString doneText = QStringLiteral("6 UWB广播完成：主机=%1；从机成功发送 %2 台；跳过主机 %3 台。")
        .arg(masterDisplay)
        .arg(sentCount)
        .arg(skippedCount);
      if (statusGuard) statusGuard->setText(doneText);
      appendUwbLog(QStringLiteral("[UWB] %1").arg(doneText));
      if (dialogGuard) {
        showSafeInformation(dialogGuard, QStringLiteral("UWB广播时间完成"), QStringLiteral("UWB广播时间流程已完成。"));
      }
    });
  });
  ++buttonIndex;

  auto* buttonRow = new QHBoxLayout();
  buttonRow->addStretch();
  auto* closeBtn = new QPushButton(QStringLiteral("关闭"), content);
  buttonRow->addWidget(closeBtn);
  root->addLayout(buttonGrid);
  root->addLayout(buttonRow);

  QObject::connect(closeBtn, &QPushButton::clicked, dlg, &QDialog::close);

  QObject::connect(singleSendBtn, &QPushButton::clicked, dlg, [this, dlg, senderCombo, targetCombo, targetEdit, skipResetBeforeCheck, skipResetAfterCheck, parseMeasureChannel]() {
    const QString senderIp = senderCombo->currentData().toString();
    const QString senderUuid = normalizeUuid6(senderCombo->currentData(Qt::UserRole + 1).toString());
    QString targetUuid = normalizeUuid6(targetEdit->text());
    QString targetIp = findCurrentUwbIpByUuid(targetUuid);
    if (targetUuid.isEmpty()) {
      targetUuid = normalizeUuid6(targetCombo->currentData().toString());
      targetIp = targetCombo->currentData(Qt::UserRole + 1).toString();
    }
    if (senderUuid.isEmpty() || targetUuid.isEmpty()) {
      showSafeWarning(dlg, QStringLiteral("参数缺失"), QStringLiteral("请先选择有效的发送对象和测距对象。"));
      return;
    }
    if (targetIp.isEmpty()) {
      showSafeWarning(dlg, QStringLiteral("参数缺失"), QStringLiteral("目标 UUID 当前没有匹配的在线设备。"));
      return;
    }
    if (senderIp == targetIp) {
      showSafeWarning(dlg, QStringLiteral("参数错误"), QStringLiteral("发送对象和测距对象不能是同一台设备。"));
      return;
    }

    quint32 senderAddr = 0;
    const bool okAddr = parseUuidAddr24(senderUuid, &senderAddr);
    if (!okAddr) {
      showSafeWarning(dlg, QStringLiteral("参数错误"), QStringLiteral("发送对象 UUID 地址解析失败。"));
      return;
    }

    auto waitMs = [](int delayMs) {
      if (delayMs <= 0) return;
      QEventLoop delayLoop;
      QTimer::singleShot(delayMs, &delayLoop, &QEventLoop::quit);
      delayLoop.exec();
    };

    auto sendPairReset = [this, &waitMs](const QString& phase,
                                         const UwbDeviceEntry& first,
                                         const UwbDeviceEntry& second,
                                         QString* errorMessage) {
      appendUwbLog(QStringLiteral("[UWB] %1执行双端 reset：%2、%3")
        .arg(phase)
        .arg(first.uuid6)
        .arg(second.uuid6));

      QString sendError;
      if (!sendUwbCommand(first.ip, first.uuid6, 1, &sendError)) {
        if (errorMessage) *errorMessage = QStringLiteral("%1 reset %2 失败：%3").arg(phase, first.uuid6, sendError);
        return false;
      }
      waitMs(50);
      if (!sendUwbCommand(second.ip, second.uuid6, 1, &sendError)) {
        if (errorMessage) *errorMessage = QStringLiteral("%1 reset %2 失败：%3").arg(phase, second.uuid6, sendError);
        return false;
      }
      waitMs(50);
      return true;
    };

    const UwbDeviceEntry senderDevice{senderIp, senderUuid};
    const UwbDeviceEntry targetDevice{targetIp, targetUuid};
    QString errorMessage;
    quint8 measureChannel = 0;
    QString channelError;
    if (!parseMeasureChannel(&measureChannel, &channelError)) {
      showSafeWarning(dlg, QStringLiteral("参数错误"), channelError);
      return;
    }
    beginSingleUwbMeasureWait(senderIp, senderUuid, targetIp, targetUuid);
    clearCachedUwbResult(targetIp, senderAddr);

    appendUwbLog(QStringLiteral("[UWB] 单次测距角色 -> 主机=%1 | 从机=%2 | channel=%3")
      .arg(senderDevice.uuid6, targetDevice.uuid6, QString::number(measureChannel)));
    appendUwbLog(QStringLiteral("[UWB] 当前版本已取消测距前双端 reset：主机=%1 | 从机=%2")
      .arg(senderDevice.uuid6, targetDevice.uuid6));

    const qint64 totalStartMs = QDateTime::currentMSecsSinceEpoch();
    const QString requestToken = QString::number(totalStartMs);
    qint64 resultBackendMs = 0;
    qint64 resultUiMs = 0;
    constexpr int kSingleMeasureHostSendDelayMs = 20;

    const QString responderRequestId = QStringLiteral("ui-single-uwb-responder-") + requestToken;
    appendUwbLog(QStringLiteral("[UWB] 下发接收端命令 -> 从机=%1 | 主机=%2 | channel=%3")
      .arg(targetDevice.uuid6, senderDevice.uuid6, QString::number(measureChannel)));
    if (!sendUwbCommandWithRequestId(targetIp, QString(), 5, measureChannel, responderRequestId, &errorMessage)) {
      clearSingleUwbMeasureWait();
      showSafeWarning(dlg, QStringLiteral("发送失败"), QStringLiteral("配置测距接收端失败：%1").arg(errorMessage));
      return;
    }
    appendUwbLog(QStringLiteral("[UWB] 从机命令已发送，继续下发主机命令。"));
    waitMs(kSingleMeasureHostSendDelayMs);

    const QString initiatorRequestId = QStringLiteral("ui-single-uwb-initiator-") + requestToken;
    appendUwbLog(QStringLiteral("[UWB] 下发发起端命令 -> 主机=%1 | 从机=%2 | channel=%3")
      .arg(senderDevice.uuid6, targetDevice.uuid6, QString::number(measureChannel)));
    if (!sendUwbCommandWithRequestId(senderIp, targetUuid, 4, measureChannel, initiatorRequestId, &errorMessage)) {
      clearSingleUwbMeasureWait();
      showSafeWarning(dlg, QStringLiteral("发送失败"), QStringLiteral("配置测距发起端失败：%1").arg(errorMessage));
      return;
    }

    double distance = -100.0;
    QString reason;
    const bool gotResult = waitForUwbResult(targetIp, senderAddr, 5000, &distance, &reason, &resultBackendMs, &resultUiMs);

    QString cleanupError;
    const bool cleanupOk = true;
    appendUwbLog(QStringLiteral("[UWB] 当前版本已取消测距后双端 reset：%1、%2").arg(senderDevice.uuid6, targetDevice.uuid6));

    if (!gotResult) {
      sendUwbMeasureDoneNotification(false,
        2,
        0,
        QStringLiteral("ui-single-uwb-measure-done-failed"),
        QStringLiteral("UWB"),
        QStringLiteral("单次测距结束"));
      const QString message = cleanupOk || cleanupError.isEmpty()
        ? reason
        : QStringLiteral("%1\n收尾 reset 失败：%2").arg(reason, cleanupError);
      showSafeWarning(dlg, QStringLiteral("测距失败"), message);
      return;
    }

    sendUwbMeasureDoneNotification(true,
      2,
      1,
      QStringLiteral("ui-single-uwb-measure-done-success"),
      QStringLiteral("UWB"),
      QStringLiteral("单次测距完成"));

    QString resultMessage = QStringLiteral("distance=%1")
      .arg(QString::number(distance, 'f', 6));
    if (!cleanupOk && !cleanupError.isEmpty()) {
      resultMessage += QStringLiteral("\n收尾 reset 失败：%1").arg(cleanupError);
    }
    showSafeInformation(dlg, QStringLiteral("测距完成"), resultMessage);
  });

  QObject::connect(sendFlagBtn, &QPushButton::clicked, dlg, [this, dlg, senderCombo, targetCombo, targetEdit, flagSpin, parseMeasureChannel]() {
    const QString senderIp = senderCombo->currentData().toString();
    const QString senderUuid = normalizeUuid6(senderCombo->currentData(Qt::UserRole + 1).toString());
    QString targetUuid = normalizeUuid6(targetEdit->text());
    if (targetUuid.isEmpty()) targetUuid = normalizeUuid6(targetCombo->currentData().toString());
    const quint16 flag = static_cast<quint16>(flagSpin->value());
    if (flag >= 7 && flag <= 10) {
      const QString requestId = QStringLiteral("ui-uwb-brod-%1").arg(flag);
      const bool ok = sendStructuredSensorAtCommandRequest(
        QStringLiteral("AT+BROD"), QString::number(flag), QStringList(), true, requestId);
      if (ok) {
        showSafeInformation(dlg, QStringLiteral("发送完成"),
          QStringLiteral("已发送 AT+BROD %1 给所有在线设备。%2")
            .arg(flag).arg(describeUwbCommand(flag)));
        appendUwbLog(QStringLiteral("[BROD] 已发送 AT+BROD %1 给所有在线设备").arg(flag), true);
      } else {
        showSafeWarning(dlg, QStringLiteral("发送失败"),
          QStringLiteral("AT+BROD %1 发送失败，请检查 backend 连接。").arg(flag));
      }
      return;
    }
    quint8 measureChannel = 0;
    QString channelError;
    if (senderIp.isEmpty() || senderUuid.isEmpty()) {
      showSafeWarning(dlg, QStringLiteral("参数缺失"), QStringLiteral("请先选择有效的发送对象。"));
      return;
    }
    if (targetUuid.isEmpty() && flag <= 1) targetUuid = senderUuid;
    if (targetUuid.isEmpty() && flag == 4) {
      showSafeWarning(dlg, QStringLiteral("参数缺失"), QStringLiteral("当前命令需要目标 UUID。"));
      return;
    }
    if (!parseMeasureChannel(&measureChannel, &channelError)) {
      showSafeWarning(dlg, QStringLiteral("参数错误"), channelError);
      return;
    }

    QString errorMessage;
    if (!sendUwbCommand(senderIp, targetUuid, flag, measureChannel, &errorMessage)) {
      showSafeWarning(dlg, QStringLiteral("发送失败"), errorMessage);
      return;
    }

    showSafeInformation(dlg,
      QStringLiteral("发送完成"),
      QStringLiteral("已向 %1 发送命令：target=%2, command=%3, channel=%4")
        .arg(senderUuid)
        .arg((targetUuid.isEmpty() || flag == 5) ? QStringLiteral("0x0000") : targetUuid)
        .arg(describeUwbCommand(flag))
        .arg(QString::number(measureChannel)));
  });

      QObject::connect(autoSendBtn, &QPushButton::clicked, dlg, [this, dlg, devices, flagSpin, stationPriorityCheck, parallelGroupsCheck, skipResetBeforeCheck, skipResetAfterCheck, buildStationPrioritySchedule, parseMeasureChannel, appendAutoUwbPlanSummary, collectKnownStationOnlineState, buildKnownStationFirstFullSchedule]() {
    if (devices.size() < 2) {
      showSafeWarning(dlg, QStringLiteral("设备数量不符"), QStringLiteral("一键发送测距至少需要 2 台已获取 UUID 的在线设备。"));
      return;
    }
    const quint16 flag = static_cast<quint16>(flagSpin->value());
    if (flag >= 7 && flag <= 10) {
      showSafeWarning(dlg, QStringLiteral("命令类型不适用"), QStringLiteral("BROD 7-10 请使用上方对应的广播控制按钮或“发送标志位参数”。"));
      return;
    }
    quint8 measureChannel = 0;
    QString channelError;
    const bool stationPriorityMode = stationPriorityCheck && stationPriorityCheck->isChecked();
    const bool sendGroupsInParallel = parallelGroupsCheck && parallelGroupsCheck->isChecked();
    const bool skipResetBefore = true;
    const bool skipResetAfter = true;
    if (!parseMeasureChannel(&measureChannel, &channelError)) {
      showSafeWarning(dlg, QStringLiteral("参数错误"), channelError);
      return;
    }

    if (!stationPriorityMode) {
      QStringList configuredStationUuids;
      QStringList onlineStationUuids;
      QStringList offlineStationUuids;
      collectKnownStationOnlineState(&configuredStationUuids, &onlineStationUuids, &offlineStationUuids);
      if (!configuredStationUuids.isEmpty()) {
        const auto reply = QMessageBox::question(
          dlg,
          QStringLiteral("使用已知基站"),
          QStringLiteral("检测到已记录的基站 UUID：%1。\n是否使用这些已知基站信息，让涉及在线基站的设备对先测完？\n选择“否”则完全按之前的一键测距流程执行。")
            .arg(configuredStationUuids.join(QStringLiteral(", "))),
          QMessageBox::Yes | QMessageBox::No,
          QMessageBox::No);
        if (reply == QMessageBox::Yes) {
          if (onlineStationUuids.isEmpty()) {
            if (!offlineStationUuids.isEmpty()) {
              showSafeInformation(dlg,
                QStringLiteral("已知基站均不在线"),
                QStringLiteral("以下已知基站当前都不在线：%1。将按之前的一键测距流程执行。").arg(offlineStationUuids.join(QStringLiteral(", "))));
            }
          } else {
            int stationTaskCount = 0;
            int otherTaskCount = 0;
            const QVector<AutoUwbScheduleItem> customSchedule = buildKnownStationFirstFullSchedule(onlineStationUuids,
                                                                                                    &stationTaskCount,
                                                                                                    &otherTaskCount);
            if (!customSchedule.isEmpty()) {
              QStringList noteLines;
              noteLines << QStringLiteral("已使用已知基站信息：优先执行 %1 台在线基站相关任务 %2 组，其后执行其他任务 %3 组。")
                             .arg(onlineStationUuids.size())
                             .arg(stationTaskCount)
                             .arg(otherTaskCount);
              if (!offlineStationUuids.isEmpty()) {
                noteLines << QStringLiteral("以下已知基站当前不在线，已自动跳过：%1").arg(offlineStationUuids.join(QStringLiteral(", ")));
              }
              if (sendGroupsInParallel) {
                noteLines << QStringLiteral("本次为了让基站相关任务优先完成，将按顺序逐对执行，不使用固定通道分组并发。");
              }

              appendAutoUwbPlanSummary();
              if (ui_.sys_status_texts_6) {
                for (const QString& line : noteLines) {
                  ui_.sys_status_texts_6->append(QStringLiteral("[UWB] %1").arg(line));
                }
              }

              const QString description = QStringLiteral("已知基站优先：先执行 %1 台在线基站相关任务 %2 组，再执行其他任务 %3 组")
                .arg(onlineStationUuids.size())
                .arg(stationTaskCount)
                .arg(otherTaskCount);
              dlg->close();
              QTimer::singleShot(0, this, [this, devices, flag, skipResetBefore, skipResetAfter, customSchedule, description, measureChannel]() {
                runAutoUwbRanging(devices, flag, false, skipResetBefore, skipResetAfter, customSchedule, description, measureChannel);
              });
              return;
            }
          }
        }
      }
    }

    if (stationPriorityMode) {
      if (sendGroupsInParallel) {
        showSafeInformation(dlg,
          QStringLiteral("提示"),
          QStringLiteral("基站优先模式当前不使用新的固定通道并行调度，将按筛选后的任务顺序逐对执行。"));
      }
      QString errorMessage;
      int activeAnchorCount = 0;
      int totalStationTaskCount = 0;
      int totalRandomTaskCount = 0;
      const QVector<AutoUwbScheduleItem> customSchedule = buildStationPrioritySchedule(false,
                                                                                        &errorMessage,
                                                                                        &activeAnchorCount,
                                                                                        &totalStationTaskCount,
                                                                                        &totalRandomTaskCount);
      if (customSchedule.isEmpty()) {
        showSafeWarning(dlg, QStringLiteral("基站优先模式不可用"), errorMessage);
        return;
      }

      const QString description = QStringLiteral("基站优先：沿用默认一键测距流程，筛选后保留 %1 台设备引出的基站任务 %2 组和随机任务 %3 组")
        .arg(activeAnchorCount)
        .arg(totalStationTaskCount)
        .arg(totalRandomTaskCount);
      appendAutoUwbPlanSummary();
      dlg->close();
      QTimer::singleShot(0, this, [this, devices, flag, skipResetBefore, skipResetAfter, customSchedule, description, measureChannel]() {
        runAutoUwbRanging(devices, flag, false, skipResetBefore, skipResetAfter, customSchedule, description, measureChannel);
      });
      return;
    }

    appendAutoUwbPlanSummary();
    dlg->close();
    QTimer::singleShot(0, this, [this, devices, flag, sendGroupsInParallel, skipResetBefore, skipResetAfter, measureChannel]() {
      runAutoUwbRanging(devices, flag, sendGroupsInParallel, skipResetBefore, skipResetAfter, {}, QString(), measureChannel);
    });
  });

  QObject::connect(endMeasureBtn, &QPushButton::clicked, dlg, [this, statusLabel]() {
    const QByteArray endPacket = buildUwbHostAtPacket("END0", 0);
    sendUwbHostControlPacket(endPacket,
      QStringLiteral("ui-uwb-measure-end"),
      QStringLiteral("测距结束指令 END0"));
    const QString message = QStringLiteral("已发送测距结束通知 END0；旧版外部上位机兼容指令已在后台尝试发送。HEX=%1").arg(bytesToUpperHex(endPacket));
    statusLabel->setText(message);
    if (ui_.sys_status_texts_6) {
      ui_.sys_status_texts_6->append(QStringLiteral("[UWB] %1").arg(message));
    }
  });

  QObject::connect(resetAllBtn, &QPushButton::clicked, dlg, [this, dlg, devices]() {
    if (devices.isEmpty()) {
      showSafeWarning(dlg, QStringLiteral("设备数量不符"), QStringLiteral("当前没有可用设备可执行 reset。"));
      return;
    }

    QStringList failedDevices;
    for (const auto& device : devices) {
      QString errorMessage;
      if (!sendUwbCommand(device.ip, device.uuid6, 1, &errorMessage)) {
        failedDevices.push_back(QStringLiteral("%1(%2)").arg(device.uuid6, device.ip));
      }
    }

    if (failedDevices.isEmpty()) {
      showSafeInformation(dlg, QStringLiteral("reset 完成"),
        QStringLiteral("已向 %1 台设备发送 reset 指令。").arg(devices.size()));
      return;
    }

    showSafeWarning(dlg, QStringLiteral("部分发送失败"),
      QStringLiteral("以下设备发送 reset 失败：\n%1").arg(failedDevices.join(QStringLiteral("\n"))));
  });

  dlg->adjustSize();
  if (QScreen* screen = dlg->screen() ? dlg->screen() : QApplication::primaryScreen()) {
    const QRect available = screen->availableGeometry();
    const int maxWidth = std::max(dlg->minimumWidth(), available.width() - 32);
    const int maxHeight = std::max(dlg->minimumHeight(), available.height() - 32);
    dlg->setMaximumSize(maxWidth, maxHeight);
    const QSize desired = dlg->sizeHint().expandedTo(dlg->minimumSize());
    dlg->resize(desired.boundedTo(QSize(maxWidth, maxHeight)));
    const int targetX = std::clamp(available.center().x() - dlg->width() / 2,
                                   available.left(),
                                   available.right() - dlg->width() + 1);
    const int targetY = std::clamp(available.center().y() - dlg->height() / 2,
                                   available.top(),
                                   available.bottom() - dlg->height() + 1);
    dlg->move(targetX, targetY);
  }
  dlg->show();
  dlg->raise();
  dlg->activateWindow();
}
