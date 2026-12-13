#include "OtaDialog.h"
#include <QPushButton>
#include <QVBoxLayout>
#include <QTableWidget>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QDateTime>
#include <QLabel>
#include <QProgressBar>
#include <cmath>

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

OtaDialog::OtaDialog(QWidget* parent): QDialog(parent){
  setWindowTitle(QStringLiteral("OTA 进度"));
  resize(980, 400);
  auto* lay = new QVBoxLayout(this);
  summaryLabel_ = new QLabel(QStringLiteral("OTA 进度：已完成 0/0 台 (0%)"), this);
  lay->addWidget(summaryLabel_);
  summaryBar_ = new QProgressBar(this);
  summaryBar_->setRange(0, 100);
  summaryBar_->setValue(0);
  summaryBar_->setFormat(QStringLiteral("%p%"));
  summaryBar_->setStyleSheet(QStringLiteral(
    "QProgressBar{border:1px solid #C9D3E0;border-radius:4px;background:#F5F7FA;text-align:center;color:#1F2937;}"
    "QProgressBar::chunk{background:#2F80ED;border-radius:4px;}"
  ));
  lay->addWidget(summaryBar_);
  auto* buttonRow = new QHBoxLayout();
  buttonRow->addStretch();
  resendIncompleteBtn_ = new QPushButton(QStringLiteral("一键重发未完成设备"), this);
  resendIncompleteBtn_->setEnabled(false);
  buttonRow->addWidget(resendIncompleteBtn_);
  burnCompletedBtn_ = new QPushButton(QStringLiteral("一键烧录已完成设备"), this);
  burnCompletedBtn_->setEnabled(false);
  buttonRow->addWidget(burnCompletedBtn_);
  lay->addLayout(buttonRow);
  table_ = new QTableWidget(this);
  table_->setColumnCount(7);
  QStringList headers; headers << QStringLiteral("目标") << QStringLiteral("进度") << QStringLiteral("总包数") << QStringLiteral("百分比") << QStringLiteral("状态与结果") << QStringLiteral("更新时间") << QStringLiteral("重发");
  table_->setHorizontalHeaderLabels(headers);
  table_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
  table_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
  table_->verticalHeader()->setVisible(false);
  table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  lay->addWidget(table_);

  connect(resendIncompleteBtn_, &QPushButton::clicked, this, [this]() {
    emit resendIncompleteRequested(incompleteTargets());
  });
  connect(burnCompletedBtn_, &QPushButton::clicked, this, [this]() {
    emit burnCompletedRequested(completedTargets());
  });
}

void OtaDialog::resetSession(){
  staged_.clear();
  finished_.clear();
  rowByIp_.clear();
  progressByIp_.clear();
  if (table_) table_->setRowCount(0);
  updateOverallProgress(0, 0, 0, 0);
  updateResendAllButtonState();
}

QLabel* OtaDialog::createResendLink(const QString& ip){
  auto* link = new QLabel(QStringLiteral("<a href=\"resend\">重发</a>"), table_);
  link->setAlignment(Qt::AlignCenter);
  link->setTextFormat(Qt::RichText);
  link->setTextInteractionFlags(Qt::TextBrowserInteraction);
  link->setOpenExternalLinks(false);
  connect(link, &QLabel::linkActivated, this, [this, ip](const QString&) {
    emit resendRequested(ip);
  });
  return link;
}

int OtaDialog::ensureRow(const QString& ip, const QString& display){
  if (rowByIp_.contains(ip)) return rowByIp_.value(ip);
  int row = table_->rowCount();
  table_->insertRow(row);
  table_->setItem(row, 0, new QTableWidgetItem(display));
  table_->setItem(row, 1, new QTableWidgetItem("0"));
  table_->setItem(row, 2, new QTableWidgetItem("-"));
  table_->setItem(row, 3, new QTableWidgetItem("0%"));
  table_->setItem(row, 4, new QTableWidgetItem("-"));
  table_->setItem(row, 5, new QTableWidgetItem(QDateTime::currentDateTime().toString("HH:mm:ss")));
  table_->setCellWidget(row, 6, createResendLink(ip));
  rowByIp_.insert(ip, row);
  progressByIp_.insert(ip, 0);
  updateResendAllButtonState();
  return row;
}

void OtaDialog::ensureTarget(const QString& ip, const QString& display){
  (void)ensureRow(ip, display);
}

