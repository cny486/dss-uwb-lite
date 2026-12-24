#pragma once
#include "TunnelRoute.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSettings>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace tunnel_route {
namespace settings {

inline bool isStationKey(const QString& key)
{
    // A project keeps the full station identifier. Legacy workspaces can
    // also use six hexadecimal digits without a device prefix.
    static const QRegularExpression id("^(?:DSS-UWB-B-[0-9]{6}|[0-9A-Fa-f]{6})$");
    return id.match(key).hasMatch();
}

inline QString serial(const QString& key) { return key.right(6).toUpper(); }

// Always resolve a shorthand against the project. An unchanged saved
// identifier remains editable even when the device is no longer listed.
inline bool resolveStation(QString input, const QStringList& stations, const QString& saved,
                           QString& result, QString& error)
{
    input=input.trimmed().toUpper();
    result.clear();
    if (input.isEmpty()) return true;
    if (!saved.isEmpty() && saved.toUpper()==input) {
        result=saved;
        return true;
    }
    static const QRegularExpression shorthand("^[0-9A-F]{1,6}$");
    const bool shortForm=shorthand.match(input).hasMatch();
    for (const auto& key:stations) {
        if (!isStationKey(key)) continue;
        if (shortForm ? !serial(key).endsWith(input) : key.toUpper()!=input) continue;
        if (!result.isEmpty() && key!=result) {
            error=QStringLiteral("站号 %1 对应多个基站，请选完整 UUID。").arg(input);
            return false;
        }
        result=key;
    }
    if (!result.isEmpty()) return true;
    error=QStringLiteral("找不到基站 %1，请从工程列表选择。").arg(input);
    return false;
}

inline QString startKey(const Turn& t)
{
    if (!t.start.isEmpty()) return t.start;
    if (t.left.isEmpty()) return t.right;
    if (t.right.isEmpty()) return t.left;
    return serial(t.left)<serial(t.right) ? t.left : t.right;
}

inline QString validateWidths(QVector<WidthStep>& steps)
{
    std::sort(steps.begin(),steps.end(),[](const WidthStep& a,const WidthStep& b){
        return serial(a.start)<serial(b.start);
    });
    QString prev;
    for(const auto& step:std::as_const(steps)) {
        if(!isStationKey(step.start)) return QStringLiteral("请填写分段起始 UUID。");
        if(prev==serial(step.start)) return QStringLiteral("起始站 %1 重复。").arg(prev);
        prev=serial(step.start);
        if(!(step.width>0 && step.width<=500 && step.tolerance>=0 && step.tolerance<step.width))
            return QStringLiteral("%1 段宽度须在 0 到 500 m 之间且大于允许偏差。").arg(prev);
    }
    return {};
}

inline QJsonArray widthRecords(const QVector<WidthStep>& steps)
{
    QJsonArray records;
    for(const auto& step:steps)
        records.append(QJsonObject{{"start",step.start},{"width_m",step.width},{"tolerance_m",step.tolerance}});
    return records;
}

inline QVector<WidthStep> readWidths(const QJsonArray& records)
{
    QVector<WidthStep> steps;
    for(const auto& value:records) {
        const auto item=value.toObject();
        steps.append(WidthStep{item["start"].toString(),item["width_m"].toDouble(-1),item["tolerance_m"].toDouble(-1)});
    }
    return steps;
}

inline QString validate(Config& config)
{
    const auto widthIssue=validateWidths(config.widths);
    if(!widthIssue.isEmpty()) return widthIssue;
    if (config.widthEnabled && !(std::isfinite(config.width) && config.width>0 &&
        config.tolerance>=0 && config.tolerance<config.width))
        return QStringLiteral("有效宽度须大于 0，允许偏差须非负且小于有效宽度。");
    if (!std::isfinite(config.snap) || !std::isfinite(config.alert) ||
        config.snap<=0 || config.alert<=config.snap)
        return QStringLiteral("贴线偏差须大于 0，暂停阈值须大于贴线偏差。");
    for (auto& t:config.turns) {
        for (const auto& key:{t.start,t.left,t.right,t.exit})
            if (!key.isEmpty() && !isStationKey(key)) return QStringLiteral("无效的基站 UUID %1").arg(key);
        t.start=startKey(t);
        if (t.start.isEmpty()) return QStringLiteral("请填写起始站，或至少填写一侧首站。");
        if (!t.left.isEmpty() && serial(t.left)==serial(t.right))
            return QStringLiteral("左、右首站不能是同一台基站。");
        for (const auto& station:{t.start,t.left,t.right}) {
            if (station.isEmpty()) continue;
            if (serial(station)<serial(t.start))
                return QStringLiteral("左右首站不能早于起始站 %1。").arg(serial(t.start));
            if (!t.exit.isEmpty() && serial(station)>=serial(t.exit))
                return QStringLiteral("出弯站须在起始站和左右首站之后。");
        }
        if (t.direction < -1 || t.direction > 1) return QStringLiteral("转向无效。");
        if (t.centre && (!std::isfinite(t.centre->x()) || !std::isfinite(t.centre->y())))
            return QStringLiteral("请同时填写有效的 X、Y 坐标。");
        if (t.radius && (!std::isfinite(*t.radius) || *t.radius<=0))
            return QStringLiteral("转弯半径须大于 0。");
        if (t.angle && (!std::isfinite(*t.angle) || *t.angle<=0 || *t.angle>180))
            return QStringLiteral("角度须大于 0 且不超过 180°。");
    }
    std::stable_sort(config.turns.begin(),config.turns.end(),[](const auto& a,const auto& b) {
        return serial(a.start)<serial(b.start);
    });
    const Turn* previous=nullptr;
    for (const auto& t:std::as_const(config.turns)) {
        if (!t.enabled) continue;
        if (previous) {
            const auto start=serial(t.start);
            if (serial(previous->start)==start || serial(previous->exit)>start ||
                serial(previous->left)>=start || serial(previous->right)>=start)
                return QStringLiteral("拐点 %1 与 %2 的范围重叠，请核对起止站。")
                    .arg(serial(previous->start),start);
        }
        previous=&t;
    }
    return {};
}

// A UUID defines a boundary even when its station is temporarily offline.
// Report changed project membership without deleting or remapping configuration.
inline QStringList missingStations(const Config& config,const QStringList& members)
{
    QSet<QString> available;
    for (const auto& key:members) available.insert(serial(key));
    QStringList missing;
    for (const auto& t:config.turns) {
        if (!t.enabled) continue;
        for (const auto& key:{t.start,t.left,t.right,t.exit})
            if (!key.isEmpty() && !available.contains(serial(key))) missing.append(serial(key));
    }
    missing.removeDuplicates();
    return missing;
}

inline const QString configKey=QStringLiteral("route/config");

} // namespace settings

