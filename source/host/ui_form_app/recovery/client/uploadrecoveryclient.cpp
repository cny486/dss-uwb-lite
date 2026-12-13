#include "uploadrecoveryclient.h"
#include "deviceqrparser.h"
#include "uuidreview.h"
#include <QLocalSocket>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QStandardPaths>
#include <QSaveFile>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QDateTime>
#include <QUuid>
#include <QRegularExpression>
#include <QSet>
#include <cmath>
#include <memory>
#include <algorithm>

namespace {
bool sameTask(const QJsonObject &a,const QJsonObject &b) {
    return !a.value("projectId").toString().isEmpty() && a.value("projectId")==b.value("projectId") && a.value("taskId")==b.value("taskId");
}
bool revision(const QJsonValue &v) { return v.isDouble() && std::isfinite(v.toDouble()) && v.toDouble()>=1 && v.toDouble()<=9007199254740991.0 && std::floor(v.toDouble())==v.toDouble(); }
bool identity(const QJsonObject &o) { return !o.value("projectId").toString().isEmpty() && o.value("projectId").toString().size()<=128 && !o.value("taskId").toString().isEmpty() && o.value("taskId").toString().size()<=128 && revision(o.value("revision")); }
bool supported(const QJsonObject &o) { return o.value("protocol").isDouble() && o.value("protocol").toDouble()==1 && o.value("capability").toString()=="upload_recovery_v1"; }
QString now() { return QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs); }
bool saveJson(const QString &path,const QJsonObject &o,QString *error) {
    if(!QDir().mkpath(QFileInfo(path).absolutePath())) { *error=QStringLiteral("无法创建本地核对记录目录"); return false; }
    QSaveFile f(path);const auto bytes=QJsonDocument(o).toJson(QJsonDocument::Compact);
    if(!f.open(QIODevice::WriteOnly) || f.write(bytes)!=bytes.size() || !f.commit()) { *error=f.errorString();return false; }return true;
}
}
QString UploadRecoveryClient::storageRoot() { return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)+"/upload_recovery"; }
bool UploadRecoveryClient::saveEvent(const QJsonObject &e,QString *error) {
    static const QRegularExpression id("^[a-fA-F0-9-]{36}$");
    if(!id.match(e.value("eventId").toString()).hasMatch() || !identity(e)) { *error=QStringLiteral("核对事件身份无效");return false; }
    return saveJson(storageRoot()+"/events/"+e.value("eventId").toString()+".json",e,error);
}
QList<QJsonObject> UploadRecoveryClient::records(const QJsonObject &ctx) {
    QList<QJsonObject> out;const QDir dir(storageRoot()+"/events");
    for(const auto &name:dir.entryList({"*.json"},QDir::Files,QDir::Time)) {
        QFile f(dir.filePath(name));if(!f.open(QIODevice::ReadOnly) || f.size()>65536)continue;
        auto o=QJsonDocument::fromJson(f.readAll()).object();
        if(identity(o) && sameTask(o,ctx) && o.value("eventId").toString()+".json"==name)out.append(o);
    }return out;
}
bool UploadRecoveryClient::validateSnapshot(const QJsonObject &o,QString *error) {
    const auto reject=[&](const QString &s){*error=s;return false;};
    if(!supported(o) || !identity(o) || !o.value("devices").isArray() || !o.value("checkReady").isBool()) return reject(QStringLiteral("上传清单协议或任务信息不完整"));
    auto arr=o.value("devices").toArray();if(arr.size()>20000)return reject(QStringLiteral("上传清单设备过多"));
    QSet<QString> fulls;
    for(const auto &v:arr) {
        auto d=v.toObject();const QString full=d.value("uuid").toString(),suffix=d.value("uuid6").toString();auto qr=parseDeviceQrCode(full);
        if(!qr.isValid() || full.size()<=6 || full.size()>512 || qr.uuidSuffix!=suffix || fulls.contains(full.toUpper()))return reject(QStringLiteral("上传清单包含无效或重复完整 UUID"));
        fulls.insert(full.toUpper());
        for(const char *key:{"complete","archived","integrityVerified"})if(!d.value(key).isBool())return reject(QStringLiteral("上传清单缺少明确的完成及归档确认"));
        if(d.value("complete").toBool() && d.value("archived").toBool() && d.value("integrityVerified").toBool()) {
            if(d.value("completionId").toString().isEmpty() || d.value("completionId").toString().size()>128)return reject(QStringLiteral("完成设备缺少完成证据版本"));
            const auto files=d.value("files").toArray();if(files.isEmpty())return reject(QStringLiteral("完成设备没有原始文件证据"));
            for(const auto &f:files) {auto file=f.toObject();if(file.value("path").toString().isEmpty() || file.value("path").toString().size()>4096 || !file.value("bytes").isDouble() || !std::isfinite(file.value("bytes").toDouble()) || file.value("bytes").toDouble()<0 || std::floor(file.value("bytes").toDouble())!=file.value("bytes").toDouble())return reject(QStringLiteral("原始文件信息无效"));}
        }
    }return true;
}
QString UploadRecoveryClient::classify(const QJsonObject &o,const QString &suffix,const QString &full) {
    QJsonObject match;int count=0;
    for(const auto &v:o.value("devices").toArray()) {auto d=v.toObject();if(d.value("uuid6").toString()==suffix){match=d;++count;}}
    if(count==0)return "unknown";
    if(count!=1)return "conflict";
    if(full.size()>6 && match.value("uuid").toString().compare(full,Qt::CaseInsensitive)!=0)return "conflict";
    if(match.value("complete").toBool() && match.value("archived").toBool() && match.value("integrityVerified").toBool())return "pass";
    if(match.value("uploadStatus").toString()=="transferring" || match.value("uploadStatus").toString()=="starting")return "uploading";
    return "needs_retry";
}
UploadRecoveryClient::UploadRecoveryClient(QObject *p,QString name):QObject(p),serverName_(name.isEmpty()?QStringLiteral("dss1220_project_registration_v1"):name) {
    poll_.setInterval(1000);connect(&poll_,&QTimer::timeout,this,&UploadRecoveryClient::refresh);
    QFile cache(storageRoot()+"/current.json");QString error;
    if(cache.open(QIODevice::ReadOnly) && cache.size()<=4*1024*1024) {auto o=QJsonDocument::fromJson(cache.readAll()).object();if(validateSnapshot(o,&error))snapshot_=o;}
}
void UploadRecoveryClient::setActive(bool active) { if(active){poll_.start();refresh();}else{poll_.stop();pause();} }
void UploadRecoveryClient::pause() {armed_=false;queue_.clear();emit changed();}
void UploadRecoveryClient::unavailable(const QString &reason) {available_=false;armed_=false;queue_.clear();emit status(reason);emit changed();}
void UploadRecoveryClient::request(QJsonObject o,std::function<void(QJsonObject,QString)> cb,int timeoutMs) {
    o.insert("protocol",1);auto *socket=new QLocalSocket(this);auto *timeout=new QTimer(socket);timeout->setSingleShot(true);
    auto done=std::make_shared<bool>(false);auto buffer=std::make_shared<QByteArray>();
    auto finish=[socket,timeout,done,cb](QJsonObject reply,QString error){if(*done)return;*done=true;timeout->stop();socket->abort();socket->deleteLater();cb(reply,error);};
    connect(timeout,&QTimer::timeout,this,[finish]{finish({},QStringLiteral("1220 通信超时；核对结果未确认"));});
    connect(socket,&QLocalSocket::errorOccurred,this,[finish](QLocalSocket::LocalSocketError){finish({},QStringLiteral("无法连接 1220 工程服务；缓存仅供查看，暂停放行"));});
    connect(socket,&QLocalSocket::disconnected,this,[finish,done]{if(!*done)finish({},QStringLiteral("1220 连接中断；核对结果未确认"));});
    connect(socket,&QLocalSocket::connected,this,[socket,o,finish]{auto bytes=QJsonDocument(o).toJson(QJsonDocument::Compact)+'\n';if(bytes.size()>65536 || socket->write(bytes)!=bytes.size())finish({},QStringLiteral("核对请求无法发送"));});
    connect(socket,&QLocalSocket::readyRead,this,[socket,buffer,finish]{buffer->append(socket->readAll());if(buffer->size()>4*1024*1024){finish({},QStringLiteral("1220 上传清单响应过大"));return;}int end=buffer->indexOf('\n');if(end<0)return;QJsonParseError err;auto doc=QJsonDocument::fromJson(buffer->left(end),&err);if(err.error!=QJsonParseError::NoError || !doc.isObject()){finish({},QStringLiteral("1220 返回无效数据"));return;}finish(doc.object(),{});});
    timeout->start(timeoutMs);socket->connectToServer(serverName_);
}
void UploadRecoveryClient::refresh() {
    if(refreshing_)return;
    refreshing_=true;const quint64 generation=++refreshGeneration_;
    request({{"type","upload_check_context"}},[this,generation](QJsonObject ctx,QString err){
        if(!err.isEmpty()){refreshing_=false;unavailable(err);return;}
        if(!supported(ctx)){refreshing_=false;unavailable(QStringLiteral("当前 1220 尚未提供上传回收核对接口，暂不能核对"));return;}
        if(!ctx.value("ok").toBool() || !identity(ctx)){refreshing_=false;unavailable(ctx.value("reason").toString(QStringLiteral("请先在 1220 选择工程并生成扫码核对清单")));return;}
        if(sameTask(ctx,snapshot_) && ctx.value("revision")==snapshot_.value("revision") && available_){refreshing_=false;return;}
        fetchPage(ctx,0,ctx,generation);
    });
}
void UploadRecoveryClient::fetchPage(const QJsonObject &ctx,int offset,QJsonObject all,quint64 generation) {
    request({{"type","upload_check_snapshot"},{"projectId",ctx.value("projectId")},{"taskId",ctx.value("taskId")},{"revision",ctx.value("revision")},{"offset",offset},{"limit",256}},[this,ctx,offset,all,generation](QJsonObject page,QString err) mutable {
        if(generation!=refreshGeneration_){refreshing_=false;return;}
        if(!err.isEmpty() || !supported(page) || !page.value("ok").toBool() || !sameTask(ctx,page) || page.value("revision")!=ctx.value("revision") || page.value("offset").toInt(-1)!=offset || !page.value("devices").isArray() || !page.value("hasMore").isBool()) {refreshing_=false;unavailable(err.isEmpty()?QStringLiteral("上传清单版本变化或响应不完整，正在重新同步"):err);return;}
        auto devices=all.value("devices").toArray(),chunk=page.value("devices").toArray();if(chunk.size()>256 || devices.size()+chunk.size()>20000 || (page.value("hasMore").toBool() && chunk.isEmpty())) {refreshing_=false;unavailable(QStringLiteral("上传清单分页无效"));return;}
        for(const auto &d:chunk)devices.append(d);
        all.insert("devices",devices);
        if(page.value("hasMore").toBool()){fetchPage(ctx,devices.size(),all,generation);return;}
        refreshing_=false;QString error;all.insert("syncedAt",now());
        if(QJsonDocument(all).toJson(QJsonDocument::Compact).size()>4*1024*1024){unavailable(QStringLiteral("完整上传清单超过缓存大小限制"));return;}
        if(!validateSnapshot(all,&error) || !saveJson(storageRoot()+"/current.json",all,&error)){unavailable(QStringLiteral("清单校验/保存失败：")+error);return;}
        const bool changedTask=!snapshot_.isEmpty() && !sameTask(snapshot_,all);
        if(changedTask){armed_=false;queue_.clear();reviewResult_={};reviewError_=QStringLiteral("任务已切换，请重新复核");}
        snapshot_=all;available_=snapshot_.value("checkReady").toBool();
        if(!available_)armed_=false;
        emit status(changedTask?QStringLiteral("工程或任务已切换，请确认后重新开始核对"):(available_?QStringLiteral("清单同步完成，可以开始核对"):QStringLiteral("本轮尚未生成核对快照，请在 1220 完成上传等待及归档")));emit changed();pump();
    });
}
void UploadRecoveryClient::begin() {
    if(!available_){emit status(QStringLiteral("清单尚不可核对，请先同步 1220"));return;}armed_=true;
    QSet<QString> ids;ids.insert(submittingId_);for(const auto &e:queue_)ids.insert(e.value("eventId").toString());
    auto saved=records(snapshot_);
    std::stable_sort(saved.begin(),saved.end(),[](const QJsonObject &a,const QJsonObject &b){return a.value("scannedAt").toString()<b.value("scannedAt").toString();});
    for(const auto &e:saved)if(e.value("localStatus").toString()=="pending" && queue_.size()<32 && !ids.contains(e.value("eventId").toString())){queue_.enqueue(e);ids.insert(e.value("eventId").toString());}
    emit changed();pump();
}
void UploadRecoveryClient::scan(const QString &raw) {
    if(!available_ || !armed_){emit status(QStringLiteral("请先同步清单并点击开始核对"));return;}
    if(queue_.size()>=32){emit status(QStringLiteral("待处理扫码已满，请稍后再扫"));return;}
    const auto qr=parseDeviceQrCode(raw);if(!qr.isValid()){emit status(QStringLiteral("二维码无法识别，请重扫"));return;}
    QJsonObject e{{"type","upload_check_submit"},{"eventId",QUuid::createUuid().toString(QUuid::WithoutBraces)},{"projectId",snapshot_.value("projectId")},{"taskId",snapshot_.value("taskId")},{"revision",snapshot_.value("revision")},{"uuid6",qr.uuidSuffix},{"uuid",qr.uuidDisplay},{"scannedAt",now()},{"localStatus","pending"}};
    e.insert("localCandidate",classify(snapshot_,qr.uuidSuffix,qr.uuidDisplay));
    if(e.value("localCandidate").toString()!="conflict")for(const auto &v:snapshot_.value("devices").toArray()){auto d=v.toObject();if(d.value("uuid6").toString()==qr.uuidSuffix){e.insert("resolvedUuid",d.value("uuid"));e.insert("completionId",d.value("completionId"));break;}}
    QString error;if(!saveEvent(e,&error)){emit status(QStringLiteral("记录保存失败，暂不能确认回收：")+error);return;}
    if(!reviewResult_.isEmpty()) reviewResult_.insert("stale",true);
    emit changed();
    queue_.enqueue(e);pump();
}
void UploadRecoveryClient::pump() {
    if(submitting_ || !available_ || !armed_ || queue_.isEmpty())return;
    auto e=queue_.dequeue();
    if(!sameTask(e,snapshot_)){pause();emit status(QStringLiteral("扫码原任务已切换，原事件保留，暂停核对"));return;}
    // Retries keep the same request and original revision so server-side dedup remains safe.
    e.insert("expectedRevision",e.value("revision"));QString error;
    if(!saveEvent(e,&error)){unavailable(QStringLiteral("待确认事件保存失败：")+error);return;}
    submitting_=true;submittingId_=e.value("eventId").toString();request(e,[this,e](QJsonObject reply,QString err) mutable {
        submitting_=false;submittingId_.clear();
        if(!err.isEmpty()){unavailable(err+QStringLiteral("；事件已保留，恢复后点击开始核对以确认原事件"));return;}
        const QString outcome=reply.value("outcome").toString();
        if(supported(reply) && !reply.value("ok").toBool() && reply.value("reasonCode").toString()=="revision_changed" && reply.value("eventId")==e.value("eventId") && sameTask(e,reply)){
            e.insert("localStatus","rejected");e.insert("message",QStringLiteral("清单已变化，请同步后重新扫码"));QString error;if(!saveEvent(e,&error)){unavailable(QStringLiteral("版本拒绝记录保存失败：")+error);return;}pause();emit status(e.value("message").toString());refresh();return;
        }
        if(!supported(reply) || !reply.value("ok").toBool() || !reply.value("persisted").toBool() || reply.value("eventId")!=e.value("eventId") || !sameTask(e,reply) || reply.value("uuid6")!=e.value("uuid6") || reply.value("revision")!=e.value("revision") || !QStringList{"pass","needs_retry","unknown","conflict","uploading"}.contains(outcome)) {
            unavailable(reply.value("reason").toString(QStringLiteral("核对回执未确认或清单版本变化，原事件保留")));refresh();return;
        }
        if(outcome=="pass" && (e.value("localCandidate").toString()!="pass" || e.value("completionId").toString().isEmpty() || reply.value("completionId")!=e.value("completionId") || reply.value("resolvedUuid").toString().compare(e.value("resolvedUuid").toString(),Qt::CaseInsensitive)!=0)) {unavailable(QStringLiteral("1220 放行结果与完整上传证据不一致，暂停核对"));return;}
        e.insert("outcome",outcome);e.insert("repeated",reply.value("repeated").toBool());e.insert("message",reply.value("message"));e.insert("confirmedAt",now());e.insert("localStatus","confirmed");
        if(outcome!="conflict" && !UuidReview::fullUuid(reply.value("resolvedUuid").toString()).isEmpty())
            e.insert("resolvedUuid",reply.value("resolvedUuid"));
        QString error;if(!saveEvent(e,&error)){unavailable(QStringLiteral("结果保存失败，暂不能确认回收；原事件保留：")+error);return;}
        if(sameTask(e,snapshot_))emit result(e);else emit status(QStringLiteral("原任务核对结果已保存；当前任务不同，请重新开始"));
        emit changed();pump();
    });
}

