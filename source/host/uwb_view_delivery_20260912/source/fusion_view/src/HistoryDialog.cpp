#include "HistoryDialog.h"
#include "IHistoryProvider.h"
#include <QMessageBox>
#include <QFileDialog>
#include <QFile>
#include <QTextStream>
#include <QDir>

HistoryDialog::HistoryDialog(IHistoryProvider *provider, QWidget *parent)
    : QDialog(parent)
    , provider_(provider)
{
    setWindowTitle(QString::fromUtf8("历史记录"));
    setMinimumSize(500, 400);

    auto *mainLayout = new QVBoxLayout(this);

    // 顶部标签
    countLabel_ = new QLabel(this);
    mainLayout->addWidget(countLabel_);

    // 列表
    listWidget_ = new QListWidget(this);
    listWidget_->setSelectionMode(QAbstractItemView::SingleSelection);
    connect(listWidget_, &QListWidget::itemDoubleClicked,
            this, &HistoryDialog::onItemDoubleClicked);
    mainLayout->addWidget(listWidget_);

    // 按钮区域
    auto *buttonLayout = new QHBoxLayout();

    btnView_ = new QPushButton(QString::fromUtf8("查看"), this);
    connect(btnView_, &QPushButton::clicked, this, &HistoryDialog::onViewClicked);
    buttonLayout->addWidget(btnView_);

    btnExport_ = new QPushButton(QString::fromUtf8("导出CSV"), this);
    connect(btnExport_, &QPushButton::clicked, this, &HistoryDialog::onExportClicked);
    buttonLayout->addWidget(btnExport_);

    btnDelete_ = new QPushButton(QString::fromUtf8("删除"), this);
    connect(btnDelete_, &QPushButton::clicked, this, &HistoryDialog::onDeleteClicked);
    buttonLayout->addWidget(btnDelete_);

    btnClearAll_ = new QPushButton(QString::fromUtf8("清空全部"), this);
    connect(btnClearAll_, &QPushButton::clicked, this, &HistoryDialog::onClearAllClicked);
    buttonLayout->addWidget(btnClearAll_);

    buttonLayout->addStretch();

    auto *btnClose = new QPushButton(QString::fromUtf8("关闭"), this);
    connect(btnClose, &QPushButton::clicked, this, &QDialog::accept);
    buttonLayout->addWidget(btnClose);

    mainLayout->addLayout(buttonLayout);

    refreshHistoryList();
}

void HistoryDialog::refreshHistoryList()
{
    listWidget_->clear();

    if (provider_ == nullptr) {
        countLabel_->setText(QString::fromUtf8("错误：无法访问历史数据源"));
        return;
    }

    const std::vector<HistorySummary> records = provider_->historySummaries();

    for (size_t i = 0; i < records.size(); ++i) {
        const auto &record = records[i];
        QString itemText = QString::fromUtf8("%1 - 基站:%2 从机:%3")
            .arg(record.timestamp)
            .arg(record.stationCount)
            .arg(record.tagCount);

        auto *item = new QListWidgetItem(itemText);
        item->setData(Qt::UserRole, static_cast<int>(i));
        listWidget_->addItem(item);
    }

    countLabel_->setText(QString::fromUtf8("共 %1 条历史记录").arg(records.size()));

    bool hasSelection = !records.empty();
    btnView_->setEnabled(hasSelection);
    btnDelete_->setEnabled(hasSelection);
    btnExport_->setEnabled(hasSelection);
    btnClearAll_->setEnabled(hasSelection);
}

void HistoryDialog::onViewClicked()
{
    QListWidgetItem *item = listWidget_->currentItem();
    if (item == nullptr || provider_ == nullptr) {
        return;
    }

    int index = item->data(Qt::UserRole).toInt();
    provider_->viewHistoryRecord(index);

    QMessageBox::information(this,
        QString::fromUtf8("查看历史"),
        QString::fromUtf8("已恢复该记录的测距数据，可调整约束参数后重新出图"));
}

void HistoryDialog::onItemDoubleClicked(QListWidgetItem *item)
{
    if (item == nullptr || provider_ == nullptr) {
        return;
    }

    int index = item->data(Qt::UserRole).toInt();
    provider_->viewHistoryRecord(index);

    QMessageBox::information(this,
        QString::fromUtf8("查看历史"),
        QString::fromUtf8("已恢复该记录的测距数据，可调整约束参数后重新出图"));
}

void HistoryDialog::onDeleteClicked()
{
    QListWidgetItem *item = listWidget_->currentItem();
    if (item == nullptr || provider_ == nullptr) {
        return;
    }

    int index = item->data(Qt::UserRole).toInt();

    QMessageBox::StandardButton reply = QMessageBox::question(this,
        QString::fromUtf8("确认删除"),
        QString::fromUtf8("确定要删除这条历史记录吗？"),
        QMessageBox::Yes | QMessageBox::No);

    if (reply == QMessageBox::Yes) {
        provider_->deleteHistoryRecord(index);
        refreshHistoryList();
    }
}

void HistoryDialog::onExportClicked()
{
    QListWidgetItem *item = listWidget_->currentItem();
    if (item == nullptr || provider_ == nullptr) {
        return;
    }

    int index = item->data(Qt::UserRole).toInt();

    QString fileName = QFileDialog::getSaveFileName(this,
        QString::fromUtf8("导出历史记录"),
        QString::fromUtf8("history_export.csv"),
        QString::fromUtf8("CSV 文件 (*.csv)"));

    if (fileName.isEmpty()) {
        return;
    }

    if (provider_->exportHistoryRecord(index, fileName)) {
        QMessageBox::information(this,
            QString::fromUtf8("导出成功"),
            QString::fromUtf8("历史记录已导出到：%1").arg(fileName));
    } else {
        QMessageBox::warning(this,
            QString::fromUtf8("导出失败"),
            QString::fromUtf8("无法导出历史记录"));
    }
}

void HistoryDialog::onClearAllClicked()
{
    if (provider_ == nullptr) {
        return;
    }

    QMessageBox::StandardButton reply = QMessageBox::question(this,
        QString::fromUtf8("确认清空"),
        QString::fromUtf8("确定要清空所有历史记录吗？此操作不可恢复！"),
        QMessageBox::Yes | QMessageBox::No);

    if (reply == QMessageBox::Yes) {
        provider_->clearAllHistoryRecords();
        refreshHistoryList();
    }
}
