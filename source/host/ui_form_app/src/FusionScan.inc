// Included once, at global scope at the end of AppWindow.cpp.
#include <QDateTime>
#include <QGroupBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QTabWidget>
#include <QTableWidget>
#include <QTcpSocket>
#include <QUrlQuery>
#include <QUrl>
#include <QVBoxLayout>

namespace {
QString fusionScanLabel(QString text)
{
    text = text.trimmed();
    const QString prefix = QStringLiteral("DSSDEVICE:v1:");
    if (text.startsWith(prefix, Qt::CaseInsensitive)) {
        text = text.mid(prefix.size());
    } else {
        const QUrl url(text);
        if (url.isValid()) {
            const auto id = QUrlQuery(url).queryItemValue(QStringLiteral("uuid"), QUrl::FullyDecoded);
            if (!id.isEmpty()) text = id;
        }
    }
    static const QRegularExpression pattern(QStringLiteral("^(?:DSS-(?:[A-Z0-9]+-)+)?[0-9A-F]{6}$"));
    text = text.trimmed().toUpper();
    return pattern.match(text).hasMatch() ? text : QString();
}
}

#include "FusionScanInput.inc"
#include "uploadrecoverypage.h"
#include <QSplitter>
#include <QScrollArea>
QWidget* AppWindow::makeFusionScan()
{
    auto* page = new QWidget(tunnelTabs_);
    page->setObjectName(QStringLiteral("fusionScanPage"));
    auto* outer = new QVBoxLayout(page);
    projectControls(page,outer);
    auto* group=new QGroupBox(tr("扫码 / 手动录入 · 工程内自动登记完整 UUID"),page);outer->addWidget(group);
    auto* layout = new QVBoxLayout(group);
    auto* entry = new QHBoxLayout;
    auto* input = new QLineEdit(group);
    input->setObjectName(QStringLiteral("fusionScanInput"));
    input->setClearButtonEnabled(true);
    input->setPlaceholderText(tr("扫描设备标签，或输入完整 UUID / 六位后缀后回车"));
    auto* submit = new QPushButton(tr("确认扫码"), group);
    submit->setProperty("variant", QStringLiteral("primary"));
    entry->addWidget(input, 1);
    entry->addWidget(submit);
    layout->addLayout(entry);
    auto* actions = new QHBoxLayout;
    auto* notice = new QLabel(tr("连续扫码登记 · 双击记录查看点位"), group);
    notice->setTextFormat(Qt::PlainText);
    notice->setWordWrap(true);
    auto* locate = new QPushButton(tr("查看选中点位"), group);
    auto* clear = new QPushButton(tr("清空列表"), group);
    actions->addWidget(notice, 1);
    actions->addWidget(locate);
    actions->addWidget(clear);
    layout->addLayout(actions);
    auto* table = new QTableWidget(0, 5, group);
    table->setObjectName(QStringLiteral("fusionScanHistory"));
    table->setHorizontalHeaderLabels({tr("扫码时间"), tr("设备 UUID"), tr("工程"), tr("在线状态"), tr("结果")});
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->horizontalHeader()->setStretchLastSection(true);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(true);
    auto* columns=new QSplitter(Qt::Horizontal,page);outer->addWidget(columns,1);
    columns->addWidget(projectTable_);columns->addWidget(table);columns->setSizes({450,560});
    auto* recoveryButton=new QPushButton(tr("上传回收核对"));actions->addWidget(recoveryButton);
    connect(recoveryButton,&QPushButton::clicked,page,[page]{auto* dlg=new QDialog(page);dlg->setAttribute(Qt::WA_DeleteOnClose);dlg->resize(900,560);auto* scroll=new QScrollArea(dlg);scroll->setWidgetResizable(true);auto* recovery=new UploadRecoveryPage(scroll);scroll->setWidget(recovery);recovery->setActive(true);connect(dlg,&QDialog::finished,recovery,[recovery]{recovery->setActive(false);});(new QVBoxLayout(dlg))->addWidget(scroll);dlg->show();});
    layout->addWidget(new QLabel(tr("本机保留最近 500 条记录。双击记录按当前地图重新查找，不发起测距。"), group));

    const QString historyKey = QStringLiteral("fusion/scanHistory");
    const auto insert = [table](const QStringList& row) {
        table->insertRow(0);
        QStringList cells = row;
        for (int i = 0; i < table->columnCount(); ++i)
            table->setItem(0, i, new QTableWidgetItem(cells.at(i)));
        if (table->rowCount() > 500) table->removeRow(500);
    };
    auto reload=[=,this]{
    table->setRowCount(0);input->clear();notice->setText(tr("等待扫码"));
    QSettings settings(workSettings(),QSettings::IniFormat);
    const auto history = QJsonDocument::fromJson(settings.value(historyKey).toByteArray()).array();
    for (const auto& record : history) {
        const auto cells = record.toArray();
        if (cells.size() != table->columnCount()) continue;
        QStringList row;
        for (const auto& cell : cells) row << cell.toString();
        insert(row);
    }
    };reload();connect(this,&AppWindow::workspaceChanged,page,reload);
    const auto persist = [this,table, historyKey] {
        QJsonArray rows;
        for (int r = table->rowCount() - 1; r >= 0; --r) {
            QJsonArray cells;
            for (int c = 0; c < table->columnCount(); ++c) cells.append(table->item(r,c)->text());
            rows.append(cells);
        }
        QSettings store(workSettings(),QSettings::IniFormat);
        if (rows.isEmpty()) store.remove(historyKey);
        else store.setValue(historyKey, QJsonDocument(rows).toJson(QJsonDocument::Compact));
        store.sync();
        return store.status() == QSettings::NoError;
    };
    connect(clear, &QPushButton::clicked, page, [this,table, input, notice, historyKey] {
        QSettings store(workSettings(),QSettings::IniFormat);
        store.remove(historyKey);
        store.sync();
        if (store.status() != QSettings::NoError) {
            notice->setText(tr("清除本机扫码历史失败，请重试"));
            return;
        }
        table->setRowCount(0);
        input->setFocus();
        notice->setText(tr("等待扫码"));
    });

    auto* mapNotice=new QLabel(tunnelMapPage_);
    mapNotice->setTextFormat(Qt::PlainText);
    static_cast<QGridLayout*>(tunnelMapPage_->layout())->addWidget(mapNotice,1,0);
    const auto lookup = [this,notice,mapNotice,insert,persist](const QString& raw, bool record) {
        const bool map=!record || tunnelTabs_->currentWidget()==tunnelMapPage_;
        const auto id=fusionScanLabel(raw);
        const bool shortCode=id.size()==6 && QRegularExpression("^[0-9]{6}$").match(id).hasMatch();
        if (!shortCode && !scannerPattern().match(id).hasMatch()) {
            (map?mapNotice:notice)->setText(tr("无法识别设备标签，请核对格式"));
            if (!record) notice->setText(mapNotice->text());
            return;
        }
        const auto match=matchScan(id);
        QString result;
        if (map) result=locateScan(id,match);
        else if (match.conflict) result=match.issue;
        else if (shortCode || projectRoot_.isEmpty()) {
            result=!match.issue.isEmpty()?match.issue:!match.key.isEmpty()?match.key:
                pendingScans_.contains(id.right(6))?tr("待匹配"):tr("未找到设备");
            result+=shortCode?tr(" · 短码仅查询"):tr(" · 自由模式，仅查询");
        } else result=registerScan(id,match);
        const auto status=match.conflict?tr("冲突"):match.ip.isEmpty()?tr("离线"):tr("在线 · %1").arg(match.ip);
        if (!map && record) {
            insert({QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"),id,
                projectRoot_.isEmpty()?tr("自由模式"):QDir(projectRoot_).dirName(),status,result});
            if (!persist()) result+=tr(" · 历史保存失败");
        }
        const auto message=id+" · "+status+" · "+result;
        if (map) mapNotice->setText(message);
        if (!map || !record) notice->setText(message);
    };
    const auto scan = [input, lookup] {
        const auto raw = input->text().trimmed();
        input->clear();
        if (!raw.isEmpty()) lookup(raw, true);
    };
    connect(input, &QLineEdit::returnPressed, page, scan);
    connect(submit, &QPushButton::clicked, page, scan);
    connect(table, &QTableWidget::cellDoubleClicked, page, [table, lookup](int row, int) {
        lookup(table->item(row, 1)->text(), false);
    });
    connect(locate, &QPushButton::clicked, page, [table, lookup, notice] {
        if (table->currentRow() < 0) { notice->setText(tr("请先选择一条扫码记录")); return; }
        lookup(table->item(table->currentRow(), 1)->text(), false);
    });
    auto* reader=new FusionScanFilter(page,this,input,[this,page]{
        auto* current=tunnelTabs_->currentWidget();
        return current==page || current==tunnelMapPage_;
    },[lookup](const QString& label){lookup(label,true);});
    auto* ready=new QLabel(group);entry->addWidget(ready);
    auto* mapReady=new QLabel(tunnelMapPage_);
    static_cast<QGridLayout*>(tunnelMapPage_->layout())->addWidget(mapReady,2,0);
    auto* state=new QTimer(page);
    connect(state,&QTimer::timeout,page,[reader,ready,mapReady]{
        const auto text=reader->active()?tr("扫码就绪"):tr("扫码已暂停");
        ready->setText(text);mapReady->setText(text);
    });
    state->start(250);
    connect(this,&AppWindow::workspaceChanged,page,[reader,mapNotice]{reader->reset();mapNotice->clear();});
    connect(tunnelTabs_, &QTabWidget::currentChanged, page, [reader](int) {reader->reset();});
    return page;
}
