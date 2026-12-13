#pragma once
#include <QTableWidget>
#include <QHeaderView>
#include <QApplication>
#include <QClipboard>
#include <QAction>

namespace UuidTableSupport {
inline void configure(QTableWidget *table, int uuidColumn, const QList<int> &widths) {
    table->horizontalHeader()->setStretchLastSection(false);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table->horizontalHeader()->setMinimumSectionSize(60);
    table->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    table->setWordWrap(false);
    for (int i=0;i<widths.size();++i) table->setColumnWidth(i,widths[i]);
    table->setContextMenuPolicy(Qt::ActionsContextMenu);
    auto *copy=new QAction(QStringLiteral("复制完整 UUID"),table);
    copy->setShortcut(QKeySequence::Copy);
    copy->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    table->addAction(copy);
    QObject::connect(copy,&QAction::triggered,table,[table,uuidColumn]{
        const auto *item=table->item(table->currentRow(),uuidColumn);
        if(item) QApplication::clipboard()->setText(item->text());
    });
    QObject::connect(table,&QTableWidget::cellDoubleClicked,table,[table,uuidColumn](int row,int column){
        if(column==uuidColumn && table->item(row,column))
            QApplication::clipboard()->setText(table->item(row,column)->text());
    });
    table->setToolTip(QStringLiteral("拖动表头边界调整列宽；双击 UUID 或选中行后按 Ctrl+C / 右键复制完整 UUID"));
}
inline void fill(QTableWidget *table,int row,const QStringList &cells) {
    for(int col=0;col<cells.size();++col) {
        auto *item=new QTableWidgetItem(cells[col]);
        item->setToolTip(cells[col]);
        table->setItem(row,col,item);
    }
}
// Set a data-aware initial width once; subsequent refreshes preserve manual widths.
inline void initialUuidWidth(QTableWidget *table,int column) {
    if(table->rowCount()==0 || table->property("uuidWidthInitialized").toBool()) return;
    int width=360;
    for(int row=0;row<table->rowCount();++row)
        if(auto *item=table->item(row,column)) width=qMax(width,table->fontMetrics().horizontalAdvance(item->text())+36);
    table->setColumnWidth(column,qMin(width,900));
    table->setProperty("uuidWidthInitialized",true);
}
}
