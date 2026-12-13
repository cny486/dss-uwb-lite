#pragma once

#include <QDialog>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <vector>

class IHistoryProvider;

class HistoryDialog : public QDialog {
    Q_OBJECT

public:
    // 解耦：依赖抽象历史数据源（原持 MainWindow*）。provider 生命周期由调用方保证长于本对话框。
    explicit HistoryDialog(IHistoryProvider *provider, QWidget *parent = nullptr);
    ~HistoryDialog() override = default;

    void refreshHistoryList();

private slots:
    void onViewClicked();
    void onDeleteClicked();
    void onExportClicked();
    void onClearAllClicked();
    void onItemDoubleClicked(QListWidgetItem *item);

private:
    IHistoryProvider *provider_ = nullptr;
    QListWidget *listWidget_ = nullptr;
    QPushButton *btnView_ = nullptr;
    QPushButton *btnDelete_ = nullptr;
    QPushButton *btnExport_ = nullptr;
    QPushButton *btnClearAll_ = nullptr;
    QLabel *countLabel_ = nullptr;
};
