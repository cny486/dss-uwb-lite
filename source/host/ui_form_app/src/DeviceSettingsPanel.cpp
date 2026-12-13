#include "DeviceSettingsPanel.h"
#include "battery_runtime_estimator.h"

#include <QHeaderView>
#include <QLabel>
#include <QJsonDocument>
#include <QProgressBar>
#include <QPushButton>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QScrollBar>
#include <QTableWidget>
#include <QTimeZone>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace {
const QString unknown = QStringLiteral("—");
QString ipOf(const QJsonObject& data) { return data.value("ip").toString().trimmed(); }
QString number(const QJsonObject& data, const char* name) {
  const auto value = data.value(QLatin1String(name));
  return value.isUndefined() || value.isNull() ? unknown : value.toVariant().toString();
}
bool valid(const QJsonObject& data, const char* flag, const char* field) {
  return data.contains(QLatin1String(field)) &&
      (data.value("protocol").toString() != QStringLiteral("STS3") || data.value(QLatin1String(flag)).toBool());
}
QString translated(const QString& value) {
  static const QHash<QString, QString> names = {
    {"STOPPED", QStringLiteral("采样空闲")}, {"STARTING", QStringLiteral("正在启动采样")},
    {"RUNNING", QStringLiteral("采样运行")}, {"CALIBRATING", QStringLiteral("采样校准中")},
    {"TRIGGER_ARMED", QStringLiteral("等待触发")}, {"TRIGGERED_RECORDING", QStringLiteral("触发记录中")},
    {"STOPPING", QStringLiteral("正在停止采样")}, {"ERROR", QStringLiteral("异常")},
    {"DISABLED", QStringLiteral("已关闭")}, {"INITIALIZING", QStringLiteral("初始化中")},
    {"IDLE", QStringLiteral("空闲")}, {"SWITCHING", QStringLiteral("切换中")},
    {"TIME_MASTER", QStringLiteral("授时主机")}, {"TIME_SLAVE", QStringLiteral("授时从机")},
    {"RANGING_MASTER", QStringLiteral("测距主机")}, {"RANGING_SLAVE", QStringLiteral("测距从机")},
    {"RECOVERING", QStringLiteral("恢复中")},
    {"CMD_ONLY", QStringLiteral("仅命令")},
    {"CMD_AND_TIME_RX", QStringLiteral("命令与授时接收")},
    {"CMD_AND_TIME_TX", QStringLiteral("命令与授时发送")},
    {"WAIT_VALID", QStringLiteral("等待有效授时")}, {"VALID", QStringLiteral("授时有效")},
    {"FAULT", QStringLiteral("故障")}, {"NONE", QStringLiteral("无")},
    {"WAIT_NMEA", QStringLiteral("等待模块数据")}, {"FIX_INVALID", QStringLiteral("定位或时间无效")},
    {"PPS_MISSING", QStringLiteral("缺少PPS")}, {"WAIT_PAIR", QStringLiteral("等待RMC与PPS配对")},
    {"MODULE_NO_RESPONSE", QStringLiteral("模块无响应")}, {"NMEA_TIMEOUT", QStringLiteral("模块数据超时")},
    {"INIT_FAILED", QStringLiteral("初始化失败")}
  };
  return value.isEmpty() ? unknown : names.value(value, value);
}
QLabel* label(const QString& text, QWidget* parent, const QString& color = QStringLiteral("#294251")) {
  auto* result = new QLabel(text, parent);
  result->setTextFormat(Qt::PlainText);
  result->setWordWrap(true);
  result->setStyleSheet(QStringLiteral("QLabel { color:%1; background:transparent; border:0; }").arg(color));
  return result;
}
QString mb(const QJsonValue& value) {
  bool ok = false;
  const quint64 bytes = value.toVariant().toULongLong(&ok);
  return ok ? QString::number(static_cast<double>(bytes) / 1000000.0, 'f', 1) : unknown;
}
QString storageTime(double seconds) {
  if (seconds <= 0.0) return QStringLiteral("0分钟");
  if (seconds < 60.0) return QStringLiteral("不足1分钟");
  const qint64 minutes = static_cast<qint64>(std::min(seconds / 60.0, 1.0e12));
  if (minutes >= 1440) return QStringLiteral("%1天%2小时").arg(minutes / 1440).arg((minutes / 60) % 24);
  if (minutes >= 60) return QStringLiteral("%1小时%2分").arg(minutes / 60).arg(minutes % 60);
  return QStringLiteral("%1分钟").arg(minutes);
}
}

