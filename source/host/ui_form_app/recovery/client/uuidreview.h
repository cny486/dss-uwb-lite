#pragma once
#include "deviceqrparser.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>

namespace UuidReview {
inline QString fullUuid(const QString &raw) {
    const auto parsed=parseDeviceQrCode(raw);
    return parsed.isValid() && parsed.uuidDisplay.size()>6 ? parsed.uuidDisplay.trimmed().toUpper() : QString();
}
inline QJsonObject compare(const QJsonArray &online,const QList<QJsonObject> &events,QString *error) {
    QMap<QString,QString> live,scanned;int unresolved=0;
    for(const auto &v:online) {
        const QString raw=v.toObject().value("uuid").toString(),key=fullUuid(raw);
        if(key.isEmpty()) {*error=QStringLiteral("在线设备缺少有效完整 UUID，无法得出复核结论");return {};}
        live.insert(key,raw.trimmed());
    }
    for(const auto &e:events) {
        // These are actual durable scan events, never the task's device list.
        const QString raw=e.value("uuid").toString();
        QString key=fullUuid(raw),display=raw.trimmed();
        if(key.isEmpty()) {
            if(e.value("localStatus").toString()=="confirmed" && e.value("outcome").toString()!="conflict") {
                display=e.value("resolvedUuid").toString();key=fullUuid(display);
                if(parseDeviceQrCode(display).uuidSuffix!=e.value("uuid6").toString()) key.clear();
            }
            if(key.isEmpty()) {++unresolved;continue;}
        }
        scanned.insert(key,display);
    }
    QJsonArray missing,offline;int matched=0;
    for(auto it=live.begin();it!=live.end();++it) {
        if(scanned.contains(it.key())) ++matched;
        else missing.append(QJsonObject{{"uuid",it.value()},{"status",QStringLiteral("漏扫")}});
    }
    for(auto it=scanned.begin();it!=scanned.end();++it)
        if(!live.contains(it.key())) offline.append(QJsonObject{{"uuid",it.value()},{"status",QStringLiteral("已扫码，当前不在线")}});
    // A later full scan may cover every live identity independently. Short codes
    // never remove a missing device; they cannot establish a successful review.
    if(unresolved>0 && !missing.isEmpty()) {
        *error=QStringLiteral("本任务有 %1 条短码 / 冲突记录无法确认完整身份，尚不能判定漏扫；请补扫完整 UUID 后复核").arg(unresolved);return {};
    }
    return {{"onlineCount",live.size()},{"matchedCount",matched},{"missingCount",missing.size()},{"missing",missing},{"offline",offline},{"unresolvedCount",unresolved}};
}
}