void UploadRecoveryClient::review() {
    if(reviewing_) return;
    reviewResult_={};reviewError_.clear();
    if(snapshot_.isEmpty()) {reviewError_=QStringLiteral("请先同步当前任务，不能用任务设备清单代替扫码记录");emit changed();return;}
    reviewing_=true;emit changed();const auto ctx=snapshot_;
    request({{"type","uuid_review_begin"},{"projectId",ctx.value("projectId")},{"taskId",ctx.value("taskId")}},
        [this,ctx](QJsonObject response,QString error){
            if(!error.isEmpty() || !response.value("ok").toBool()) {
                QString reason=response.value("reason").toString();
                if(reason.isEmpty() || reason=="unknown_request") reason=QStringLiteral("1220 尚未提供在线设备复核接口，请更新 1220；未得出复核结论");
                finishReview(ctx,{},error.isEmpty()?reason:error);return;
            }
            if(!sameTask(ctx,response) || response.value("capability").toString()!="uuid_online_review_v1"
                || !response.value("complete").isBool() || !response.value("complete").toBool()
                || response.value("snapshotId").toString().isEmpty() || !response.value("total").isDouble()
                || response.value("total").toDouble()<0 || response.value("total").toDouble()>20000
                || std::floor(response.value("total").toDouble())!=response.value("total").toDouble()) {
                finishReview(ctx,{},QStringLiteral("在线列表的完整快照信息缺失，不能确认是否漏扫"));return;
            }
            reviewPage(ctx,response,0,{});
        },12000);
}
void UploadRecoveryClient::reviewPage(const QJsonObject &ctx,const QJsonObject &meta,int offset,QJsonArray all) {
    request({{"type","uuid_review_page"},{"projectId",ctx.value("projectId")},{"taskId",ctx.value("taskId")},
             {"snapshotId",meta.value("snapshotId")},{"offset",offset},{"limit",256}},
        [this,ctx,meta,offset,all](QJsonObject page,QString error) mutable {
            const auto chunk=page.value("devices").toArray();
            if(!error.isEmpty() || !page.value("ok").toBool() || !sameTask(ctx,page)
                || page.value("snapshotId")!=meta.value("snapshotId") || page.value("total")!=meta.value("total")
                || !page.value("offset").isDouble() || page.value("offset").toDouble()!=offset || !page.value("devices").isArray()
                || !page.value("hasMore").isBool() || chunk.size()>256
                || all.size()+chunk.size()>meta.value("total").toInt()
                || page.value("hasMore").toBool()!=(all.size()+chunk.size()<meta.value("total").toInt())
                || (page.value("hasMore").toBool() && chunk.isEmpty())) {
                finishReview(ctx,{},error.isEmpty()?page.value("reason").toString(QStringLiteral("在线列表分页缺失、任务变化或快照不一致，未得出复核结论")):error);return;
            }
            for(const auto &d:chunk) all.append(d);
            if(page.value("hasMore").toBool()) {reviewPage(ctx,meta,all.size(),all);return;}
            finishReview(ctx,all,{});
        });
}
void UploadRecoveryClient::finishReview(const QJsonObject &ctx,const QJsonArray &online,const QString &failure) {
    QString error=failure;QList<QJsonObject> events;
    if(!sameTask(ctx,snapshot_)) error=QStringLiteral("复核期间任务已切换，请重新复核");
    if(error.isEmpty()) {
        const QDir dir(storageRoot()+"/events");
        const QFileInfo info(dir.absolutePath());
        if(info.exists() && (!info.isDir() || !dir.isReadable())) error=QStringLiteral("扫码记录目录不可读，未得出复核结论");
        for(const auto &name:dir.entryList({"*.json"},QDir::Files)) {
            if(!error.isEmpty()) break;
            QFile file(dir.filePath(name));QJsonParseError parse;
            if(!file.open(QIODevice::ReadOnly) || file.size()>65536) {error=QStringLiteral("扫码记录无法完整读取，未得出复核结论");break;}
            const auto doc=QJsonDocument::fromJson(file.readAll(),&parse);const auto e=doc.object();
            const auto qr=parseDeviceQrCode(e.value("uuid").toString());
            if(parse.error!=QJsonParseError::NoError || !identity(e) || e.value("eventId").toString()+".json"!=name
                || !qr.isValid() || qr.uuidSuffix!=e.value("uuid6").toString()
                || !QStringList{"pending","confirmed","rejected"}.contains(e.value("localStatus").toString())) {
                error=QStringLiteral("扫码记录损坏或任务信息不完整，未得出复核结论");break;
            }
            if(sameTask(ctx,e)) events.append(e);
        }
    }
    if(error.isEmpty()) reviewResult_=UuidReview::compare(online,events,&error);
    reviewing_=false;reviewError_=error;
    if(error.isEmpty()) {
        reviewResult_.insert("reviewedAt",QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"));
        reviewResult_.insert("projectId",ctx.value("projectId"));reviewResult_.insert("taskId",ctx.value("taskId"));
    } else reviewResult_={};
    emit changed();
}