DeviceSettingsPanel::DeviceSettingsPanel(QWidget* parent) : QWidget(parent) {
  setObjectName(QStringLiteral("device_information_panel"));
  setStyleSheet(QStringLiteral(
      "QWidget#device_information_panel { background:#F4F7FA; }"
      "QTableWidget#device_information_table { background:white; color:#294251; gridline-color:#E0E7ED; border:1px solid #E0E7ED; }"
      "QTableWidget#device_information_table QHeaderView::section { background:#EAF0F4; color:#506B7C; border:0; border-right:1px solid #E0E7ED; padding:12px 8px; font-weight:600; }"
      "QPushButton#refresh_device_information { background:#117F79; color:white; border:0; border-radius:5px; padding:12px 18px; font-weight:600; }"
      "QPushButton#refresh_device_information:hover { background:#0E716C; }"
      "QPushButton#refresh_device_information:disabled { background:#A8C9C6; color:#F7FAFA; }"));
  auto* root = new QVBoxLayout(this);
  root->setContentsMargins(18, 18, 18, 18);
  root->setSpacing(16);
  auto* header = new QHBoxLayout;
  auto* titleBox = new QVBoxLayout;
  auto* title = label(QStringLiteral("设备信息"), this);
  QFont titleFont = title->font(); titleFont.setPointSize(19); titleFont.setBold(true); title->setFont(titleFont);
  titleBox->addWidget(title);
  titleBox->addWidget(label(QStringLiteral("查看设备状态、采样参数与睡眠配置"), this, QStringLiteral("#738592")));
  header->addLayout(titleBox, 1);
  connectionLabel_ = label(QStringLiteral("后端未连接"), this, QStringLiteral("#738592"));
  header->addWidget(connectionLabel_);
  refreshButton_ = new QPushButton(QStringLiteral("一键更新设备信息"), this);
  refreshButton_->setObjectName(QStringLiteral("refresh_device_information"));
  refreshButton_->setToolTip(QStringLiteral("向全部在线设备发送 STA 格式 3 查询；收到有效状态包后逐行更新。\n发送结果返回后等待 5 秒，不自动重发。"));
  header->addWidget(refreshButton_);
  deleteAllButton_ = new QPushButton(QStringLiteral("一键删除SD卡数据"), this);
  deleteAllButton_->setObjectName(QStringLiteral("delete_all_device_sd"));
  deleteAllButton_->setToolTip(QStringLiteral("向全部在线设备发送删除SD数据指令；删除的数据无法恢复。"));
  deleteAllButton_->setStyleSheet(QStringLiteral(
      "QPushButton { background:#FFF1F0; color:#B42318; border:1px solid #F0B7B2; border-radius:5px; padding:12px 14px; font-weight:600; }"
      "QPushButton:hover { background:#FFE1DE; } QPushButton:disabled { color:#9AA5AE; background:#EDF1F4; border-color:#DCE3E8; }"));
  header->addWidget(deleteAllButton_);
  startAllTcpButton_ = new QPushButton(QStringLiteral("一键启动TCP上传"), this);
  startAllTcpButton_->setObjectName(QStringLiteral("start_all_device_tcp"));
  startAllTcpButton_->setToolTip(QStringLiteral("向全部在线设备开启TCP实时数据输出；设备已有采样数据时开始上传。"));
  startAllTcpButton_->setStyleSheet(QStringLiteral(
      "QPushButton { background:#EAF3FB; color:#185889; border:1px solid #BFD5E7; border-radius:5px; padding:12px 14px; font-weight:600; }"
      "QPushButton:hover { background:#DCECF9; } QPushButton:disabled { color:#9AA5AE; background:#EDF1F4; border-color:#DCE3E8; }"));
  header->addWidget(startAllTcpButton_);
  root->addLayout(header);
  auto* metrics = new QHBoxLayout;
  const auto metric = [this, metrics](const QString& title, QLabel** value) {
    auto* card = new QWidget(this);
    card->setStyleSheet(QStringLiteral("background:white; border:0;"));
    auto* layout = new QVBoxLayout(card);
    layout->setContentsMargins(16, 12, 16, 12);
    layout->addWidget(label(title, card, QStringLiteral("#738592")));
    *value = label(unknown, card);
    QFont font = (*value)->font(); font.setPointSize(19); font.setBold(true); (*value)->setFont(font);
    layout->addWidget(*value);
    metrics->addWidget(card, 1);
  };
  metric(QStringLiteral("在线设备"), &onlineValue_);
  metric(QStringLiteral("已登记设备"), &knownValue_);
  metric(QStringLiteral("本次已更新"), &updatedValue_);
  metric(QStringLiteral("最近查询"), &queryValue_);
  root->addLayout(metrics);
  table_ = new QTableWidget(0, 6, this);
  table_->setObjectName(QStringLiteral("device_information_table"));
  table_->setHorizontalHeaderLabels({QStringLiteral("UUID / 电量 / SD"), QStringLiteral("采样 / 增益 / 偏移"),
      QStringLiteral("授时信息"), QStringLiteral("睡眠信息"), QStringLiteral("UWB / RMT / GPS"), QStringLiteral("固件版本")});
  table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table_->setSelectionMode(QAbstractItemView::NoSelection);
  table_->setFocusPolicy(Qt::NoFocus);
  table_->verticalHeader()->hide();
  table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
  table_->horizontalHeader()->setStretchLastSection(true);
  table_->horizontalHeader()->setFixedHeight(42);
  table_->horizontalHeader()->setStyleSheet(QStringLiteral(
      "QHeaderView::section { background:#EAF0F4; color:#506B7C; border:0; border-right:1px solid #E0E7ED; padding:8px; font-weight:600; }"));
  const int widths[] = {450, 180, 290, 250, 190, 90};
  for (int i = 0; i < 6; ++i) table_->setColumnWidth(i, widths[i]);
  table_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
  connect(table_->horizontalHeader(), &QHeaderView::sectionResized, this, [this] {
    layoutDirty_ = true;
    scheduleRender();
  });
  root->addWidget(table_, 1);
  empty_ = label(QStringLiteral("当前没有设备。设备连接后，点击“一键更新设备信息”获取状态。"), this, QStringLiteral("#738592"));
  root->addWidget(empty_);
  summary_ = label(QStringLiteral("尚未查询设备状态。"), this);
  root->addWidget(summary_);
  root->addWidget(label(QStringLiteral("— 表示本次未获取或无对应字段；离线和超时设备保留历史数据。授时时间为北京时间。"), this, QStringLiteral("#738592")));
  nextRequestId_ = QRandomGenerator::global()->generate() | 0x80000000u;
  clock_.start();
  refreshTimer_.setInterval(100);
  connect(&refreshTimer_, &QTimer::timeout, this, &DeviceSettingsPanel::tick);
  renderTimer_.setSingleShot(true);
  renderTimer_.setInterval(100);
  connect(&renderTimer_, &QTimer::timeout, this, &DeviceSettingsPanel::render);
  connect(refreshButton_, &QPushButton::clicked, this, &DeviceSettingsPanel::beginRefresh);
  connect(deleteAllButton_, &QPushButton::clicked, this, [this] { sendDeviceAction(DeviceAction::DeleteSd); });
  connect(startAllTcpButton_, &QPushButton::clicked, this, [this] { sendDeviceAction(DeviceAction::StartTcp); });
  actionTimer_.setSingleShot(true);
  connect(&actionTimer_, &QTimer::timeout, this, [this] {
    actionRequestId_.clear();
    actionNotice_ = QStringLiteral("%1：等待发送结果超时，执行结果未确认。").arg(actionName_);
    scheduleRender();
  });
  render();
}

DeviceSettingsPanel::Device& DeviceSettingsPanel::upsert(const QJsonObject& data) {
  const QString ip = ipOf(data);
  QString uuid = data.value("uuid_full").toString().trimmed().toUpper();
  if (uuid.isEmpty()) uuid = data.value("uuid_raw_hex").toString().trimmed().toUpper();
  const QString oldKey = keyByIp_.value(ip);
  const QString key = !uuid.isEmpty() ? QStringLiteral("uuid:") + uuid
      : (!oldKey.isEmpty() ? oldKey : QStringLiteral("ip:") + ip);
  if (!oldKey.isEmpty() && oldKey != key && devices_.contains(oldKey)) {
    // Promote an unidentified connection; never merge two different full UUIDs
    // just because the DHCP address (or six-character suffix) is the same.
    if (devices_[oldKey].uuid.isEmpty()) {
      const Device unidentified = devices_.take(oldKey);
      if (!devices_.contains(key)) devices_.insert(key, unidentified);
    } else {
      devices_[oldKey].online = false;
    }
  }
  auto& device = devices_[key];
  if (!device.ip.isEmpty() && device.ip != ip && keyByIp_.value(device.ip) == key) keyByIp_.remove(device.ip);
  device.ip = ip;
  if (!uuid.isEmpty()) device.uuid = uuid;
  const QString display = data.value("uuid_display").toString().trimmed();
  if (!display.isEmpty()) device.display = display;
  // A UUID can contain binary/BCD digits. Never truncate at an embedded NUL.
  else if (device.display.isEmpty() && !uuid.isEmpty()) device.display = uuid;
  if (!ip.isEmpty()) keyByIp_.insert(ip, key);
  return device;
}

