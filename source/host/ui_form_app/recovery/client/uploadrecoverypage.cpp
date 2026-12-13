#include "uploadrecoverypage.h"
#include "uploadrecoveryclient.h"
#include "barcodescanwidget.h"
#include "uuidtablesupport.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <QHeaderView>
#include <QLineEdit>
#include <QJsonArray>
#include <QMessageBox>
#include <QApplication>
#include <QFileDialog>
#include <QSaveFile>
#include <QSet>
#include <QMap>
#include <QTimer>
#include <algorithm>

namespace {
QString text(const QString &s) {
    if(s=="pass")return QStringLiteral("已上传，可回收");
    if(s=="needs_retry")return QStringLiteral("尚未确认上传成功，请放入待重传区");
    if(s=="unknown")return QStringLiteral("非本任务设备，请核对身份");
    if(s=="conflict")return QStringLiteral("设备身份冲突，暂不能核对");
    if(s=="uploading")return QStringLiteral("正在重传，尚未确认完成");
    return QStringLiteral("待核对");
}
QString csv(QString s) {s.replace('"',"\"\"");return '"'+s+'"';}
}
UploadRecoveryPage::UploadRecoveryPage(QWidget *parent,QString serverName):QWidget(parent),client_(new UploadRecoveryClient(this,serverName)) {
    setObjectName("uploadRecoveryPage");auto *layout=new QVBoxLayout(this);layout->setSpacing(12);
    context_=new QLabel(QStringLiteral("尚未同步当前工程与上传任务"),this);context_->setWordWrap(true);layout->addWidget(context_);
    status_=new QLabel(QStringLiteral("请先在 1220 的 SD 上传窗口生成扫码核对清单"),this);status_->setWordWrap(true);layout->addWidget(status_);
    auto *actions=new QHBoxLayout;
    auto *refresh=new QPushButton(QStringLiteral("同步上传清单"),this);begin_=new QPushButton(QStringLiteral("开始核对 / 确认待处理事件"),this);pause_=new QPushButton(QStringLiteral("暂停核对"),this);
    auto *exportButton=new QPushButton(QStringLiteral("导出核对结果"),this);
    actions->addWidget(refresh);actions->addWidget(begin_);actions->addWidget(pause_);actions->addStretch();actions->addWidget(exportButton);layout->addLayout(actions);
    auto *scanRow=new QHBoxLayout;
    scan_=new BarcodeScanWidget(this);scan_->setPlaceholderText(QStringLiteral("扫描设备二维码或输入 UUID，回车核对本任务上传结果"));scanRow->addWidget(scan_,1);
    review_=new QPushButton(QStringLiteral("复核"),this);review_->setObjectName("uuidReviewButton");
    review_->setToolTip(QStringLiteral("重新查询 1220 在线设备完整列表，与当前任务实际扫码事件精确比对；只查询和比对"));scanRow->addWidget(review_);layout->addLayout(scanRow);
    connect(review_,&QPushButton::clicked,client_,&UploadRecoveryClient::review);
    auto *note=new QLabel(QStringLiteral("设备离线仍可核对。扫码不会启动上传或闪灯；与 1220 断连时暂停放行。"),this);note->setWordWrap(true);layout->addWidget(note);
    feedback_=new QLabel(QStringLiteral("等待扫码"),this);feedback_->setWordWrap(true);feedback_->setMinimumHeight(76);layout->addWidget(feedback_);
    summary_=new QLabel(this);summary_->setWordWrap(true);layout->addWidget(summary_);
    filter_=new QLineEdit(this);filter_->setPlaceholderText(QStringLiteral("按 UUID 查询；不会改变任务成员"));layout->addWidget(filter_);
    table_=new QTableWidget(this);table_->setColumnCount(7);table_->setHorizontalHeaderLabels({QStringLiteral("完整 UUID"),QStringLiteral("上传确认"),QStringLiteral("扫码核对"),QStringLiteral("完成时间"),QStringLiteral("最近扫码时间"),QStringLiteral("重传次数"),QStringLiteral("原始文件")});table_->setEditTriggers(QAbstractItemView::NoEditTriggers);table_->setSelectionBehavior(QAbstractItemView::SelectRows);table_->horizontalHeader()->setStretchLastSection(true);layout->addWidget(table_,1);
    table_->setObjectName("uploadRecoveryTable");
    UuidTableSupport::configure(table_,0,{360,220,180,210,210,100,320});
    reviewSummary_=new QLabel(this);reviewSummary_->setWordWrap(true);reviewSummary_->setObjectName("uuidReviewSummary");layout->addWidget(reviewSummary_);
    reviewTable_=new QTableWidget(this);reviewTable_->setObjectName("uuidReviewTable");reviewTable_->setColumnCount(2);
    reviewTable_->setHorizontalHeaderLabels({QStringLiteral("完整 UUID"),QStringLiteral("复核结果")});
    reviewTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);reviewTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    UuidTableSupport::configure(reviewTable_,0,{360,240});reviewTable_->setVisible(false);layout->addWidget(reviewTable_,1);
    connect(refresh,&QPushButton::clicked,client_,&UploadRecoveryClient::refresh);
    connect(begin_,&QPushButton::clicked,this,[this]{client_->begin();scan_->focusInput();});
    connect(pause_,&QPushButton::clicked,client_,&UploadRecoveryClient::pause);
    connect(exportButton,&QPushButton::clicked,this,&UploadRecoveryPage::exportCsv);
    connect(scan_,&BarcodeScanWidget::rawScanned,client_,&UploadRecoveryClient::scan);
    connect(client_,&UploadRecoveryClient::changed,this,&UploadRecoveryPage::redraw);
    connect(client_,&UploadRecoveryClient::status,status_,&QLabel::setText);
    connect(client_,&UploadRecoveryClient::result,this,&UploadRecoveryPage::showResult);
    connect(filter_,&QLineEdit::textChanged,this,[this]{for(int i=0;i<table_->rowCount();++i)table_->setRowHidden(i,!table_->item(i,0)->text().contains(filter_->text(),Qt::CaseInsensitive));});
    redraw();
}
void UploadRecoveryPage::setActive(bool active){client_->setActive(active);if(active)scan_->focusInput();}
void UploadRecoveryPage::redraw() {
    auto model=client_->snapshot();auto devices=model.value("devices").toArray();
    context_->setText(model.isEmpty()?QStringLiteral("尚未取得上传清单"):QStringLiteral("工程：%1  |  任务：%2  |  清单版本：%3  |  同步：%4  |  %5")
        .arg(model.value("projectName").toString(model.value("projectId").toString()),model.value("taskId").toString(),QString::number(model.value("revision").toDouble(),'f',0),model.value("syncedAt").toString(),client_->available()?QStringLiteral("已连接"):QStringLiteral("缓存仅供查看")));
    begin_->setEnabled(client_->available());pause_->setEnabled(client_->armed());scan_->setEnabled(client_->available() && client_->armed());
    auto records=UploadRecoveryClient::records(model);QMap<QString,QJsonObject> latest,foreignDevices;QSet<QString> scanned;
    int pending=0,foreign=0;
    for(const auto &e:records){if(e.value("localStatus").toString()=="pending"){++pending;continue;}if(e.value("localStatus").toString()!="confirmed")continue;
        const QString suffix=e.value("uuid6").toString();if(e.value("outcome").toString()=="unknown"){const QString key=e.value("uuid").toString().toUpper();if(!foreignDevices.contains(key) || foreignDevices.value(key).value("confirmedAt").toString()<e.value("confirmedAt").toString())foreignDevices.insert(key,e);continue;}
        const QString full=e.value("resolvedUuid").toString().toUpper();
        if(!full.isEmpty()){scanned.insert(full);if(!latest.contains(full) || latest.value(full).value("confirmedAt").toString()<e.value("confirmedAt").toString())latest.insert(full,e);}
    }
    foreign=foreignDevices.size();
    int completed=0,passed=0,retry=0,unscanned=0;table_->setRowCount(devices.size()+foreignDevices.size());
    for(int row=0;row<devices.size();++row){auto d=devices[row].toObject();const auto suffix=d.value("uuid6").toString();const QString full=d.value("uuid").toString().toUpper();const auto category=UploadRecoveryClient::classify(model,suffix,d.value("uuid").toString());auto e=latest.value(full);
        bool pass=category=="pass" && e.value("outcome").toString()=="pass" && e.value("completionId")==d.value("completionId") && !d.value("completionId").toString().isEmpty();
        if(category=="pass")++completed;else ++retry;if(pass)++passed;if(!scanned.contains(full))++unscanned;
        QStringList files;for(const auto &f:d.value("files").toArray())files.append(f.toObject().value("path").toString());
        QStringList cells{d.value("uuid").toString(),text(category),pass?QStringLiteral("已核对通过"):(e.isEmpty()?QStringLiteral("未扫码"):QStringLiteral("未通过 / 需复扫")),d.value("completedAt").toString(),e.value("scannedAt").toString(),QString::number(d.value("retryCount").toInt()),files.join("\n")};
        UuidTableSupport::fill(table_,row,cells);
        table_->setRowHidden(row,!cells[0].contains(filter_->text(),Qt::CaseInsensitive));
    }
    int foreignRow=devices.size();for(const auto &e:foreignDevices){QStringList cells{e.value("uuid").toString(),QStringLiteral("非本任务设备"),QStringLiteral("异常身份，未纳入任务计数"),QString(),e.value("scannedAt").toString(),QString(),QString()};UuidTableSupport::fill(table_,foreignRow,cells);table_->setRowHidden(foreignRow,!cells[0].contains(filter_->text(),Qt::CaseInsensitive));++foreignRow;}
    UuidTableSupport::initialUuidWidth(table_,0);
    summary_->setText(QStringLiteral("应上传 %1 台 / 已确认完成 %2 台 / 核对通过 %3 台 / 未确认完成 %4 台 / 未扫码 %5 台 / 待确认事件 %6 条 / 非本任务设备 %7 台")
        .arg(devices.size()).arg(completed).arg(passed).arg(retry).arg(unscanned).arg(pending).arg(foreign));
    review_->setEnabled(!client_->reviewing());review_->setText(client_->reviewing()?QStringLiteral("复核中…"):QStringLiteral("复核"));
    const auto result=client_->reviewResult();
    reviewTable_->setRowCount(0);
    if(client_->reviewing()) reviewSummary_->setText(QStringLiteral("正在查询最新 1220 在线设备完整列表，请稍候…"));
    else if(!client_->reviewError().isEmpty()) reviewSummary_->setText(QStringLiteral("复核未完成：")+client_->reviewError());
    else if(result.isEmpty()) reviewSummary_->setText(QStringLiteral("点击“复核”，查找当前在线但本任务尚未扫码的设备"));
    else {
        reviewSummary_->setText(QStringLiteral("复核时间：%1 | 在线设备 %2 台 | 已匹配扫码 %3 台 | 漏扫 %4 台\n%5%6")
            .arg(result.value("reviewedAt").toString()).arg(result.value("onlineCount").toInt())
            .arg(result.value("matchedCount").toInt()).arg(result.value("missingCount").toInt())
            .arg(result.value("missingCount").toInt()==0?QStringLiteral("复核完成，当前在线设备均已扫码"):QStringLiteral("以下设备标记为“漏扫”，请补扫后再次复核"))
            .arg(result.value("stale").toBool()?QStringLiteral("；复核后已有新扫码，请再次复核刷新结果"):
                 (result.value("unresolvedCount").toInt()>0?QStringLiteral("；%1 条短码记录未参与匹配，在线设备均由独立完整扫码记录覆盖").arg(result.value("unresolvedCount").toInt()):QString())));
        auto rows=result.value("missing").toArray();for(const auto &v:result.value("offline").toArray()) rows.append(v);
        reviewTable_->setRowCount(rows.size());
        for(int row=0;row<rows.size();++row) {auto d=rows[row].toObject();UuidTableSupport::fill(reviewTable_,row,{d.value("uuid").toString(),d.value("status").toString()});}
        UuidTableSupport::initialUuidWidth(reviewTable_,0);
    }
    reviewTable_->setVisible(reviewTable_->rowCount()>0);
}
void UploadRecoveryPage::showResult(const QJsonObject &e) {
    const QString category=e.value("outcome").toString();const bool historic=e.value("revision")!=client_->snapshot().value("revision");
    const QString message=historic?QStringLiteral("原核对结果已恢复，请按当前清单复扫"):(e.value("repeated").toBool()?QStringLiteral("已核对；")+text(category):text(category));
    feedback_->setText(e.value("uuid").toString()+"\n"+message+"\n"+QStringLiteral("任务：")+e.value("taskId").toString());
    const QString color=historic?"#805e10":(category=="pass"?"#146b46":(category=="unknown"?"#805e10":"#ad2638"));feedback_->setStyleSheet("padding:12px;border:2px solid "+color+";border-radius:8px;color:"+color+";font-size:17px;");
    if(!historic && category!="pass" && !e.value("repeated").toBool()) {QApplication::beep();alerts_.enqueue(e);if(alerts_.size()>=32){client_->pause();status_->setText(QStringLiteral("异常提示待处理，请先处理后重新开始核对"));}nextAlert();}
    scan_->focusInput();
}
void UploadRecoveryPage::nextAlert(){
    if(alertOpen_ || alerts_.isEmpty())return;
    auto e=alerts_.dequeue();alertOpen_=true;
    auto *box=new QMessageBox(QMessageBox::Warning,QStringLiteral("上传回收核对异常"),e.value("uuid").toString()+"\n"+text(e.value("outcome").toString())+"\n"+QStringLiteral("任务：")+e.value("taskId").toString(),QMessageBox::Ok,this);
    box->setAttribute(Qt::WA_DeleteOnClose);connect(box,&QMessageBox::finished,this,[this]{alertOpen_=false;QTimer::singleShot(0,this,[this]{nextAlert();scan_->focusInput();});});box->open();
}
void UploadRecoveryPage::exportCsv(){
    if(client_->snapshot().isEmpty()){status_->setText(QStringLiteral("暂无可导出的上传清单"));return;}
    const auto path=QFileDialog::getSaveFileName(this,QStringLiteral("导出核对结果"),"upload-recovery.csv","CSV (*.csv)");if(path.isEmpty())return;
    QStringList lines;QStringList headers{QStringLiteral("工程ID"),QStringLiteral("任务ID"),QStringLiteral("清单版本")};for(int col=0;col<table_->columnCount();++col)headers.append(table_->horizontalHeaderItem(col)->text());for(auto &s:headers)s=csv(s);lines.append(headers.join(','));
    for(int row=0;row<table_->rowCount();++row){QStringList cells{client_->snapshot().value("projectId").toString(),client_->snapshot().value("taskId").toString(),QString::number(client_->snapshot().value("revision").toDouble(),'f',0)};for(int col=0;col<table_->columnCount();++col)cells.append(table_->item(row,col)->text());for(auto &s:cells)s=csv(s);lines.append(cells.join(','));}
    QSaveFile file(path);const auto bytes=(QString(QChar(0xfeff))+lines.join("\r\n")+"\r\n").toUtf8();if(!file.open(QIODevice::WriteOnly) || file.write(bytes)!=bytes.size() || !file.commit())status_->setText(QStringLiteral("导出失败：")+file.errorString());else status_->setText(QStringLiteral("核对结果已导出；异常及逐次扫码记录仍保留在本地"));
}