inline Config readConfig(const QJsonObject& root,Config legacy)
{
    if (root["version"].toInt()!=1 || !root["turns"].isArray() ||
        !root["detect"].isBool() || !root["pause"].isBool()) return legacy;
    Config cfg;
    cfg.previewPending=root["preview_pending"].toBool();
    cfg.widths=settings::readWidths(root["width_steps"].toArray());
    cfg.widthEnabled=root["width_enabled"].toBool();
    cfg.lineEnabled=root["line_enabled"].toBool();
    cfg.width=root["width_m"].toDouble(legacy.width);
    cfg.tolerance=root["width_tolerance_m"].toDouble();
    cfg.detect=root["detect"].toBool();
    cfg.pause=root["pause"].toBool();
    cfg.snap=root["snap"].toDouble();
    cfg.alert=root["alert"].toDouble();
    const auto invalid=std::numeric_limits<double>::quiet_NaN();
    for (const auto& item:root["turns"].toArray()) {
        const auto record=item.toObject();
        if (!record["enabled"].isBool() || !record["start"].isString() ||
            !record["exit"].isString() || !record["left"].isString() || !record["right"].isString())
            return {};
        Turn t;
        t.name=record["name"].toString();
        t.start=record["start"].toString();
        t.left=record["left"].toString();
        t.right=record["right"].toString();
        t.exit=record["exit"].toString();
        t.direction=record["direction"].toInt(2);
        t.enabled=record["enabled"].toBool();
        if (record.contains("x") || record.contains("y"))
            t.centre=QPointF(record["x"].toDouble(invalid),record["y"].toDouble(invalid));
        if (record.contains("radius")) t.radius=record["radius"].toDouble(invalid);
        if (record.contains("angle")) t.angle=record["angle"].toDouble(invalid);
        cfg.turns.append(t);
    }
    return settings::validate(cfg).isEmpty() ? cfg : Config{};
}

inline Config loadConfig(const QString& file)
{
    if(file.isEmpty())return {};
    QSettings ini(file,QSettings::IniFormat);
    Config legacy;
    legacy.width=ini.value("Fusion/width",0).toDouble();
    return readConfig(QJsonDocument::fromJson(ini.value(settings::configKey).toByteArray()).object(),legacy);
}

inline QByteArray configBytes(const Config& config)
{
    Config cfg=config;
    if (!settings::validate(cfg).isEmpty()) return {};
    QJsonArray turns;
    for (const auto& t:std::as_const(cfg.turns)) {
        QJsonObject record{{"name",t.name},{"start",t.start},{"left",t.left},{"right",t.right},
            {"exit",t.exit},{"direction",t.direction},{"enabled",t.enabled}};
        if (t.centre) {
            record["x"]=t.centre->x();
            record["y"]=t.centre->y();
        }
        if (t.radius) record["radius"]=*t.radius;
        if (t.angle) record["angle"]=*t.angle;
        turns.append(record);
    }
    QJsonObject root{{"version",1},{"detect",cfg.detect},{"pause",cfg.pause},
                      {"preview_pending",cfg.previewPending},{"width_enabled",cfg.widthEnabled},{"line_enabled",cfg.lineEnabled},
                      {"width_m",cfg.width},{"width_tolerance_m",cfg.tolerance},
                      {"snap",cfg.snap},{"alert",cfg.alert},{"turns",turns}};
    if(!cfg.widths.isEmpty()) root["width_steps"]=settings::widthRecords(cfg.widths);
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

inline bool saveConfig(const QString& file,const Config& config)
{
    const auto bytes=configBytes(config);
    if (file.isEmpty() || bytes.isEmpty()) return false;
    QSettings ini(file,QSettings::IniFormat);
    if (!ini.isWritable() || ini.status()!=QSettings::NoError) return false;
    ini.setValue(settings::configKey,bytes);
    ini.sync();
    return ini.status()==QSettings::NoError;
}

} // namespace tunnel_route