bool DeviceSettingsPanel::isBroadcastDevice(const Device& device) {
  static const QRegularExpression format(QStringLiteral(
      "^dss-[0-9]{4,6}-[A-Za-z0-9_-]{1,16}-[bB]-[0-9]{6}$"));
  return format.match(device.display).hasMatch();
}

void DeviceSettingsPanel::syncDevices(const QJsonArray& devices) {
  for (auto it = devices_.begin(); it != devices_.end(); ++it) it->online = false;
  for (const auto& value : devices) {
    const QJsonObject data = value.isString() ? QJsonObject{{"ip", value.toString()}} : value.toObject();
    if (ipOf(data).isEmpty() || data.value("kind").toString() == QStringLiteral("uwb")) continue;
    upsert(data).online = connected_ && data.value("connected").toBool(true);
  }
  scheduleRender();
}

void DeviceSettingsPanel::setBackendConnected(bool connected) {
  if (connected_ == connected) return;
  connected_ = connected;
  if (!connected) {
    if (!actionRequestId_.isEmpty()) {
      actionTimer_.stop();
      actionRequestId_.clear();
      actionNotice_ = QStringLiteral("%1：连接已断开，执行结果未确认。").arg(actionName_);
    }
    for (auto it = devices_.begin(); it != devices_.end(); ++it) it->online = false;
    if (refreshing_) {
      for (auto it = targets_.begin(); it != targets_.end(); ++it)
        if (it->result == Result::Sending || it->result == Result::Waiting) it->result = Result::Canceled;
      notice_ = QStringLiteral("连接已断开，本次查询已终止。");
      dispatchPending_ = false;
      finishIfReady();
    }
  }
  scheduleRender();
}

void DeviceSettingsPanel::reset() {
  setBackendConnected(false);
  devices_.clear(); keyByIp_.clear(); targets_.clear();
  dispatchId_.clear(); requestId_ = 0; lastQuery_ = QDateTime(); notice_.clear();
  actionTimer_.stop(); actionRequestId_.clear(); actionNotice_.clear();
  scheduleRender();
}

void DeviceSettingsPanel::beginRefresh() {
  if (!connected_ || refreshing_ || !actionRequestId_.isEmpty()) return;
  targets_.clear();
  for (const auto& device : devices_) if (device.online) targets_.insert(device.ip, Target{});
  if (targets_.isEmpty()) { notice_ = QStringLiteral("当前没有在线设备。"); render(); return; }
  // Reserve the upper half for this UI's monotonic request sequence. The
  // backend's automatic polls use their own sequence, starting at 1.
  requestId_ = nextRequestId_++;
  if (nextRequestId_ < 0x80000000u) nextRequestId_ = 0x80000000u;
  issuedIds_.insert(requestId_);
  dispatchId_ = QStringLiteral("ui-device-information-%1").arg(requestId_);
  QByteArray bytes = QByteArray::fromHex("41542B00535441000100000003000000454154");
  for (int i = 0; i < 4; ++i) bytes[8 + i] = static_cast<char>((requestId_ >> (i * 8)) & 0xFFu);
  lastQuery_ = QDateTime::currentDateTime();
  notice_.clear(); refreshing_ = true; dispatchPending_ = true;
  dispatchDeadline_ = clock_.elapsed() + 15000;
  refreshTimer_.start();
  render();
  emit requestReady(QJsonObject{{"kind", "request"}, {"id", dispatchId_}, {"action", "broadcast_raw"},
      {"params", QJsonObject{{"channel", "sensors"}, {"payload", QString::fromLatin1(bytes.toBase64())},
                            {"retry_attempts", "0"}, {"delay_ms", "5"}}}});
}

void DeviceSettingsPanel::receiveDispatch(const QJsonObject& message) {
  if (!refreshing_ || !dispatchPending_) return;
  dispatchPending_ = false;
  if (message.value("status").toString() != QStringLiteral("ok")) {
    for (auto it = targets_.begin(); it != targets_.end(); ++it)
      if (it->result == Result::Sending) it->result = Result::Failed;
    notice_ = QStringLiteral("后端未能完成状态查询指令下发。");
  } else {
    const auto results = message.value("result").toObject().value("results").toArray();
    QSet<QString> actualTargets;
    for (const auto& value : results) {
      const auto data = value.toObject(); const QString ip = ipOf(data);
      if (ip.isEmpty()) continue;
      actualTargets.insert(ip);
      // A newly connected device can join the backend's broadcast snapshot.
      auto& device = upsert(data);
      if (data.value("success").toBool()) device.online = connected_;
      auto& target = targets_[ip];
      if (target.result == Result::Received || target.result == Result::Partial) continue;
      target.result = data.value("success").toBool() ? Result::Waiting : Result::Failed;
      target.deadline = clock_.elapsed() + 5000;
    }
    for (auto it = targets_.begin(); it != targets_.end();) {
      if (!actualTargets.contains(it.key()) && it->result == Result::Sending) it = targets_.erase(it);
      else ++it;
    }
    if (targets_.isEmpty()) notice_ = QStringLiteral("后端当前没有可查询的在线设备。");
  }
  finishIfReady(); scheduleRender();
}

void DeviceSettingsPanel::receiveStatus(const QJsonObject& data) {
  if (ipOf(data).isEmpty()) return;
  const bool sts3 = data.value("protocol").toString() == QStringLiteral("STS3");
  const quint32 id = static_cast<quint32>(data.value("request_id").toDouble());
  const int frameBytes = data.value("frame_bytes").toInt();
  if (sts3 && ((frameBytes != 168 && frameBytes != 172 && frameBytes != 176 && frameBytes != 180 && frameBytes != 184 && frameBytes != 188) || id == 0)) return;
  if (sts3 && issuedIds_.contains(id) && (id != requestId_ || !refreshing_)) return;
  auto target = targets_.find(ipOf(data));
  // Other status requests and legacy ACKs cannot complete this refresh or
  // overwrite the displayed snapshot while this device's response is pending.
  if (refreshing_ && target != targets_.end() && (!sts3 || id != requestId_)) return;
  auto& device = upsert(data);
  if (refreshing_ && sts3 && id == requestId_) device.online = connected_;
  device.snapshot = data;
  // Only the current status snapshot can supply the storage estimate's rate.
  device.sampleRateHz = sts3 && frameBytes >= 172 && valid(data, "sample_rate_valid", "sample_rate_hz")
      ? data.value("sample_rate_hz").toDouble() : 0.0;
  device.receivedAt = QDateTime::currentDateTime();
  device.batteryMv = valid(data, "battery_valid", "battery_mv") ? data.value("battery_mv").toVariant().toLongLong() : -1;
  device.runtimeHours = device.batteryMv >= 0 ? data.value("estimated_runtime_hours").toDouble(-1.0) : -1.0;
  if (device.batteryMv >= 0 && device.runtimeHours < 0.0)
    device.runtimeHours = battery_runtime::estimate_remaining_hours(device.batteryMv / 1000.0);
  if (sts3 && id == requestId_ && refreshing_) {
    // A response can reach the UI before the broadcast dispatch response.
    auto& current = targets_[ipOf(data)];
    if (current.result == Result::Sending || current.result == Result::Waiting) {
      const int expectedMask = frameBytes == 188 ? 0x3FFF : frameBytes == 184 ? 0x1FFF : frameBytes == 180 ? 0xFFF : frameBytes == 176 ? 0x3FF : frameBytes == 172 ? 0x1FF : 0xFF;
      current.result = (data.value("valid_mask").toInt() & expectedMask) == expectedMask ? Result::Received : Result::Partial;
    }
    finishIfReady();
  }
  scheduleRender();
}

