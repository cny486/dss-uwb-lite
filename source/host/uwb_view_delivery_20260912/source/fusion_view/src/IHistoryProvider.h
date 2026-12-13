#pragma once

// IHistoryProvider.h —— 历史记录数据源抽象接口。
//
// 目的：把 HistoryDialog 从 MainWindow 解耦（原 HistoryDialog 持 MainWindow* 并直接调其 5 个方法、
// 访问 MainWindow::HistoryRecord 重结构）。改为依赖此接口后，HistoryDialog 可脱离 MainWindow 复用，
// 由 UwbView::Impl 实现该接口（内部维护简化的历史记录）。

#include <QString>
#include <vector>

// 列表项摘要（供 HistoryDialog 展示，不暴露完整记录结构）。
struct HistorySummary {
    QString timestamp;
    int     stationCount = 0;
    int     tagCount     = 0;
};

class IHistoryProvider {
public:
    virtual ~IHistoryProvider() = default;

    // 全部记录的摘要（顺序即 index）。
    virtual std::vector<HistorySummary> historySummaries() const = 0;

    // 查看第 index 条：把该记录坐标刷回图。
    virtual void viewHistoryRecord(int index) = 0;

    // 删除第 index 条。
    virtual void deleteHistoryRecord(int index) = 0;

    // 导出第 index 条为 CSV，成功返回 true。
    virtual bool exportHistoryRecord(int index, const QString& filePath) = 0;

    // 清空全部。
    virtual void clearAllHistoryRecords() = 0;
};
