#pragma once
#include <QDir>
#include <QSettings>
#include <QTemporaryDir>
#include <QRegularExpression>

namespace free_workspace {
// Only recognized free-workspace records are staged. Never recurse through user directories.
inline bool reset(const QString& root,QString& error) {
    const QDir base(root);
    const auto safe=[](const QFileInfo& f){return !f.isSymLink() && !f.isJunction();};
    const auto reject=[&](QString path){error=QObject::tr("无法安全重置，请检查文件占用和目录权限。\n%1").arg(path);return false;};
    if(!base.exists() || !safe(QFileInfo(root)) || base.exists("project.json"))return reject(root);
    for(const auto sub:{"config","devices","01_raw_data","03_processed_data","04_figures","logs","logs/debug"}) {
        QFileInfo f(base.filePath(sub));
        if(!safe(f) || (f.exists() && (!f.isDir() || QDir(f.filePath()).exists("project.json"))))return reject(f.filePath());
    }
    const auto ini=base.filePath("config/workspace.ini");
    if(!safe(QFileInfo(ini)))return reject(ini);
    QSettings settings(ini,QSettings::IniFormat);
    settings.sync();
    if(settings.status()!=QSettings::NoError || !settings.isWritable() || settings.contains("projectId"))return reject(ini);
    QStringList files;
    auto collect=[&](const QString& dir,const QString& pattern){
        const QRegularExpression re(QRegularExpression::anchoredPattern(pattern));
        for(const auto& f:QDir(base.filePath(dir)).entryInfoList(QDir::Files|QDir::Hidden|QDir::System)){
            if(!re.match(f.fileName()).hasMatch())continue;
            if(!safe(f) || !f.isFile() || !f.isWritable())return reject(f.filePath());
            files<<f.filePath();
        }
        return true;
    };
    if(!collect(".",R"(history_\d{8}_\d{6}_\d{3}(_supplementary(_\d+)?)?\.csv)") ||
       !collect("01_raw_data",R"(range_events\.jsonl|uwb_ranges\.csv)") ||
       !collect("03_processed_data",R"(coordinates_\d{8}_\d{6}_\d{3}\.json|uwb_coordinate(s|_metrics)\.csv|joint-(last|[0-9a-f]{32})\.json)") ||
       !collect("04_figures",R"(uwb_(coordinate_reconstruction|view)_latest\.png)") ||
       !collect("logs",R"(operations\.log)"))return false;
    const QRegularExpression stamp(R"(^\d{8}_\d{6}_\d{3}-[0-9a-f]{8}$)");
    for(const auto& f:QDir(base.filePath("logs/debug")).entryInfoList(QDir::Dirs|QDir::NoDotAndDotDot)) {
        if(!stamp.match(f.fileName()).hasMatch())continue;
        if(!safe(f) || QDir(f.filePath()).exists("project.json"))return reject(f.filePath());
        if(!collect(base.relativeFilePath(f.filePath()),R"(positioning\.jsonl)"))return false;
        for(const auto sub:{"ui","backend","uwb_range"}){
            QFileInfo d(QDir(f.filePath()).filePath(sub));
            if(!safe(d) || QDir(d.filePath()).exists("project.json"))return reject(d.filePath());
            if(!collect(base.relativeFilePath(d.filePath()),R"(.+\.(log|txt))"))return false;
        }
    }
    QTemporaryDir stage(base.filePath(".reset-XXXXXX"));
    if(!stage.isValid())return reject(root);
    stage.setAutoRemove(false);
    int moved=0;
    auto undo=[&](const QString& path){
        bool ok=true;
        while(moved>0){
            --moved;
            if(!QFile::rename(stage.filePath(QString::number(moved)),files[moved]))ok=false;
        }
        reject(path);
        if(ok)stage.remove();
        else error+=QObject::tr("\n部分文件恢复失败，已保留在 %1").arg(stage.path());
        return false;
    };
    for(const auto& file:files){
        if(!QFile::rename(file,stage.filePath(QString::number(moved))))return undo(file);
        ++moved;
    }
    QVariantMap prior;
    for(const auto& k:settings.allKeys()) {
        if(!k.startsWith("devices/") && !k.startsWith("Fusion/") && !k.startsWith("fusion/") &&
           !k.startsWith("section/") && !k.startsWith("route/"))continue;
        prior[k]=settings.value(k);
        settings.remove(k);
    }
    settings.setValue("initialized",true);
    settings.sync();
    if(settings.status()!=QSettings::NoError){
        for(auto it=prior.cbegin();it!=prior.cend();++it)settings.setValue(it.key(),it.value());
        settings.sync();
        return undo(ini);
    }
    if(!stage.remove())error=QObject::tr("工作区已重置，以下临时目录仍有文件未能删除。\n%1").arg(stage.path());
    return true;
}
}