void DeviceSettingsPanel::handleMessage(const QJsonObject& message) {
  const QString kind = message.value("kind").toString();
  if (kind == QStringLiteral("response")) {
    if (!actionRequestId_.isEmpty() && message.value("id").toString() == actionRequestId_) receiveActionResult(message);
    if (message.value("id").toString() == dispatchId_) receiveDispatch(message);
    if (message.value("id").toString() == QStringLiteral("ui-list") && message.value("status").toString() == QStringLiteral("ok")) {
      const auto result = message.value("result").toObject();
      syncDevices(result.contains("sensors") ? result.value("sensors").toArray() : result.value("devices").toArray());
    }
    return;
  }
  if (kind != QStringLiteral("event")) return;
  const auto data = message.value("data").toObject();
  const QString event = message.value("event").toString();
  if (event == QStringLiteral("device_stats")) syncDevices(data.value("devices").toArray());
  else if (event == QStringLiteral("sensor_status")) receiveStatus(data);
  else if ((event == QStringLiteral("sensor_uuid") || event == QStringLiteral("sensor_battery")) && !ipOf(data).isEmpty()) {
    auto& device = upsert(data);
    if (event == QStringLiteral("sensor_battery") && device.snapshot.isEmpty() && data.contains("battery_mv")) {
      device.batteryMv = data.value("battery_mv").toVariant().toLongLong();
      device.runtimeHours = data.value("estimated_runtime_hours").toDouble(-1.0);
    }
    scheduleRender();
  } else if ((event == QStringLiteral("sensors_count_changed") || event == QStringLiteral("sensor_offline")) && !ipOf(data).isEmpty()) {
    auto& device = upsert(data);
    device.online = connected_ && event != QStringLiteral("sensor_offline") && data.value("state").toString() == QStringLiteral("connected");
    scheduleRender();
  }
}

void DeviceSettingsPanel::sendDeviceAction(DeviceAction action, const QString& deviceKey) {
  if (!connected_ || refreshing_ || !actionRequestId_.isEmpty()) return;
  const bool broadcast = deviceKey.isEmpty();
  const bool timeBroadcastAction = action == DeviceAction::BroadcastOn || action == DeviceAction::BroadcastOff;
  if (timeBroadcastAction && (broadcast || !devices_.contains(deviceKey) || !isBroadcastDevice(devices_[deviceKey]))) return;
  QString ip;
  if (!broadcast) {
    const auto it = devices_.constFind(deviceKey);
    // Resolve the row's stable identity again at click time, not a row index.
    if (it == devices_.cend() || !it->online || it->ip.isEmpty() || keyByIp_.value(it->ip) != deviceKey) return;
    ip = it->ip;
    actionTarget_ = it->display.isEmpty() ? ip : it->display + QStringLiteral(" (%1)").arg(ip);
  } else {
    bool online = false;
    for (const auto& device : devices_) if (device.online) { online = true; break; }
    if (!online || action == DeviceAction::Flash) return;
    actionTarget_ = QStringLiteral("全部在线设备");
  }
  QByteArray bytes;
  actionRefreshStatus_ = timeBroadcastAction;
  switch (action) {
    case DeviceAction::Flash:
      actionName_ = QStringLiteral("闪灯");
      bytes = QByteArray::fromHex("41542B004C4544000000000000000000454154");
      break;
    case DeviceAction::DeleteSd:
      actionName_ = QStringLiteral("删除SD数据");
      bytes = QByteArray::fromHex("41542B0046494C450000000000000000454154");
      break;
    case DeviceAction::StartTcp:
      actionName_ = QStringLiteral("启动TCP上传");
      bytes = QByteArray::fromHex("41542B00444154410300000000000000454154");
      break;
    case DeviceAction::BroadcastOn:
    case DeviceAction::BroadcastOff:
      actionName_ = action == DeviceAction::BroadcastOn ? QStringLiteral("开启时间广播") : QStringLiteral("关闭时间广播");
      bytes = QByteArray::fromHex("41542B0042524F440100000000000000454154");
      bytes[8] = action == DeviceAction::BroadcastOn ? 1 : 2;
      break;
  }
  actionBroadcast_ = broadcast;
  actionRequestId_ = QStringLiteral("ui-device-command-%1-%2").arg(nextRequestId_).arg(++nextActionId_);
  QJsonObject params{{"channel", "sensors"}, {"payload", QString::fromLatin1(bytes.toBase64())}};
  if (broadcast) {
    params.insert("retry_attempts", "0");
    params.insert("delay_ms", "5");
  } else params.insert("ip", ip);
  actionNotice_ = QStringLiteral("%1：正在向%2发送指令…").arg(actionName_, actionTarget_);
  actionTimer_.start(15000);
  // Defer row rebuilding until after the clicked button's signal has returned.
  scheduleRender();
  emit requestReady(QJsonObject{{"kind", "request"}, {"id", actionRequestId_},
      {"action", broadcast ? "broadcast_raw" : "send_raw"}, {"params", params}});
}

void DeviceSettingsPanel::receiveActionResult(const QJsonObject& message) {
  actionTimer_.stop();
  actionRequestId_.clear();
  if (message.value("status").toString() != QStringLiteral("ok")) {
    actionNotice_ = QStringLiteral("%1：向%2发送失败。").arg(actionName_, actionTarget_);
  } else if (actionBroadcast_) {
    const auto results = message.value("result").toObject().value("results").toArray();
    int sent = 0;
    QStringList failed;
    for (const auto& value : results) {
      const auto row = value.toObject();
      if (row.value("success").toBool()) ++sent;
      else failed.append(ipOf(row));
    }
    actionNotice_ = QStringLiteral("%1：共%2台，指令已发送%3台，发送失败%4台。")
        .arg(actionName_).arg(results.size()).arg(sent).arg(failed.size());
    if (!failed.isEmpty()) actionNotice_ += QStringLiteral(" 失败设备：") + failed.join(QStringLiteral("、"));
  } else {
    actionNotice_ = QStringLiteral("%1：已向%2发送指令。").arg(actionName_, actionTarget_);
  }
  actionNotice_ += QStringLiteral(" 发送结果不代表设备已执行完成。");
  if (actionRefreshStatus_ && message.value("status").toString() == QStringLiteral("ok")) {
    actionNotice_ += QStringLiteral(" 正在重新查询设备广播状态。");
    QTimer::singleShot(300, this, &DeviceSettingsPanel::beginRefresh);
  }
  actionRefreshStatus_ = false;
  scheduleRender();
}

