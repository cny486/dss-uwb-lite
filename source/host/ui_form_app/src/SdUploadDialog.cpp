#include "SdUploadDialog.h"
#include <QVBoxLayout>
#include <QTableWidget>
#include <QHeaderView>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QPushButton>
#include <QHBoxLayout>
#include <QCloseEvent>

namespace {

QTableWidgetItem* ensureTableItem(QTableWidget* table, int row, int column, const QString& fallbackText = QString()) {
  if (!table || row < 0 || column < 0) return nullptr;
  if (row >= table->rowCount()) table->setRowCount(row + 1);
  if (column >= table->columnCount()) table->setColumnCount(column + 1);
  QTableWidgetItem* item = table->item(row, column);
  if (!item) {
    item = new QTableWidgetItem(fallbackText);
    table->setItem(row, column, item);
  }
  return item;
}

} // namespace

SdUploadDialog::SdUploadDialog(QWidget* parent): QDialog(parent){
  setWindowTitle(QStringLiteral("SD 上传统计"));
  resize(800, 420);
  auto* lay = new QVBoxLayout(this);
  auto* actionRow = new QHBoxLayout();
  summaryLabel_ = new QLabel(this);
  actionRow->addWidget(summaryLabel_);
  actionRow->addStretch();
  resendIncompleteBtn_ = new QPushButton(QStringLiteral("一键重发未完成设备"), this);
  resendIncompleteBtn_->setEnabled(false);
  actionRow->addWidget(resendIncompleteBtn_);
  auto* finishButton = new QPushButton(QStringLiteral("结束SD卡上传"), this);
  QObject::connect(finishButton, &QPushButton::clicked, this, &SdUploadDialog::finishAllRequested);
  actionRow->addWidget(finishButton);
  lay->addLayout(actionRow);
  table_ = new QTableWidget(this);
  table_->setColumnCount(10);
  QStringList headers; headers << QStringLiteral("设备") << QStringLiteral("UUID6") << QStringLiteral("IP") << QStringLiteral("文件路径") << QStringLiteral("包数") << QStringLiteral("字节数") << QStringLiteral("写入失败") << QStringLiteral("状态") << QStringLiteral("更新时间") << QStringLiteral("操作");
  table_->setHorizontalHeaderLabels(headers);
  table_->horizontalHeader()->setStretchLastSection(true);
  table_->verticalHeader()->setVisible(false);
  table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  lay->addWidget(table_);
  updateSummary();

  connect(resendIncompleteBtn_, &QPushButton::clicked, this, [this]() {
    emit resendIncompleteRequested(incompleteTargets());
  });
}

void SdUploadDialog::closeEvent(QCloseEvent* event){
  // 关闭统计窗口不能遗留后端的 SD active 会话，否则后端会继续抑制
  // 心跳，设备随后会不断断开/重连。通知 AppWindow 走统一的结束流程。
  emit closeRequested();
  QDialog::closeEvent(event);
}

void SdUploadDialog::resetStats(){
  rowByIp_.clear();
  dismissedIps_.clear();
  statusByIp_.clear();
  table_->setRowCount(0);
  updateResendAllButtonState();
  updateSummary();
}

int SdUploadDialog::ensureRow(const QString& ip){
  if (rowByIp_.contains(ip)) return rowByIp_.value(ip);
  int row = table_->rowCount();
  table_->insertRow(row);
  // 初始占位
  table_->setItem(row, 0, new QTableWidgetItem("-"));
  table_->setItem(row, 1, new QTableWidgetItem("-"));
  table_->setItem(row, 2, new QTableWidgetItem(ip));
  table_->setItem(row, 3, new QTableWidgetItem("-"));
  table_->setItem(row, 4, new QTableWidgetItem("0"));
  table_->setItem(row, 5, new QTableWidgetItem("0"));
  table_->setItem(row, 6, new QTableWidgetItem("0"));
  table_->setItem(row, 7, new QTableWidgetItem("-"));
  table_->setItem(row, 8, new QTableWidgetItem(QDateTime::currentDateTime().toString("HH:mm:ss")));
  table_->setItem(row, 9, new QTableWidgetItem("-"));
  rowByIp_.insert(ip, row);
  statusByIp_.insert(ip, QString());
  return row;
}

void SdUploadDialog::removeRowForIp(const QString& ip){
  const auto it = rowByIp_.find(ip);
  if (it == rowByIp_.end()) return;

  const int row = it.value();
  if (row >= 0 && row < table_->rowCount()) table_->removeRow(row);
  rowByIp_.erase(it);
  statusByIp_.remove(ip);
  for (auto mapIt = rowByIp_.begin(); mapIt != rowByIp_.end(); ++mapIt) {
    if (mapIt.value() > row) mapIt.value() -= 1;
  }
  dismissedIps_.insert(ip);
  updateSummary();
}

