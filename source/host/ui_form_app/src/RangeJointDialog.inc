#include "RangeJoint.h"
#include "RangePanel.h"
#include <QSaveFile>
#include <QProgressDialog>
#include <QCryptographicHash>

namespace {
using namespace range_joint;
QJsonObject jointRead(QString path){
    QFile file(path);
    if(!file.open(QIODevice::ReadOnly))return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}
bool jointSave(QString path,QJsonObject obj){
    QSaveFile f(path);auto data=QJsonDocument(obj).toJson(QJsonDocument::Compact);
    return f.open(QIODevice::WriteOnly) && f.write(data)==data.size() && f.commit();
}
QString jointId(const QJsonArray& entries){
    return QCryptographicHash::hash(QJsonDocument(entries).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex();
}
template<class Devices>
QJsonObject jointState(const Devices& devices){
    QJsonObject state;
    for(auto i=devices.begin();i!=devices.end();++i){
        auto d=i.value();
        state[i.key()]=QJsonObject{{"x",d.position.x()},{"y",d.position.y()},{"z",d.height},{"time",d.fixedAtMs},
            {"role",int(d.role)},{"confirmed",d.confirmed},{"survey",d.survey},{"live",d.liveSurvey},
            {"refs",QJsonArray::fromStringList(d.references)},{"batch",d.optimizationBatch},
            {"h",d.history.batch},{"hx",d.history.position.x()},{"hy",d.history.position.y()},
            {"r",d.remeasured.batch},{"rx",d.remeasured.position.x()},{"ry",d.remeasured.position.y()}};
    }
    return state;
}
struct CompareMap:QWidget {
    Input in;
    Comparison fits;
    CompareMap(Input a,Comparison b):in(a),fits(b){setMinimumHeight(196);}
    void paintEvent(QPaintEvent*) override{
        QPainter p(this);p.setRenderHint(QPainter::Antialiasing);
        p.drawText(6,18,tr("黑 · 固定站    灰 · 原坐标    蓝 · 固定补偿    绿 · 联合结果    红 · 超限测距"));
        double l=1e9,r=-1e9,t=1e9,b=-1e9;
        for(auto map:{in.points,fits.fixed.points,fits.joint.points})for(auto v:map){
            l=std::min(l,v.x());r=std::max(r,v.x());t=std::min(t,v.y());b=std::max(b,v.y());
        }
        auto pt=[&](QPointF v){
            double k=std::min((width()-84)/std::max(.1,r-l),(height()-76)/std::max(.1,b-t));
            return QPointF(width()*.5+(v.x()-(l+r)*.5)*k,height()*.5+10-(v.y()-(t+b)*.5)*k);
        };
        auto& f=fits.joint.ok()?fits.joint:fits.fixed;
        for(int i=0;i<in.edges.size();++i){
            auto e=in.edges[i];
            p.setPen(std::abs(f.errors[i])>in.limit?QColor("#d04a39"):QColor("#c2cbd4"));
            p.drawLine(pt(f.points[e.a]),pt(f.points[e.b]));
        }
        for(auto id:in.points.keys()){
            auto v=pt(f.points[id]);
            p.setPen(Qt::darkGray);p.drawLine(pt(in.points[id]),v);
            auto dot=[&](QPointF x,QColor c,int s){p.setPen(Qt::NoPen);p.setBrush(c);p.drawEllipse(pt(x),s,s);};
            dot(in.points[id],Qt::gray,6);dot(fits.fixed.points[id],"#1677c2",5);
            if(fits.joint.ok())dot(f.points[id],"#1c9b64",3);
            if(in.controls.contains(id))dot(f.points[id],Qt::black,5);
            p.setPen(palette().text().color());p.drawText(v+QPointF(-19,-8),id.right(6));
        }
    }
};
}

void AppWindow::showJointNetwork(){
    if(projectBusy()){tunnelStatus_->setText(tr("请先停止测距、跟踪和标定。"));return;}
    QDialog menu(this);menu.setWindowTitle(tr("整网联合优化"));
    QVBoxLayout box(&menu);
    box.addWidget(new QLabel(tr("通道 4 · %1 · 初始站和高度固定").arg(tunnel_forced::load(workSettings()).enabled?tr("强制隧道"):tr("自由推进"))));
    auto button=[&](QString title,int result){
        auto b=new QPushButton(title);box.addWidget(b);
        connect(b,&QPushButton::clicked,&menu,[&,result]{menu.done(result);});return b;
    };
    button(tr("使用当前工程的原始测距重算"),1);
    button(tr("重新测距后联合优化"),2);
    const auto file=workRoot()+"/03_processed_data/joint-last.json";
    button(tr("恢复上次优化前的坐标和补偿"),3)->setEnabled(QFileInfo::exists(file));
    button(tr("取消"),0);
    int action=menu.exec();
    if(!action || projectBusy())return;
    if(!projectRoot_.isEmpty() && (!sock_ || sock_->state()!=QAbstractSocket::ConnectedState)){
        auto snapshot=jointRead(workRoot()+"/config/calibration.json");
        if(QCryptographicHash::hash(QJsonDocument(snapshot).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex()!=
            QSettings(workSettings(),QSettings::IniFormat).value("snapshotVersion").toByteArray()){
            QMessageBox::warning(this,tr("整网优化"),tr("离线标定版本不一致，请重新同步。"));return;
        }
        appliedCalibration_=snapshot["entries"].toArray();
    }
    if(action==2){optimizeTunnelNetwork(true,true);return;}
    QScopedValueRollback<bool> guard(tunnelMeasuring_,true);
    const auto old=tunnelDevices_;
    if(action==1){
        if(!runRangeFit(false,old))tunnelDevices_=old;
    }else{
        auto record=jointRead(file);
        auto state=record["before"].toObject();
        if(state.isEmpty() || record["project"].toString()!=projectId_ ||
           record["after"].toObject()!=jointState(tunnelDevices_) ||
           record["version"].toString()!=jointId(appliedCalibration_) ||
           record["forced"].toString()!=QString::fromUtf8(tunnel_forced::encode(tunnel_forced::load(workSettings()))) ||
           record["route"].toString()!=QString::fromUtf8(QSettings(workSettings(),QSettings::IniFormat).value(tunnel_route::settings::configKey).toByteArray())){
            QMessageBox::warning(this,tr("恢复"),tr("布设、工程或标定已经变化，不能覆盖当前结果。"));return;
        }
        if(QMessageBox::question(this,tr("恢复"),tr("恢复上次整网优化前的坐标、测距记录和补偿参数？"))!=QMessageBox::Yes)return;
        auto prev=record["old_model"].toString(),current=record["new_model"].toString();
        try{Model::decode(prev.toStdString());Model::decode(current.toStdString());}
        catch(const std::exception&){QMessageBox::warning(this,tr("恢复"),tr("恢复记录中的参数已损坏。"));return;}
        if(prev!=current && !setRangeModel(4,prev)){
            QMessageBox::warning(this,tr("恢复"),tr("补偿恢复失败，请检查后端连接并重新同步。"));return;
        }
        for(auto it=state.begin();it!=state.end();++it){
            auto v=it.value().toObject();auto& d=tunnelDevices_[it.key()];
            d.position={v["x"].toDouble(),v["y"].toDouble()};d.fixedAtMs=v["time"].toInteger();
            d.confirmed=v["confirmed"].toBool();d.survey=v["survey"].toObject();d.liveSurvey=v["live"].toObject();
            d.references.clear();for(auto ref:v["refs"].toArray())d.references<<ref.toString();
            d.optimizationBatch=v["batch"].toString();
            d.history={v["h"].toString(),{v["hx"].toDouble(),v["hy"].toDouble()}};
            d.remeasured={v["r"].toString(),{v["rx"].toDouble(),v["ry"].toDouble()}};
        }
        if(record["old_route"].toString().isEmpty() && !record["route"].toString().isEmpty())
            QSettings(workSettings(),QSettings::IniFormat).remove(tunnel_route::settings::configKey);
        if(!saveTunnelDevices(record["old_route"].toString().toUtf8())){
            tunnelDevices_=old;if(prev!=current && !setRangeModel(4,current))projectReady_=false;
            QMessageBox::warning(this,tr("恢复"),tr("工程保存失败，请核对并重新同步。"));return;
        }
        tunnelFixes_.clear();tunnelStatus_->setText(tr("已恢复上次优化前的坐标和补偿。"));
    }
    refreshTunnelDevices();renderTunnelMap(true);
}

bool AppWindow::runRangeFit(bool fresh,const QHash<QString,TunnelDevice>& before,const QByteArray& stagedRoute){
    const auto root=workRoot(),epoch=projectEpoch_,project=projectId_;
    const auto entries=appliedCalibration_;
    auto fail=[&](QString msg){QMessageBox::warning(this,tr("整网联合优化"),msg);return false;};
    auto profile=entries;
    Input in;
    Model initial;
    try{initial=range_panel::fromEntries(profile,4,&in.knots);}
    catch(const std::exception&){return fail(tr("补偿参数格式无效，请重新同步。"));}
    in.model=initial;
    if(in.knots.empty())return fail(tr("推进测距使用通道 4，请先完成通道 4 标定。"));
    if(initial.mode && !range_panel::configure(this,in.knots,in.model,true))return false;
    in.forced=tunnel_forced::load(workSettings());
    const auto forced=tunnel_forced::encode(in.forced);
    const auto routeKey=tunnel_route::settings::configKey;
    const auto oldRoute=QSettings(workSettings(),QSettings::IniFormat).value(routeKey).toByteArray();
    if(!in.forced.enabled){
        in.route=tunnel_route::loadConfig(workSettings());in.section=tunnelSection({},true);
        if(!stagedRoute.isEmpty())in.route=tunnel_route::readConfig(QJsonDocument::fromJson(stagedRoute).object(),in.route);
    }
    in.limit=QSettings(workSettings(),QSettings::IniFormat).value("Fusion/residual",.5).toDouble();
    if(!(in.limit>0))in.limit=.5;
    QSet<QString> tokens;
    int missing=0,outside=0;
    for(auto i=tunnelDevices_.cbegin();i!=tunnelDevices_.cend();++i){
        if(!i->confirmed || (i->role!=TunnelRole::InitialAnchor && i->role!=TunnelRole::AdvancingAnchor))continue;
        if(i->positionExpired || tunnelConflictingKeys_.contains(i.key()) || tunnelDuplicateUuidKeys_.contains(i.key()))
            return fail(i.key()+tr(" 已过期或身份冲突，请复核设备。"));
        if(i->role==TunnelRole::InitialAnchor)in.controls.insert(i.key());
        else if(fresh && before.value(i.key()).fixedAtMs==i->fixedAtMs)return fail(i.key()+tr(" 本批未通过，不能混用旧布设。"));
        in.points[i.key()]=i->position;in.heights[i.key()]=i->height;in.sides[i.key()]=i->routeSide;
    }
    for(auto id:in.points.keys()){
        if(in.controls.contains(id))continue;
        const auto d=tunnelDevices_.value(id);
        const auto accepted=tunnel_network::surveyRounds(d.survey);
        const bool live=!d.liveSurvey["observations"].toArray().isEmpty();
        auto list=(live?d.liveSurvey:d.survey)["observations"].toArray();
        for(auto value:list){
            auto o=value.toObject(),raw=o["original"].toObject();
            if(live?!o["used"].toBool():!accepted.contains(o["round"].toInt()))continue;
            const auto a=live?o["target"].toString():id,b=o["station"].toString();
            if(!in.points.contains(a)||!in.points.contains(b)||(a!=id && b!=id))continue;
            const auto first=tunnelDevices_.value(a),second=tunnelDevices_.value(b);
            if(live){
                if(o["a_fixed"].toInteger()!=first.fixedAtMs || o["b_fixed"].toInteger()!=second.fixedAtMs ||
                   o["az"].toDouble()!=first.height || o["bz"].toDouble()!=second.height)continue;
            }else if(o["anchor_fixed_ms"].toInteger()!=second.fixedAtMs ||
                o["anchor_z_m"].toDouble()!=second.height || d.survey["target_z_m"].toDouble()!=first.height ||
                (in.controls.contains(b) && QLineF(second.position,{o["anchor_x_m"].toDouble(),o["anchor_y_m"].toDouble()}).length()>1e-6))continue;
            auto token=raw["token"].toString();
            double x=raw["raw_m"].toDouble();
            if(token.isEmpty() || raw["project"].toString()!=project || raw["channel"].toInt()!=4 ||
               QSet<QString>{raw["sender"].toString(),raw["receiver"].toString()}!=QSet<QString>{a,b} ||
               !(x>0 && x<=1000) || std::abs(raw["corrected_m"].toDouble()-o["distance_m"].toDouble())>1e-6){++missing;continue;}
            if(tokens.contains(token))continue;
            tokens.insert(token);in.edges.append({a,b,x});
            if(x<in.knots.begin()->first || x>in.knots.rbegin()->first)++outside;
        }
    }
    if(in.edges.isEmpty())return fail(tr("没有可核对的原始测距。旧记录可用原有重算，或先重新测距。"));
    QProgressDialog progress(tr("正在比较固定补偿和有界联合优化…"),tr("取消"),0,0,this);
    progress.setWindowModality(Qt::ApplicationModal);
    QFutureWatcher<Comparison> watch;
    connect(&watch,&QFutureWatcher<Comparison>::finished,&progress,&QDialog::accept);
    watch.setFuture(QtConcurrent::run([in]{return range_joint::solve(in);}));
    progress.exec();
    if(!watch.isFinished() || progress.wasCanceled())return false;
    const auto results=watch.result();
    const auto& fixed=results.fixed;const auto& joint=results.joint;
    if(!fixed.ok())return fail(fixed.issue+tr("。请检查原始记录并复测。"));
    QDialog dialog(this);dialog.setWindowTitle(tr("整网联合优化 · 结果预览"));
    QVBoxLayout ui(&dialog);
    auto label=[&](QString msg){auto l=new QLabel(msg);l->setWordWrap(true);ui.addWidget(l);};
    label(tr("%1 · %2 条有效测距，%3 条越界，%4 条原始数据不完整。多初值检查通过，绝对精度需独立验证。")
        .arg(in.forced.enabled?tr("强制隧道"):in.route.modeName()).arg(in.edges.size()).arg(outside).arg(missing));
    auto stats=[&](QString name,const Fit& f){
        label(name+"  "+(f.ok()?tr("A %1   B %2   网络 RMSE %3   最大残差 %4   标定 RMSE %5 m   %6")
            .arg(range_panel::text(f.model.a),range_panel::text(f.model.b),range_panel::text(f.rms),range_panel::text(f.maximum),range_panel::text(f.cal),f.note):f.issue));
    };
    stats(tr("固定补偿"),fixed);stats(tr("联合优化"),joint);
    auto tabs=new QTabWidget;ui.addWidget(tabs);
    tabs->addTab(new CompareMap(in,results),tr("定位图"));
    tabs->addTab(new range_panel::Plot(in.knots,joint.ok()?joint.model:fixed.model),tr("补偿曲线"));
    auto table=[&](QString title,QStringList names){
        auto t=new QTableWidget(0,names.size());t->setHorizontalHeaderLabels(names);
        t->setEditTriggers(QAbstractItemView::NoEditTriggers);
        t->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);tabs->addTab(t,title);return t;
    };
    auto row=[](QTableWidget* t,QStringList cells){
        int r=t->rowCount();t->insertRow(r);int col=0;
        for(auto c:cells)t->setItem(r,col++,new QTableWidgetItem(c));
    };
    auto stations=table(tr("坐标 (m)"),{"站号","原坐标","固定补偿","联合优化","位移"});
    auto xy=[](QPointF p){return QString("%1, %2").arg(p.x(),0,'f',3).arg(p.y(),0,'f',3);};
    for(auto id:in.points.keys()) {
        auto pos=before.value(id).confirmed?before.value(id).position:in.points[id];
        row(stations,{id.right(6),xy(pos),xy(fixed.points[id]),joint.ok()?xy(joint.points[id]):"—",
            in.controls.contains(id)?tr("固定"):range_panel::text(QLineF(pos,(joint.ok()?joint:fixed).points[id]).length())});
    }
    auto details=table(tr("测距残差 (m)"),{"站号","对端","原始距离","固定补偿残差","联合残差"});
    for(int i=0;i<in.edges.size();++i){
        auto e=in.edges.at(i);
        row(details,{e.a.right(6),e.b.right(6),range_panel::text(e.raw),range_panel::text(fixed.errors.at(i)),
            joint.ok()?range_panel::text(joint.errors.at(i)):"—"});
    }
    auto verify=new QWidget;auto verifyBox=new QVBoxLayout(verify);
    auto references=new QTableWidget(0,5);
    references->setHorizontalHeaderLabels({"站 A","站 B","已知空间距离 (m)","固定解误差","联合解误差"});
    references->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    verifyBox->addWidget(references);auto add=new QPushButton(tr("添加独立实测距离"));
    verifyBox->addWidget(add);
    auto validation=new QLabel(tr("未提供独立真值，绝对精度未验证。仅用于对比，不参与拟合。"));
    verifyBox->addWidget(validation);tabs->addTab(verify,tr("独立验证"));
    QJsonArray checks;
    connect(add,&QPushButton::clicked,&dialog,[&]{
        QDialog entry(&dialog);entry.setWindowTitle(tr("选择两站并输入独立实测的三维距离"));
        QVBoxLayout form(&entry);QComboBox one,two;one.addItems(in.points.keys());two.addItems(in.points.keys());two.setCurrentIndex(1);
        QDoubleSpinBox actual;actual.setDecimals(4);actual.setRange(0,1000);actual.setSuffix(" m");
        form.addWidget(&one);form.addWidget(&two);form.addWidget(&actual);
        QDialogButtonBox ok(QDialogButtonBox::Ok|QDialogButtonBox::Cancel);form.addWidget(&ok);
        connect(&ok,&QDialogButtonBox::accepted,&entry,&QDialog::accept);
        connect(&ok,&QDialogButtonBox::rejected,&entry,&QDialog::reject);
        if(!entry.exec())return;
        auto a=one.currentText(),b=two.currentText();
        if(a==b || actual.value()<=0){validation->setText(tr("请选择两个不同站点并输入正距离。"));return;}
        auto err=[&](const Fit& f){return std::hypot(QLineF(f.points[a],f.points[b]).length(),in.heights[a]-in.heights[b])-actual.value();};
        row(references,{a.right(6),b.right(6),range_panel::text(actual.value()),range_panel::text(err(fixed)),
            joint.ok()?range_panel::text(err(joint)):QString("—")});
        checks.append(QJsonObject{{"a",a},{"b",b},{"reference_m",actual.value()},{"fixed_error",err(fixed)},
                                 {"joint_error",joint.ok()?QJsonValue(err(joint)):QJsonValue()}});
        references->setEditTriggers(QAbstractItemView::NoEditTriggers);
        validation->setText(tr("误差为解算距离减独立实测距离，单位 m。记录随结果一起保存。"));
    });
    QDialogButtonBox buttons;ui.addWidget(&buttons);
    auto apply=buttons.addButton(tr("采用固定补偿结果"),QDialogButtonBox::ActionRole);
    auto use=buttons.addButton(tr("应用联合优化结果"),QDialogButtonBox::ActionRole);
    use->setEnabled(joint.ok());
    buttons.addButton(QDialogButtonBox::Cancel)->setText(tr("取消"));
    connect(&buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    connect(apply,&QPushButton::clicked,&dialog,[&]{dialog.done(1);});
    connect(use,&QPushButton::clicked,&dialog,[&]{dialog.done(2);});
    dialog.resize(940,600);
    auto action=dialog.exec();
    if(!action)return false;
    const auto& fit=action==2?joint:fixed;
    if(!fit.ok() || projectEpoch_!=epoch || root!=workRoot() || projectId_!=project || appliedCalibration_!=entries ||
        tunnel_forced::encode(tunnel_forced::load(workSettings()))!=forced ||
        QSettings(workSettings(),QSettings::IniFormat).value(routeKey).toByteArray()!=oldRoute)
        return fail(tr("工程或标定已改变，结果未应用。"));
    for(auto key:in.points.keys())if(tunnelDevices_.value(key).position!=in.points[key] || tunnelDevices_.value(key).positionExpired)
        return fail(tr("基站状态已变化，请重新计算。"));
    const auto batch=QUuid::createUuid().toString(QUuid::Id128);
    auto current=QString::fromStdString(initial.encode()),next=QString::fromStdString(fit.model.encode());
    auto base=root+"/03_processed_data/joint-";
    auto previous=jointState(before);
    QJsonObject record{{"project",project},{"forced",QString::fromUtf8(forced)},{"before",previous},{"old_model",current},
        {"checks",checks},{"new_model",next},{"rmse",fit.rms},{"cal_rmse",fit.cal},{"maximum",fit.maximum},{"batch",batch},
        {"old_route",QString::fromUtf8(oldRoute)},{"route",QString::fromUtf8(stagedRoute.isEmpty()?oldRoute:stagedRoute)}};
    if(!jointSave(base+batch+".json",record))return fail(tr("无法保存恢复记录。"));
    if(current!=next && !setRangeModel(4,next))
        return fail(tr("无法确认后端补偿，坐标未应用。请连接配套后端并重新同步。"));
    for(auto id:fit.points.keys()){
        if(in.controls.contains(id))continue;
        auto& d=tunnelDevices_[id];
        d.position=fit.points[id];d.optimizationBatch=batch;d.history={batch,fixed.points[id]};
        if(fresh)d.remeasured={batch,d.position};
    }
    record["after"]=jointState(tunnelDevices_);record["version"]=jointId(appliedCalibration_);
    if(!jointSave(base+batch+".json",record) || !saveTunnelDevices(stagedRoute) || !jointSave(base+"last.json",record)){
        tunnelDevices_=before;
        bool rollback=saveTunnelDevices(oldRoute);
        if(current!=next && !setRangeModel(4,current))rollback=false;
        if(!rollback)projectReady_=false;
        return fail(rollback?tr("保存失败，已回退。"):tr("回退异常，请暂停业务，核对工程及标定版本。"));
    }
    tunnelFixes_.clear();networkStatus_.clear();
    projectLog(tr("整网优化 %1 · 有效 %2 · RMSE %3 m").arg(batch).arg(in.edges.size()).arg(fit.rms));
    tunnelStatus_->setText(tr("整网优化已应用 · 网络 RMSE %1 m").arg(fit.rms,0,'f',4));
    emit tunnelSectionChanged();
    return true;
}