void DeviceSettingsPanel::tick() {
  const qint64 now = clock_.elapsed();
  if (dispatchPending_ && now >= dispatchDeadline_) {
    dispatchPending_ = false;
    notice_ = QStringLiteral("后端下发结果等待超时，请检查连接后重新查询。");
    for (auto it = targets_.begin(); it != targets_.end(); ++it)
      if (it->result == Result::Sending) it->result = Result::Timeout;
  }
  bool changed = false;
  for (auto it = targets_.begin(); it != targets_.end(); ++it) {
    if (it->result == Result::Waiting && now >= it->deadline) { it->result = Result::Timeout; changed = true; }
  }
  finishIfReady();
  if (changed || !refreshing_) scheduleRender();
}

void DeviceSettingsPanel::finishIfReady() {
  if (dispatchPending_) return;
  for (const auto& target : targets_)
    if (target.result == Result::Sending || target.result == Result::Waiting) return;
  refreshing_ = false;
  refreshTimer_.stop();
}

QString DeviceSettingsPanel::resultText(const Device& device) const {
  if (keyByIp_.value(device.ip) != (!device.uuid.isEmpty() ? QStringLiteral("uuid:") + device.uuid : QStringLiteral("ip:") + device.ip))
    return QStringLiteral("历史设备");
  const auto it = targets_.constFind(device.ip);
  if (it == targets_.cend()) return device.online ? (device.snapshot.isEmpty() ? QStringLiteral("尚未查询") : QStringLiteral("已接收状态")) : QStringLiteral("未参与查询");
  switch (it->result) {
    case Result::Sending: return QStringLiteral("正在下发");
    case Result::Waiting: return QStringLiteral("等待回包");
    case Result::Received: return QStringLiteral("更新成功");
    case Result::Partial: return QStringLiteral("部分信息未获取");
    case Result::Failed: return QStringLiteral("发送失败");
    case Result::Timeout: return QStringLiteral("本次查询超时");
    case Result::Canceled: return QStringLiteral("查询已终止");
  }
  return unknown;
}

void DeviceSettingsPanel::scheduleRender() { if (!renderTimer_.isActive()) renderTimer_.start(); }