void SdUploadDialog::updateRowAction(int row, const QString& ip, bool removable){
  if (row < 0 || row >= table_->rowCount()) return;

  auto* oldWidget = table_->cellWidget(row, 9);
  if (oldWidget && oldWidget->property("sd-removable").toBool() == removable) {
    return;
  }

  if (oldWidget) {
    table_->removeCellWidget(row, 9);
    oldWidget->deleteLater();
  }

  auto* actionWidget = new QWidget(table_);
  actionWidget->setProperty("sd-removable", removable);
  auto* actionLayout = new QHBoxLayout(actionWidget);
  actionLayout->setContentsMargins(2, 0, 2, 0);
  actionLayout->setSpacing(4);

  auto* resendButton = new QPushButton(QStringLiteral("重发"), actionWidget);
  resendButton->setToolTip(QStringLiteral("重新下发该设备的 SD 卡上传启动指令"));
  QObject::connect(resendButton, &QPushButton::clicked, this, [this, ip]() {
    emit resendRequested(ip);
  });
  actionLayout->addWidget(resendButton);

  if (!removable) {
    actionLayout->addStretch();
    table_->setCellWidget(row, 9, actionWidget);
    return;
  }

  auto* removeButton = new QPushButton(QStringLiteral("删除"), actionWidget);
  removeButton->setToolTip(QStringLiteral("删除该掉线设备记录"));
  QObject::connect(removeButton, &QPushButton::clicked, this, [this, ip]() {
    removeRowForIp(ip);
  });
  actionLayout->addWidget(removeButton);
  table_->setCellWidget(row, 9, actionWidget);
}

QStringList SdUploadDialog::incompleteTargets() const {
  QStringList ips;
  for (auto it = statusByIp_.cbegin(); it != statusByIp_.cend(); ++it) {
    if (it.value().compare(QStringLiteral("finished"), Qt::CaseInsensitive) != 0) {
      ips.push_back(it.key());
    }
  }
  return ips;
}

void SdUploadDialog::updateResendAllButtonState() {
  if (resendIncompleteBtn_) {
    resendIncompleteBtn_->setEnabled(!incompleteTargets().isEmpty());
  }
}

void SdUploadDialog::updateSummary(){
  if (!summaryLabel_ || !table_) return;

  int uploading = 0;
  int finished = 0;
  for (int row = 0; row < table_->rowCount(); ++row) {
    const auto* item = table_->item(row, 7);
    const QString status = item ? item->text().trimmed() : QString();
    if (status.compare(QStringLiteral("transferring"), Qt::CaseInsensitive) == 0
        || status.compare(QStringLiteral("starting"), Qt::CaseInsensitive) == 0
        || status.compare(QStringLiteral("pending"), Qt::CaseInsensitive) == 0) {
      ++uploading;
    } else if (status.compare(QStringLiteral("finished"), Qt::CaseInsensitive) == 0) {
      ++finished;
    }
  }

  summaryLabel_->setText(QStringLiteral("共 %1 台设备，上传中 %2 台，上传完成 %3 台")
                           .arg(table_->rowCount())
                           .arg(uploading)
                           .arg(finished));
}

void SdUploadDialog::updateStats(const QJsonArray& entries){
  for (const auto& v : entries){
    const auto o = v.toObject();
    const QString ip = o.value("ip").toString();
    if (ip.isEmpty()) continue;
    const QString u6 = o.value("uuid_suffix").toString();
    const QString path = o.value("path").toString();
    const qint64 pkts = static_cast<qint64>(o.value("packets").toDouble());
    const qint64 bytes = static_cast<qint64>(o.value("bytes").toDouble());
    const bool manifest = o.value("protocol").toString().compare(QStringLiteral("manifest_v1"), Qt::CaseInsensitive) == 0;
    const qint64 packetCount = static_cast<qint64>(o.value("packet_count").toDouble());
    const qint64 totalBytes = static_cast<qint64>(o.value("total_bytes").toDouble());
    const qint64 writeFailures = static_cast<qint64>(o.value("write_failures").toDouble());
    const QString rawStatus = o.value("status").toString();
    const bool offline = rawStatus.compare(QStringLiteral("idle"), Qt::CaseInsensitive) == 0;
    if (dismissedIps_.contains(ip) && offline) continue;
    statusByIp_.insert(ip, rawStatus);
    if (!offline) dismissedIps_.remove(ip);
    const QString status = offline ? QStringLiteral("掉线") : rawStatus;
    const QString label = u6.isEmpty()? ip : u6;
    const int row = ensureRow(ip);
    if (auto* item = ensureTableItem(table_, row, 0, QStringLiteral("-"))) item->setText(label);
    if (auto* item = ensureTableItem(table_, row, 1, QStringLiteral("-"))) item->setText(u6.isEmpty()? QString("-") : u6);
    if (auto* item = ensureTableItem(table_, row, 2, QString())) item->setText(ip);
    if (auto* item = ensureTableItem(table_, row, 3, QStringLiteral("-"))) item->setText(path.isEmpty()? QString("-") : path);
    const QString packetText = manifest && packetCount > 0
      ? QStringLiteral("%1/%2").arg(pkts).arg(packetCount) : QString::number(pkts);
    const QString byteText = manifest && totalBytes > 0
      ? QStringLiteral("%1/%2").arg(bytes).arg(totalBytes) : QString::number(bytes);
    if (auto* item = ensureTableItem(table_, row, 4, QStringLiteral("0"))) item->setText(packetText);
    if (auto* item = ensureTableItem(table_, row, 5, QStringLiteral("0"))) item->setText(byteText);
    if (auto* item = ensureTableItem(table_, row, 6, QStringLiteral("0"))) item->setText(QString::number(writeFailures));
    if (auto* item = ensureTableItem(table_, row, 7, QStringLiteral("-"))) item->setText(status.isEmpty()? QString("-") : status);
    if (auto* item = ensureTableItem(table_, row, 8, QString())) item->setText(QDateTime::currentDateTime().toString("HH:mm:ss"));
    updateRowAction(row, ip, offline);
  }
  updateResendAllButtonState();
  updateSummary();
}