void OtaDialog::updateProgress(const QString& ip, int index, int total){
  const int row = rowByIp_.value(ip, -1);
  if (row < 0) return;
  if (auto* item = ensureTableItem(table_, row, 1, QStringLiteral("0"))) item->setText(QString::number(index));
  if (auto* item = ensureTableItem(table_, row, 2, QStringLiteral("-"))) item->setText(QString::number(total));
  if (index == 0 && total == 0) {
    staged_.remove(ip);
    finished_.remove(ip);
  }
  int pct = total > 0 ? qBound(0, int(index * 100.0 / total), 99) : 0;
  if (auto* item = ensureTableItem(table_, row, 3, QStringLiteral("0%"))) item->setText(QString::number(pct)+"%");
  if (auto* item = ensureTableItem(table_, row, 5, QString())) item->setText(QDateTime::currentDateTime().toString("HH:mm:ss"));
  progressByIp_.insert(ip, pct);
  updateResendAllButtonState();
}

void OtaDialog::updateOverallProgress(int completedTargets, int totalTargets, int currentBatch, int totalBatches){
  const int safeTotalTargets = qMax(totalTargets, 0);
  const int safeCompletedTargets = qBound(0, completedTargets, safeTotalTargets);
  int overallPercent = 0;
  if (safeTotalTargets > 0) {
    int progressSum = 0;
    for (auto it = progressByIp_.cbegin(); it != progressByIp_.cend(); ++it) progressSum += qBound(0, it.value(), 100);
    overallPercent = qBound(0, static_cast<int>(std::round(progressSum / static_cast<double>(safeTotalTargets))), 100);
  }

  if (summaryBar_) summaryBar_->setValue(overallPercent);

  QString summary = QStringLiteral("OTA 进度：已完成 %1/%2 台 (%3%)")
    .arg(safeCompletedTargets)
    .arg(safeTotalTargets)
    .arg(overallPercent);
  if (safeTotalTargets > 0) {
    const int safeTotalBatches = qMax(totalBatches, 1);
    const int safeCurrentBatch = qBound(1, currentBatch > 0 ? currentBatch : 1, safeTotalBatches);
    summary += QStringLiteral("，当前第 %1/%2 组").arg(safeCurrentBatch).arg(safeTotalBatches);
  }
  if (summaryLabel_) summaryLabel_->setText(summary);
}

void OtaDialog::appendNote(const QString& ip, const QString& note){
  const int row = rowByIp_.value(ip, -1);
  if (row < 0) return;
  auto* noteItem = ensureTableItem(table_, row, 4, QStringLiteral("-"));
  auto* timeItem = ensureTableItem(table_, row, 5, QString());
  if (!noteItem || !timeItem) return;
  QString old = noteItem->text();
  if (!old.isEmpty()) old += " | ";
  noteItem->setText(old + note);
  noteItem->setToolTip(noteItem->text());
  timeItem->setText(QDateTime::currentDateTime().toString("HH:mm:ss"));
}

void OtaDialog::setStatus(const QString& ip, const QString& status){
  const int row = rowByIp_.value(ip, -1);
  if (row < 0) return;
  if (auto* item = ensureTableItem(table_, row, 4, QStringLiteral("-"))) { item->setText(status); item->setToolTip(status); }
  if (auto* item = ensureTableItem(table_, row, 5, QString())) item->setText(QDateTime::currentDateTime().toString("HH:mm:ss"));
}

void OtaDialog::setStaged(const QString& ip, bool staged) {
  if (!rowByIp_.contains(ip)) return;
  if (staged) {
    staged_.insert(ip);
    finished_.insert(ip);
    progressByIp_[ip] = 100;
    table_->item(rowByIp_.value(ip), 3)->setText("100%");
  } else {
    staged_.remove(ip);
  }
  updateResendAllButtonState();
}

QStringList OtaDialog::incompleteTargets() const {
  QStringList ips;
  for (const auto& ip : rowByIp_.keys()) if (!finished_.contains(ip)) ips << ip;
  return ips;
}

QStringList OtaDialog::completedTargets() const {
  return staged_.values();
}

void OtaDialog::updateResendAllButtonState() {
  if (resendIncompleteBtn_) resendIncompleteBtn_->setEnabled(!incompleteTargets().isEmpty());
  if (burnCompletedBtn_) burnCompletedBtn_->setEnabled(!completedTargets().isEmpty());
}