void DeviceSettingsPanel::render() {
  int online = 0, received = 0, partial = 0, failed = 0, timeout = 0;
  for (const auto& device : devices_) if (device.online) ++online;
  for (const auto& target : targets_) {
    if (target.result == Result::Received || target.result == Result::Partial) ++received;
    if (target.result == Result::Partial) ++partial;
    if (target.result == Result::Failed) ++failed;
    if (target.result == Result::Timeout) ++timeout;
  }
  onlineValue_->setText(QStringLiteral("%1 台").arg(online));
  knownValue_->setText(QStringLiteral("%1 台").arg(devices_.size()));
  updatedValue_->setText(lastQuery_.isValid() ? QStringLiteral("%1 / %2 台").arg(received).arg(targets_.size()) : unknown);
  queryValue_->setText(lastQuery_.isValid() ? lastQuery_.toString(QStringLiteral("HH:mm:ss")) : unknown);
  queryValue_->setToolTip(lastQuery_.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
  connectionLabel_->setText(connected_ ? QStringLiteral("● 后端已连接") : QStringLiteral("后端未连接"));
  refreshButton_->setText(refreshing_ ? QStringLiteral("正在更新… %1/%2").arg(received).arg(targets_.size()) : QStringLiteral("一键更新设备信息"));
  const bool actionsEnabled = connected_ && online > 0 && !refreshing_ && actionRequestId_.isEmpty();
  refreshButton_->setEnabled(actionsEnabled);
  deleteAllButton_->setEnabled(actionsEnabled);
  startAllTcpButton_->setEnabled(actionsEnabled);
  QString summary = lastQuery_.isValid()
      ? QStringLiteral("本次查询 %1 台：已回包 %2 台（部分信息缺失 %3 台），超时 %4 台，发送失败 %5 台。")
            .arg(targets_.size()).arg(received).arg(partial).arg(timeout).arg(failed)
      : QStringLiteral("尚未查询设备状态。");
  if (!notice_.isEmpty()) summary += QStringLiteral(" ") + notice_;
  if (!actionNotice_.isEmpty()) summary += QStringLiteral("\n") + actionNotice_;
  summary_->setText(summary);
  empty_->setVisible(devices_.isEmpty());
  QList<Device> rows = devices_.values();
  std::sort(rows.begin(), rows.end(), [](const Device& a, const Device& b) {
    if (isBroadcastDevice(a) != isBroadcastDevice(b)) return isBroadcastDevice(a);
    if (a.online != b.online) return a.online;
    return (a.display + a.uuid + a.ip) < (b.display + b.uuid + b.ip);
  });
  const int scroll = table_->verticalScrollBar()->value();
  table_->setUpdatesEnabled(false);
  table_->setRowCount(rows.size());
  if (layoutDirty_) { renderedRows_.clear(); layoutDirty_ = false; }
  renderedRows_.resize(rows.size());
  for (int row = 0; row < rows.size(); ++row) {
    const auto& device = rows[row]; const auto& data = device.snapshot;
    const bool broadcastDevice = isBroadcastDevice(device);
    const QString state = resultText(device);
    const QByteArray signature = QJsonDocument(QJsonObject{{"snapshot", data}, {"ip", device.ip},
        {"uuid", device.uuid}, {"display", device.display}, {"online", device.online},
        {"result", state}, {"refreshing", refreshing_}, {"received", device.receivedAt.toString(Qt::ISODateWithMs)},
        {"battery", static_cast<double>(device.batteryMv)}, {"runtime", device.runtimeHours},
        {"sample_rate_hz", device.sampleRateHz}, {"action_pending", !actionRequestId_.isEmpty()}}).toJson(QJsonDocument::Compact);
    if (renderedRows_[row] == signature) continue;
    renderedRows_[row] = signature;
    const bool warning = state.contains(QStringLiteral("超时")) || state.contains(QStringLiteral("失败")) || state.contains(QStringLiteral("缺失")) || state.contains(QStringLiteral("未获取"));
    const QString ink = device.online ? QStringLiteral("#294251") : QStringLiteral("#85939E");
    const QString bg = !device.online ? QStringLiteral("#F0F3F6") : warning ? QStringLiteral("#FFFCF5")
        : broadcastDevice ? QStringLiteral("#EFF9F7") : QStringLiteral("#FFFFFF");
    const int lineHeight = table_->fontMetrics().height();
    const auto compactLabel = [this, lineHeight](const QString& text, const QString& color) {
      auto* item = label(text, table_, color);
      item->setWordWrap(false);
      item->setFixedHeight(lineHeight);
      item->setMinimumWidth(0);
      item->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
      item->setToolTip(text);
      return item;
    };
    const auto cell = [this, row, &ink, &bg, &compactLabel](int column, const QStringList& lines) {
      auto* widget = new QWidget(table_);
      widget->setStyleSheet(QStringLiteral("background:%1;").arg(bg));
      auto* layout = new QVBoxLayout(widget); layout->setContentsMargins(10, 4, 10, 4); layout->setSpacing(2);
      for (const auto& line : lines) layout->addWidget(compactLabel(line, ink));
      layout->addStretch();
      table_->setCellWidget(row, column, widget);
      return layout;
    };
    auto* identity = cell(0, {});
    delete identity->takeAt(0); // replace the empty cell's spacer with its richer content
    auto* identityLine = new QHBoxLayout;
    identityLine->setSpacing(4);
    auto* uuidLabel = compactLabel((broadcastDevice ? QStringLiteral("[广播机] ") : QString()) +
        (device.display.isEmpty() ? device.ip : device.display), ink);
    const bool historical = !device.online || warning || refreshing_;
    const QString updated = device.receivedAt.isValid()
        ? (historical ? QStringLiteral("历史数据 · ") : QStringLiteral("更新于 ")) + device.receivedAt.toString(QStringLiteral("MM-dd HH:mm:ss"))
        : QStringLiteral("尚未收到状态包");
    const auto statusBadge = [&compactLabel, historical, &updated](const QString& text, int status, const QString& detail) {
      // 1 = enabled/running, 0 = disabled/stopped, 2 = transitional, -1 = unknown.
      const QString foreground = historical || status < 0 ? QStringLiteral("#596979")
          : status == 1 ? QStringLiteral("#116932") : status == 2 ? QStringLiteral("#945500") : QStringLiteral("#B42318");
      const QString background = historical || status < 0 ? QStringLiteral("#E6EBF0")
          : status == 1 ? QStringLiteral("#D9F5E2") : status == 2 ? QStringLiteral("#FFF0C2") : QStringLiteral("#FFE2DF");
      auto* badge = compactLabel(text, foreground);
      badge->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
      badge->setAlignment(Qt::AlignCenter);
      badge->setStyleSheet(QStringLiteral("QLabel { color:%1; background:%2; border:0; border-radius:3px; padding:0 4px; font-weight:700; }").arg(foreground, background));
      badge->setToolTip(detail + QStringLiteral("\n") + updated);
      return badge;
    };
    const auto outputBadge = [&data, &statusBadge](const char* field, const QString& caption) {
      const QJsonValue value = data.value(QLatin1String(field));
      const int status = value.isBool() ? (value.toBool() ? 1 : 0) : -1;
      return statusBadge(caption + (status < 0 ? QStringLiteral(" 未知") : status == 1 ? QStringLiteral(" 开") : QStringLiteral(" 关")), status,
          caption + QStringLiteral("：状态包中的输出开关。开启不等于此刻正在传输或写入，还取决于采样、授时、连接和存储条件。"));
    };
    uuidLabel->setToolTip(QStringLiteral("UUID：%1\n原始编码：%2\nIP：%3\n%4").arg(device.display, device.uuid, device.ip, updated));
    QFont font = uuidLabel->font(); font.setBold(true); uuidLabel->setFont(font);
    identityLine->addWidget(uuidLabel, 1);
    auto* stateLabel = compactLabel(QStringLiteral("●"),
        warning ? QStringLiteral("#A76B13") : device.online ? QStringLiteral("#168577") : ink);
    stateLabel->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    stateLabel->setToolTip((device.online ? QStringLiteral("在线 · ") : QStringLiteral("离线 · ")) + state + QStringLiteral("\n") + updated);
    stateLabel->setAccessibleName(stateLabel->toolTip());
    identityLine->addWidget(stateLabel);
    const QString deviceKey = device.uuid.isEmpty() ? QStringLiteral("ip:") + device.ip : QStringLiteral("uuid:") + device.uuid;
    const auto rowAction = [this, &identityLine, &device, &deviceKey, actionsEnabled, lineHeight](
        DeviceAction action, const QString& caption, const QString& name, const QString& tip,
        bool destructive = false, QHBoxLayout* targetLayout = nullptr) {
      auto* button = new QPushButton(caption, table_);
      button->setObjectName(name);
      button->setProperty("device_key", deviceKey);
      button->setAutoDefault(false);
      button->setFixedHeight(lineHeight);
      button->setCursor(Qt::PointingHandCursor);
      button->setEnabled(actionsEnabled && device.online && keyByIp_.value(device.ip) == deviceKey);
      button->setToolTip(tip + QStringLiteral("\n设备：%1\nIP：%2").arg(device.display, device.ip));
      button->setAccessibleName(caption + QStringLiteral(" ") + device.display);
      button->setStyleSheet(QStringLiteral(
          "QPushButton { padding:0px 4px; margin:0; min-height:0; border:1px solid %1; border-radius:3px; background:%2; color:%3; }"
          "QPushButton:hover { background:%4; } QPushButton:disabled { background:#F0F3F6; color:#9AA5AE; border-color:#DCE3E8; }")
          .arg(destructive ? "#E9B5AE" : "#BDD3E3", destructive ? "#FFF3F1" : "#EEF5FA",
               destructive ? "#B42318" : "#225E89", destructive ? "#FFE0DC" : "#DCECF9"));
      connect(button, &QPushButton::clicked, this, [this, action, deviceKey] { sendDeviceAction(action, deviceKey); });
      (targetLayout ? targetLayout : identityLine)->addWidget(button);
      return button;
    };
    rowAction(DeviceAction::Flash, QStringLiteral("闪灯"), QStringLiteral("device_flash"), QStringLiteral("向本设备发送双灯闪烁指令"));
    rowAction(DeviceAction::DeleteSd, QStringLiteral("删SD"), QStringLiteral("device_delete_sd"), QStringLiteral("删除本设备全部SD数据文件，删除后无法恢复"), true);
    rowAction(DeviceAction::StartTcp, QStringLiteral("TCP上传"), QStringLiteral("device_start_tcp"), QStringLiteral("开启本设备TCP实时数据输出；不会自动启动采样"));
    identity->addLayout(identityLine);
    const bool batteryKnown = device.batteryMv >= 0;
    const double volts = batteryKnown ? device.batteryMv / 1000.0 : 0.0;
    const int percent = batteryKnown ? qBound(0, static_cast<int>(std::lround((volts - 7.0) * 100.0 / (8.4 - 7.0))), 100) : 0;
    auto* bar = new QProgressBar(table_); bar->setRange(0, 100); bar->setValue(percent); bar->setTextVisible(false); bar->setFixedSize(65, 10); bar->setEnabled(batteryKnown);
    bar->setStyleSheet(QStringLiteral("QProgressBar { border:1px solid #D5E0EA; border-radius:6px; background:#F1F5F9; } QProgressBar::chunk { border-radius:5px; background:%1; }")
        .arg(!batteryKnown || !device.online ? QStringLiteral("#CBD5E1") : percent < 20 ? QStringLiteral("#DC2626") : QStringLiteral("#16A34A")));
    auto* batteryLine = new QHBoxLayout;
    batteryLine->setSpacing(8);
    batteryLine->addWidget(bar, 0, Qt::AlignVCenter);
    QString battery = batteryKnown ? QStringLiteral("%1 V · %2%").arg(volts, 0, 'f', 3).arg(percent) : QStringLiteral("电量未获取");
    if (batteryKnown && device.runtimeHours >= 0)
      battery += QStringLiteral(" · 预计%1").arg(device.runtimeHours < 0.05 ? QStringLiteral("即将耗尽") : QStringLiteral("%1小时").arg(device.runtimeHours, 0, 'f', 1));
    batteryLine->addWidget(compactLabel(battery, batteryKnown && percent < 20 ? QStringLiteral("#B91C1C") : ink), 1);
    batteryLine->addWidget(outputBadge("output_tcp", QStringLiteral("TCP上传")));
    identity->addLayout(batteryLine);
    const bool capacityKnown = valid(data, "sd_capacity_valid", "sd_total_bytes") && data.contains("sd_used_bytes");
    const bool legacyCapacity = data.value("protocol").toString() != QStringLiteral("STS3") && data.contains("sdcard_free_bytes");
    QString sd = capacityKnown
        ? QStringLiteral("SD %1/%2 MB").arg(mb(data.value("sd_used_bytes")), mb(data.value("sd_total_bytes")))
        : data.value("protocol").toString() != QStringLiteral("STS3") && data.contains("sdcard_free_bytes")
            ? QStringLiteral("SD 剩余 %1 MB").arg(mb(data.value("sdcard_free_bytes"))) : QStringLiteral("SD —");
    // ADS1220 writes 24-bit samples in one-second DAT packets. Reserve the
    // larger DAT2 overhead (80 bytes; DAT0 uses 59) for a conservative estimate.
    const double storageBytesPerSecond = device.sampleRateHz * 3.0 + 80.0;
    QString sdDetail = QStringLiteral("容量显示为：已用/总计 MB。1 MB = 1,000,000 字节。\n预计时长 = 剩余字节 ÷（状态包采样率 × 3字节 + 80字节/秒）。\n按24位单通道连续存储估算，每秒预留DAT2包头尾80字节（DAT0为59字节），不包含文件系统额外开销。\n采样率仅取自本次状态包，旧版状态包不估算。\n") + updated;
    if (capacityKnown || legacyCapacity) {
      const quint64 total = data.value("sd_total_bytes").toVariant().toULongLong();
      const quint64 used = data.value("sd_used_bytes").toVariant().toULongLong();
      const quint64 free = capacityKnown ? (used <= total ? total - used : 0) : data.value("sdcard_free_bytes").toVariant().toULongLong();
      if (free == 0) sd += QStringLiteral(" · 可存0分钟");
      else if (device.sampleRateHz > 0 && std::isfinite(device.sampleRateHz))
        sd += QStringLiteral(" · 约可存%1").arg(storageTime(static_cast<double>(free) / storageBytesPerSecond));
      else sd += QStringLiteral(" · 采样率待获取");
      if (device.sampleRateHz > 0)
        sdDetail += QStringLiteral("\n状态包采样率：%1 Hz；估算存储速率：%2 B/s").arg(device.sampleRateHz, 0, 'f', 0).arg(storageBytesPerSecond, 0, 'f', 0);
    }
    auto* sdLabel = compactLabel(sd, ink);
    sdLabel->setToolTip(sd + QStringLiteral("\n") + sdDetail);
    auto* sdLine = new QHBoxLayout;
    sdLine->setSpacing(8);
    sdLine->addWidget(sdLabel, 1);
    sdLine->addWidget(outputBadge("output_sd", QStringLiteral("SD写入")));
    identity->addLayout(sdLine);
    QString gain = unknown, offset = unknown;
    if (valid(data, "gains_valid", "ads1220_pga_gain")) {
      const int code = data.value("ads1220_pga_gain").toInt(-1);
      gain = QStringLiteral("%1 / %2 / %3").arg(code >= 0 && code <= 7 ? QStringLiteral("×%1").arg(1 << code) : unknown,
          number(data, "tpl0401_gain_wiper"), number(data, "tpl1401_gain_position"));
      offset = number(data, "tpl0401_offset_wiper") + QStringLiteral(" / ") + number(data, "tpl1401_offset_position");
    }
    const QString acquisition = data.value("acquisition").toString();
    QString sampling = translated(acquisition);
    if (device.sampleRateHz > 0) sampling += QStringLiteral(" · %1 Hz").arg(device.sampleRateHz, 0, 'f', 0);
    const int samplingStatus = acquisition == QStringLiteral("RUNNING") || acquisition == QStringLiteral("TRIGGERED_RECORDING") ? 1
        : acquisition == QStringLiteral("STOPPED") || acquisition == QStringLiteral("ERROR") ? 0
        : acquisition == QStringLiteral("STARTING") || acquisition == QStringLiteral("STOPPING") || acquisition == QStringLiteral("CALIBRATING") || acquisition == QStringLiteral("TRIGGER_ARMED") ? 2 : -1;
    auto* samplingCell = cell(1, {QStringLiteral("增益 ") + gain, QStringLiteral("偏移 ") + offset});
    samplingCell->insertWidget(0, statusBadge(sampling, samplingStatus, QStringLiteral("采样状态：") + translated(acquisition)));
    table_->cellWidget(row, 1)->setToolTip(QStringLiteral("增益：ADS1220 实际倍率 / TPL0401 档位 / TPL1401 档位\n偏移：TPL0401 档位 / TPL1401 档位"));
    QStringList sync{QStringLiteral("上次来源 — · 北京时间"), unknown};
    if (valid(data, "sync_valid", "last_sync_time_us")) {
      const QString source = data.value("last_sync_source_name").toString();
      if (source == QStringLiteral("NONE")) sync = {QStringLiteral("尚未授时"), unknown};
      else {
        const qint64 us = data.value("last_sync_time_us").toVariant().toLongLong();
        const auto time = QDateTime::fromMSecsSinceEpoch(us / 1000, QTimeZone(8 * 3600));
        sync = {source + QStringLiteral(" · 北京时间"),
            time.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) + QStringLiteral(".%1").arg(us % 1000000, 6, 10, QLatin1Char('0'))};
      }
    }
    auto* syncCell = cell(2, sync);
    auto* sourceBadges = new QHBoxLayout;
    sourceBadges->setSpacing(4);
    const bool filterKnown = valid(data, "time_source_filter_valid", "time_source_mask");
    const int sourceMask = data.value("time_source_mask").toInt();
    const QStringList sourceNames{QStringLiteral("NTP"), QStringLiteral("RMT"), QStringLiteral("UWB"), QStringLiteral("GPS")};
    for (int i = 0; i < sourceNames.size(); ++i) {
      const int status = filterKnown ? ((sourceMask & (1 << i)) ? 1 : 0) : -1;
      const QString suffix = status < 0 ? QStringLiteral(" —") : status == 1 ? QStringLiteral(" 开") : QStringLiteral(" 关");
      sourceBadges->addWidget(statusBadge(sourceNames[i] + suffix, status,
          sourceNames[i] + QStringLiteral("：开表示允许修改设备时间，关表示拒绝修改设备时间；不改变模块工作状态。")), 1);
    }
    syncCell->insertLayout(2, sourceBadges);
    table_->cellWidget(row, 2)->setToolTip(sync.join(QLatin1Char('\n')) +
        QStringLiteral("\n开：允许该来源修改设备时间；关：拒绝该来源修改时间。开关不改变模块工作状态，也不清除上次授时记录。"));
    QString phase = QStringLiteral("睡眠状态 —"), current = QStringLiteral("当前配置 —"), nvs = QStringLiteral("NVS 配置 —");
    if (valid(data, "sleep_timer_valid", "sleep_phase")) {
      const int p = data.value("sleep_phase").toInt();
      const QStringList phases{QStringLiteral("当前无定时器"), QStringLiteral("等待定时入睡"), QStringLiteral("睡眠定时器已触发"), QStringLiteral("正在进入睡眠"), QStringLiteral("睡眠状态异常")};
      phase = phases.value(p, unknown);
      if (data.value("sleep_timer_active").toInt() == 1) phase = QStringLiteral("有定时器 · 快照剩余 %1s").arg(number(data, "sleep_remaining_s"));
      current = QStringLiteral("入睡延迟 %1s · 唤醒间隔 %2s").arg(number(data, "sleep_after_s"), number(data, "wakeup_after_s"));
    }
    if (valid(data, "nvs_sleep_valid", "nvs_sleep_after_s")) nvs = QStringLiteral("NVS 入睡 %1s · 唤醒 %2s").arg(number(data, "nvs_sleep_after_s"), number(data, "nvs_wakeup_after_s"));
    auto* sleepCell = cell(3, {phase, current, nvs});
    const bool irKnown = valid(data, "ir_wakeup_valid", "ir_wakeup_enabled") &&
        data.value("ir_wakeup_enabled").isBool();
    const bool irEnabled = irKnown && data.value("ir_wakeup_enabled").toBool();
    sleepCell->insertWidget(3, statusBadge(!irKnown ? QStringLiteral("红外唤醒 未知")
        : irEnabled ? QStringLiteral("红外唤醒 开") : QStringLiteral("红外唤醒 关"),
        !irKnown ? -1 : irEnabled ? 1 : 0,
        !irKnown ? QStringLiteral("当前状态包未提供有效的红外唤醒开关，请更新固件并刷新设备信息。")
                 : QStringLiteral("设备保存的深睡眠红外唤醒开关；不代表清醒时的RMT工作模式或临时误唤醒退避状态。")));
    const bool gpsKnown = valid(data, "gps_status_valid", "gps_state");
    const QString gps = gpsKnown ? translated(data.value("gps_state_name").toString()) : unknown;
    const QString rmt = valid(data, "rmt_status_valid", "rmt_state")
        ? translated(data.value("rmt_state_name").toString()) : unknown;
    auto* radioCell = cell(4, {QStringLiteral("UWB ") + translated(data.value("uwb").toString()), QStringLiteral("RMT ") + rmt, QStringLiteral("GPS ") + gps});
    if (broadcastDevice) {
      const bool known = valid(data, "uwb_time_broadcast_valid", "uwb_time_broadcast_enabled") &&
          data.value("uwb_time_broadcast_enabled").isBool() && data.value("uwb_time_broadcast_active").isBool();
      const bool enabled = known && data.value("uwb_time_broadcast_enabled").toBool();
      const bool active = enabled && data.value("uwb_time_broadcast_active").toBool();
      const QString caption = !known ? QStringLiteral("广播 未知") : !enabled ? QStringLiteral("广播 关")
          : active ? QStringLiteral("广播 开") : QStringLiteral("广播 开·等待");
      const QString detail = !known ? QStringLiteral("未获取广播开关状态；旧固件不提供此字段，请更新固件后查询。")
          : !enabled ? QStringLiteral("时间广播已关闭。") : active ? QStringLiteral("广播已开启，当前满足每5秒发送时间广播的条件。")
          : QStringLiteral("广播开关已开启；当前暂停发送，等待有效授时或恢复UWB授时主机模式。");
      auto* broadcastLine = new QHBoxLayout;
      broadcastLine->setSpacing(4);
      broadcastLine->addWidget(statusBadge(caption, !known ? -1 : !enabled ? 0 : active ? 1 : 2, detail), 1);
      rowAction(DeviceAction::BroadcastOn, QStringLiteral("开启"), QStringLiteral("device_broadcast_on"),
          QStringLiteral("开启本广播机的时间广播；获得有效授时后每5秒发送一次"), false, broadcastLine);
      rowAction(DeviceAction::BroadcastOff, QStringLiteral("关闭"), QStringLiteral("device_broadcast_off"),
          QStringLiteral("关闭本广播机的时间广播；测距结束后仍保持关闭"), false, broadcastLine);
      radioCell->insertLayout(0, broadcastLine);
    }
    QString gpsDetail = gpsKnown
        ? QStringLiteral("GPS：%1\n原因：%2\n模块数据：%3；定位时间：%4；PPS：%5")
            .arg(gps, translated(data.value("gps_reason_name").toString()),
                 data.value("gps_nmea_alive").toBool() ? QStringLiteral("正常") : QStringLiteral("无有效数据"),
                 data.value("gps_fix_valid").toBool() ? QStringLiteral("有效") : QStringLiteral("无效"),
                 data.value("gps_pps_alive").toBool() ? QStringLiteral("有信号") : QStringLiteral("无信号"))
        : QStringLiteral("当前状态包未提供有效的 GPS 状态。");
    table_->cellWidget(row, 4)->setToolTip(QStringLiteral("RMT：") + rmt + QLatin1Char('\n') + gpsDetail +
        QStringLiteral("\n状态为最近一次查询快照。接收授时还需对应的授时开关允许。"));
    cell(5, {QStringLiteral("运行版本"), valid(data, "firmware_valid", "firmware_version") ? data.value("firmware_version").toString() : unknown});
    table_->setRowHeight(row, 4 * lineHeight + 15);
  }
  table_->verticalScrollBar()->setValue(scroll);
  table_->setUpdatesEnabled(true);
}
