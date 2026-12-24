#include "FreeWorkspaceReset.h"
#include "ProjectDebugLog.h"
#include <QCryptographicHash>
#include <QSaveFile>
#include <QTemporaryFile>
#include <QStandardPaths>
#include <QInputDialog>
#include <QDesktopServices>
#include <QUuid>

namespace {
bool saveWorkspaceJson(const QString& path, const QJsonObject& object) {
    QSaveFile file(path);
    const auto bytes=QJsonDocument(object).toJson();
    return file.open(QIODevice::WriteOnly) && file.write(bytes)==bytes.size() && file.commit();
}
bool storeCalibrationSnapshot(QObject* owner,const QString& root,const QJsonObject& snapshot){
    if(!snapshot.value("entries").isArray())return false;
    const auto version=QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(snapshot).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex());
    if(!saveWorkspaceJson(root+"/config/calibration-"+version+".json",snapshot) || !saveWorkspaceJson(root+"/config/calibration.json",snapshot))return false;
    QSettings config(root+"/config/workspace.ini", QSettings::IniFormat);
    config.setValue("snapshotVersion", version);
    config.sync();
    if (config.status() != QSettings::NoError) return false;
    owner->setProperty("workspaceCalibrationVersion",version);return true;
}
QJsonObject readWorkspaceJson(const QString& path) {
    QFile f(path);
    if(!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
QString defaultWorkspace() {
    return QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)+"/UWB/default";
}
}
QString AppWindow::workRoot() const {
    const auto root=projectRoot_.isEmpty()?defaultWorkspace():projectRoot_;
    for(const auto& dir:{"devices","config","01_raw_data","03_processed_data","04_figures","logs"})
        QDir(root).mkpath(dir);
    return root;
}
QString AppWindow::workSettings() const { return workRoot()+"/config/workspace.ini"; }
void AppWindow::projectLog(const QString& text) const {
    QFile f(workRoot()+"/logs/operations.log");
    if(f.open(QIODevice::WriteOnly|QIODevice::Append)) f.write((QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)+" "+projectEpoch_+" "+text+"\n").toUtf8());
    else if(projectBadge_) projectBadge_->setText(tr("日志写入失败，请检查目录权限"));
}
bool AppWindow::projectBusy() const {
    return tunnelMeasuring_ || !tunnelTrackedRobots_.isEmpty() || fusionRowsRunning_ || fusionSampling_ ||
        uwbAutoSessionActive_ || calibrationSessionActive_ || singleUwbMeasureWait_.active ||
        !tunnelUuidUpdates_.isEmpty() || !otaActiveBatchTargets_.isEmpty() || !otaPendingBatchTargets_.isEmpty() ||
        !tunnelPendingCommandRows_.isEmpty();
}
bool AppWindow::projectAllows(const QString& ip) const {
    if(projectRoot_.isEmpty()) return true;
    const auto key=tunnelKeyForIp(ip);
    if(!projectReady_ || !projectMembers_.contains(key) || !lastSensors_.contains(ip) ||
       ip_uuid_suffix_.value(ip).right(6).toUpper()!=key.right(6)) return false;
    for(const auto& other:lastSensors_) if(other!=ip && ip_uuid_suffix_.value(other).right(4).toUpper()==key.right(4)) return false;
    return true;
}
void AppWindow::syncProject() {
    projectReady_=false;
    projectEpoch_=QUuid::createUuid().toString(QUuid::WithoutBraces);
    uwbPendingResults_.clear();clearUwbViewRuntimeBuffers();
    if(sock_ && sock_->state()==QAbstractSocket::ConnectedState){
        QJsonObject p{{"epoch",projectEpoch_},{"project",projectId_},{"members",QJsonArray::fromStringList(projectMembers_.values())}};
        if(!projectId_.isEmpty()) {
            const auto snapshot=readWorkspaceJson(workRoot()+"/config/calibration.json");
            const QSettings config(workSettings(), QSettings::IniFormat);
            const auto expected = config.value("snapshotVersion").toString();
            const auto actual = QString::fromLatin1(QCryptographicHash::hash(
                QJsonDocument(snapshot).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
            if(config.status()!=QSettings::NoError || (!expected.isEmpty() && expected!=actual) ||
               (QFileInfo::exists(workRoot()+"/config/calibration.json") && !snapshot["entries"].isArray())){
                if(projectTable_){refreshTunnelDevices();updateProjectPanel();}
                QMessageBox::warning(this,tr("工程"),tr("标定快照缺失、损坏或版本不符，已暂停业务。请从 config 目录恢复对应版本为 calibration.json 后重新同步。\n预期版本：%1").arg(expected));return;
            }
            if(!snapshot.isEmpty()) p["snapshot"]=snapshot;
        }
        sendJson({{"kind","request"},{"id","scope-"+projectEpoch_},{"action","set_project_scope"},{"params",p}});
    }
    if(projectTable_){refreshTunnelDevices();updateProjectPanel();}
}
bool AppWindow::changeProject(QString path,bool create) {
    auto fail=[this](const QString& msg){QMessageBox::warning(this,tr("工程"),msg);return false;};
    if(projectBusy())return fail(tr("请先停止跟踪，并等待测距、标定、控制或升级完成。"));
    QSet<QString> members; QString id; QJsonObject pending;
    if(!path.isEmpty()) {
        if(!projectRoot_.isEmpty())return fail(tr("请先结束当前工程。"));
        path=QDir(path).absolutePath();
        if(create){
            if(!QDir().mkdir(path))return fail(tr("工程已存在或目录不可写。"));
            id=QUuid::createUuid().toString(QUuid::WithoutBraces);
            QDir root(path);
            if(!root.mkpath("devices") || !root.mkpath("config") ||
               !saveWorkspaceJson(path+"/devices/registry.json",{{"members",QJsonArray{}}}) ||
               !saveWorkspaceJson(path+"/project.json",{{"schemaVersion",2},{"projectId",id},{"name",root.dirName()},{"createdAt",QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}}))return fail(tr("工程初始化失败。"));
            QSettings settings(path+"/config/workspace.ini",QSettings::IniFormat);
            QSettings defaults(defaultWorkspace()+"/config/workspace.ini",QSettings::IniFormat);
            for(const auto& key:defaults.allKeys())if(key.startsWith("globalCalibration/"))settings.setValue(key,defaults.value(key));
            settings.setValue("projectId",id);settings.sync();
            if(settings.status()!=QSettings::NoError)return fail(tr("无法保存工程配置。"));
        } else {
            const auto manifest=readWorkspaceJson(path+"/project.json");
            id=manifest["projectId"].toString();
            const auto registry=readWorkspaceJson(path+"/devices/registry.json");
            const QJsonValue list=registry.value("members");
            if(registry.contains("pendingScans") && !registry["pendingScans"].isObject()) return fail(tr("待匹配名单无效"));
            pending=registry["pendingScans"].toObject();
            for(auto it=pending.constBegin();it!=pending.constEnd();++it){
                const auto label=it.value().toObject()["label"].toString();
                if(!scannerPattern().match(label).hasMatch() || it.key()!=label.right(6))return fail(tr("待匹配编号无效"));
            }
            QSettings config(path+"/config/workspace.ini",QSettings::IniFormat);
            if(QUuid(id).isNull() || manifest["schemaVersion"].toInt()!=2 || !list.isArray() || config.value("projectId").toString()!=id || config.status()!=QSettings::NoError)
                return fail(tr("工程清单、配置或成员表无效。请选择本版创建的工程目录。"));
            for(const auto& item:list.toArray()) {
                const auto key=item.toString();
                if(key.size()<=6 || fusionScanLabel(key)!=key || members.contains(key))return fail(tr("工程 UUID 无效或重复。"));
                members.insert(key);
            }
        }
    }
    QTemporaryFile probe((path.isEmpty()?defaultWorkspace():path)+"/.write-XXXXXX");
    if(!probe.open())return fail(tr("目标目录不可写。"));
    QSettings current(workSettings(),QSettings::IniFormat);current.sync();
    if(current.status()!=QSettings::NoError)return fail(tr("当前配置保存失败，未切换工程。"));
    projectLog(tr("离开工作区"));
    projectReady_=false;projectRoot_=path;projectId_=id;projectMembers_=members;
    tunnelDevices_.clear();tunnelFixes_.clear();tunnelMeasureMessages_.clear();
    tunnelDeviceRows_.clear();tunnelDevicesTable_->setRowCount(0);tunnelMapFitted_=false;
    pendingScans_=pending;scanSaveFailed_=false;
    if(auto* pulse=tunnelMapPage_->findChild<QTimer*>("fusionMapPulse"))pulse->stop();
    tunnelMapPage_->setProperty("flashTicks",0);
    tunnelMapPage_->setProperty("fusionFlashUuid",QVariant());
    tunnelCommandResults_.clear();tunnelCommandStatus_->clear();tunnelMapRangeStatus_->clear();tunnelStatus_->clear();
    if(ui_.sys_status_texts_6)ui_.sys_status_texts_6->clear();
    loadTunnelDevices();
    if(uwbView_){showFusionLocalMap();uwbView_->beginNewMeasurementSession(workRoot().toStdString());uwbView_->setProperty("stationSignature",QVariant());}
    syncProject();emit workspaceChanged();renderTunnelMap(true);syncFusionMap();
    projectLog(create?tr("新建工程"):path.isEmpty()?tr("自由模式"):tr("继续工程"));
    return true;
}
bool AppWindow::saveScanRegistry(const QSet<QString>& members,const QJsonObject& pending) {
    if(projectRoot_.isEmpty() || !saveWorkspaceJson(projectRoot_+"/devices/registry.json",
        {{"members",QJsonArray::fromStringList(members.values())},{"pendingScans",pending}}))return false;
    projectMembers_=members;
    pendingScans_=pending;
    scanSaveFailed_=false;
    return true;
}
bool AppWindow::editMembers(QStringList ids,bool add) {
    if(projectRoot_.isEmpty() || ids.isEmpty()) return false;
    auto next=projectMembers_;
    auto pending=pendingScans_;
    for(const auto& key:ids) {
        if(!add && key.startsWith("待匹配:") && pending.contains(key.mid(4))){pending.remove(key.mid(4));continue;}
        if(key.size()<=6 || fusionScanLabel(key)!=key)return false;
        if(add){
            if(scannerPattern().match(key).hasMatch() && !key.startsWith("DSS-UWB-"))return false;
            for(const auto& existing:next)if(existing!=key && existing.right(4)==key.right(4))return false;
            for(auto it=pending.constBegin();it!=pending.constEnd();++it){
                if(it.key().right(4)!=key.right(4))continue;
                const auto match=matchScan(it.value().toObject()["label"].toString());
                if(match.key!=key || match.ip.isEmpty() || !match.issue.isEmpty())return false;
            }
            pending.remove(key.right(6));
            next.insert(key);
        }else next.remove(key);
    }
    const bool changed=next!=projectMembers_;
    if(!changed && pending==pendingScans_)return true;
    if(changed && projectBusy())return false;
    if(!saveScanRegistry(next,pending))return false;
    if(!changed){updateProjectPanel();return true;}
    if(!add){
        for(const auto& key:ids){invalidateTunnelFix(key);tunnelDevices_.remove(key);}
        for (auto& device : tunnelDevices_)
            for (const auto& key : ids) device.rangingAnchors.removeAll(key);
        tunnelFixes_.clear();saveTunnelDevices();
    }
    projectLog((add?tr("加入 "):tr("移出 "))+ids.join(","));
    syncProject();renderTunnelMap(true);syncFusionMap();return true;
}
void AppWindow::updateProjectPanel() {
    if(!projectTable_)return;
    const bool active=!projectRoot_.isEmpty();
    const auto name=active?QDir(projectRoot_).dirName():tr("自由模式");
    QStringList entries;QSet<QString> absent=projectMembers_;int available=0;
    for(const auto& ip:lastSensors_){
        const auto key=tunnelKeyForIp(ip);absent.remove(key);
        const bool allowed=projectAllows(ip);
        if(allowed)++available;
        const auto status=!active?tr("在线"):!projectMembers_.contains(key)?tr("工程外"):allowed?tr("工程内在线"):!projectReady_?tr("等待同步"):tr("身份冲突");
        entries<<key+"\t"+ip+"\t"+status;
    }
    for(const auto& key:absent)entries<<key+"\t—\t"+tr("工程内离线");
    for(auto it=pendingScans_.constBegin();it!=pendingScans_.constEnd();++it){
        const auto match=matchScan(it.value().toObject()["label"].toString());
        const auto reason=!match.issue.isEmpty()?match.issue:match.ip.isEmpty()?tr("等待上线"):projectBusy()?tr("等待任务结束"):scanSaveFailed_?tr("保存失败"):tr("等待同步");
        entries<<QStringLiteral("待匹配:")+it.key()+"\t—\t"+reason;
    }
    entries.sort();
    const auto title = projectBadge_->fontMetrics().elidedText(name, Qt::ElideMiddle, 160);
    const auto forced=tunnel_forced::load(workSettings());
    const auto mode=forced.enabled ? tr("强制隧道 · %1 段").arg(forced.turns.size()+1) : tr("自由模式");
    const auto summary = active
        ? tr("工程：%1 · 登记 %2  在线 %3  可用 %4%5").arg(title).arg(projectMembers_.size()).arg(lastSensors_.size()).arg(available).arg(projectReady_ ? QString() : tr(" · 未同步，业务暂停"))
        : tr("%1 · 在线 %2").arg(mode).arg(lastSensors_.size());
    projectBadge_->setText(active && forced.enabled ? mode+" · "+summary : summary);
    projectBadge_->setToolTip(active ? projectRoot_ : defaultWorkspace());
    if(auto* button=findChild<QPushButton*>("projectShortcut")) {
        button->setText(active && !projectReady_ ? tr("工程未同步") : title);
        button->setToolTip(summary);
    }
    if(projectTable_->property("rows").toStringList()==entries)return;
    projectTable_->setProperty("rows",entries);projectTable_->clearSelection();projectTable_->setRowCount(entries.size());
    int r=0;for(const auto& line:entries){int c=0;for(const auto& value:line.split('\t'))projectTable_->setItem(r,c++,new QTableWidgetItem(value));++r;}
}
void AppWindow::projectControls(QWidget* page,QVBoxLayout* layout){
    projectBadge_=new QLabel(tunnelTabs_);projectBadge_->setTextFormat(Qt::PlainText);
    tunnelTabs_->setCornerWidget(projectBadge_,Qt::TopRightCorner);
    auto* row=new QHBoxLayout;layout->addLayout(row);
    auto btn=[row](QString label){auto* b=new QPushButton(label);row->addWidget(b);return b;};
    auto* create=btn(tr("新建工程"));auto* open=btn(tr("继续工程"));auto* close=btn(tr("结束工程"));
    auto* reset=btn(tr("重置自由工程"));
    reset->setObjectName("resetFreeWorkspace");
    reset->setToolTip(tr("清除自由工程的布设、测距和定位记录，保留标定和设备连接。"));
    auto* folder=btn(tr("打开目录"));auto* sync=btn(tr("重新同步"));row->addStretch();
    auto* join=btn(tr("加入所选"));auto* remove=btn(tr("移出所选"));
    auto* path=new QLabel;path->setTextFormat(Qt::PlainText);layout->addWidget(path);
    auto update=[=,this]{bool active=!projectRoot_.isEmpty();reset->setEnabled(!active);create->setEnabled(!active);open->setEnabled(!active);close->setEnabled(active);join->setEnabled(active);remove->setEnabled(active);path->setText((active?tr("工程目录："):tr("公共目录："))+workRoot());};
    connect(this,&AppWindow::workspaceChanged,page,update);update();
    connect(create,&QPushButton::clicked,page,[this]{
        auto parent=QFileDialog::getExistingDirectory(this,tr("选择工程保存位置"),QFileInfo(defaultWorkspace()).absolutePath());if(parent.isEmpty())return;
        auto name=QInputDialog::getText(this,tr("新建工程"),tr("工程名称"),QLineEdit::Normal,QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss")).trimmed();
        if(name.isEmpty())return;
        if(!QRegularExpression(QStringLiteral("^[\\p{L}\\p{N} _-]{1,80}$")).match(name).hasMatch()){QMessageBox::warning(this,tr("工程"),tr("名称限 1–80 个文字、数字、空格、横线或下划线。"));return;}
        changeProject(QDir(parent).filePath(name),true);
    });
    connect(open,&QPushButton::clicked,page,[this]{auto p=QFileDialog::getExistingDirectory(this,tr("选择工程目录"),QFileInfo(defaultWorkspace()).absolutePath());if(!p.isEmpty())changeProject(p,false);});
    connect(close,&QPushButton::clicked,page,[this]{if(QMessageBox::question(this,tr("结束工程"),tr("结束后恢复自由模式，全部在线设备均可参与。"))==QMessageBox::Yes)changeProject({},false);});
    connect(reset,&QPushButton::clicked,page,[this]{
        const auto busy=[this]{
            return !projectRoot_.isEmpty() || projectBusy() || remeasureDialog_ || uwbWaitLoop_ ||
                std::any_of(navigation_.cbegin(),navigation_.cend(),[](const auto& nav){return nav.active();});
        };
        const auto title=tr("重置自由工程");
        if(busy()){QMessageBox::information(this,title,tr("请先结束独立工程，停止定位并等待测距、标定等任务结束。"));return;}
        const auto epoch=projectEpoch_;
        QMessageBox ask(QMessageBox::Warning,title,tr("确定清除自由工程的全部布设记忆？"),QMessageBox::Cancel,this);
        ask.setInformativeText(tr("将删除基站分工和坐标、测距明细、轨迹、历史对比、扫码记录、隧道设置和工程日志，定位参数恢复默认。此操作无法撤销。\n\n保留在线连接、设备标定、全局设置和其他独立工程。"));
        auto* yes=ask.addButton(tr("确认重置"),QMessageBox::DestructiveRole);
        ask.setDefaultButton(QMessageBox::Cancel);
        ask.exec();
        if(ask.clickedButton()!=yes)return;
        if(epoch!=projectEpoch_ || busy()){QMessageBox::information(this,title,tr("工作区或任务状态已变化，请稍后重试。"));return;}
        if(projectDebugLog_)projectDebugLog_->stop();
        QString error;
        if(!free_workspace::reset(defaultWorkspace(),error)){
            if(projectDebugLog_ && uwbViewDebugEnabled_)projectDebugLog_->start();
            QMessageBox::warning(this,title,error);return;
        }
        tunnelRangeStage_.clear();
        tunnelMapLayers_=CurrentMap;
        remeasureMap_.reset();
        if(auto* joint=findChild<QCheckBox*>("freeJointFit"))joint->setChecked(false);
        if(!changeProject({},false)){
            QMessageBox::warning(this,title,tr("文件已重置，重新加载失败，请重启上位机。"));return;
        }
        emit tunnelSectionChanged();
        refreshTunnelDevices();
        projectLog(tr("重置自由工程"));
        if(!error.isEmpty())QMessageBox::warning(this,title,error);
        else statusBar()->showMessage(tr("已重置自由工程，请重新指定初始基站。"),8000);
    });
    connect(folder,&QPushButton::clicked,page,[this]{QDesktopServices::openUrl(QUrl::fromLocalFile(workRoot()));});
    connect(sync,&QPushButton::clicked,page,[this]{if(!projectBusy())syncProject();});
    auto edit=[this](bool add){QStringList ids;for(auto index:projectTable_->selectionModel()->selectedRows())ids<<projectTable_->item(index.row(),0)->text();
        if(!add && QMessageBox::question(this,tr("移出设备"),tr("移出所选设备并清除对应分工？保留历史记录。"))!=QMessageBox::Yes)return;
        if(!editMembers(ids,add))QMessageBox::warning(this,tr("未更新名单"),tr("请检查所选完整 UUID、地址冲突、当前任务和目录权限。"));};
    connect(join,&QPushButton::clicked,page,[edit]{edit(true);});connect(remove,&QPushButton::clicked,page,[edit]{edit(false);});
    projectTable_=new QTableWidget(0,3,page);projectTable_->setObjectName("projectMembers");projectTable_->setHorizontalHeaderLabels({tr("完整 UUID"),tr("当前 IP"),tr("参与状态")});
    projectTable_->setSelectionBehavior(QAbstractItemView::SelectRows);projectTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);projectTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    auto* timer=new QTimer(page);connect(timer,&QTimer::timeout,this,[this]{bindPendingScans();updateProjectPanel();});timer->start(850);updateProjectPanel();
}
