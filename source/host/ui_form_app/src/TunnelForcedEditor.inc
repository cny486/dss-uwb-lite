#include "TunnelEditor.h"
#include <QDoubleSpinBox>
#include <QTableWidget>

template<class Devices,class Conflicts,class Duplicates>
static tunnel_forced::Sites forcedSites(const Devices& devices,const Conflicts& conflicts,const Duplicates& duplicates)
{
  tunnel_forced::Sites sites;
  for(auto it=devices.cbegin();it!=devices.cend();++it) {
    using Role=decltype(it->role);
    if(it->role!=Role::InitialAnchor && it->role!=Role::AdvancingAnchor) continue;
    sites[it.key()]={it->position,it->role==Role::InitialAnchor,it->confirmed && !it->positionExpired,
      !conflicts.contains(it.key()) && !duplicates.contains(it.key())};
  }
  return sites;
}

QPushButton* AppWindow::forcedTunnelButton()
{
  using namespace tunnel_forced;
  auto* button=new QPushButton;
  button->setObjectName("forcedTunnel");
  const auto refresh=[this,button] {
    const auto c=load(workSettings());
    button->setText(c.enabled?tr("强制隧道 · 开 · %1 m").arg(c.width):tr("强制隧道 · 关"));
    button->setStyleSheet(c.enabled?"QPushButton{background:#086659;color:white;padding:6px;}":"");
    button->setToolTip(c.enabled?tr("辅助宽度、直线和拐点暂不参与推进定位"):tr("沿直墙布设与折线交点设置"));
  };
  refresh();
  connect(this,&AppWindow::workspaceChanged,button,refresh);
  connect(button,&QPushButton::clicked,this,[this,refresh]{
    if(tunnelMeasuring_ || remeasureDialog_) { QMessageBox::information(this,tr("强制隧道"),tr("请等待当前测量结束。")); return; }
    const auto epoch=projectEpoch_;
    const auto c=load(workSettings());
    const auto sites=forcedSites(tunnelDevices_,tunnelConflictingKeys_,tunnelDuplicateUuidKeys_);
    auto initial=c;
    for(auto it=sites.begin();it!=sites.end();++it) {
      if(it->initial || initial.sides.contains(it.key())) continue;
      const int side=tunnelDevices_.value(it.key()).routeSide;
      if(side==0 || side==1) initial.sides[it.key()]=side;
    }
    // Never mix skipped stations from a previous deployment into the current batch.
    QString batch;
    qint64 latest=-1;
    for(auto i=sites.begin();i!=sites.end();++i){
      const auto& d=tunnelDevices_.constFind(i.key()).value();
      if(!i->initial && !d.remeasured.batch.isEmpty() && d.fixedAtMs>latest){
        latest=d.fixedAtMs;batch=d.remeasured.batch;
      }
    }
    Sites measured;
    for(auto i=sites.begin();i!=sites.end();++i){
      const auto& d=tunnelDevices_.constFind(i.key()).value();
      if(!usable(*i))continue;
      if(i->initial){measured[i.key()]=*i;continue;}
      const auto& live=d.liveSurvey;
      const bool legacyFree=live["fresh_start"].toBool() && !live.contains("route_side") &&
          !live.contains("constraint_mode") && !d.survey.contains("forced_config");
      if(batch.isEmpty() || d.skippedInLastBatch || d.remeasured.batch!=batch ||
          !live["free_batch"].toBool(legacyFree))continue;
      measured[i.key()]=*i;
      measured[i.key()].point=d.remeasured.position;
    }
    auto suggestion=infer(measured);
    for(auto i=measured.begin();i!=measured.end();++i)
      if(!i->initial && !tunnelDevices_.value(i.key()).liveSurvey["review_reason"].toString().isEmpty())
        suggestion.review.insert(i.key());
    const bool fresh=!c.enabled && !c.corrupt && c.start.isEmpty() && c.turns.isEmpty() && c.sides.isEmpty() && c.width==0;
    Editor dlg(initial,sites,this);
    dlg.offer(suggestion,fresh);
    dlg.apply=[&](const Config& next){
      if(epoch!=projectEpoch_ || tunnelMeasuring_ || remeasureDialog_) {dlg.reject();return false;}
      if(next.enabled) {
        const auto issue=validate(next,forcedSites(tunnelDevices_,tunnelConflictingKeys_,tunnelDuplicateUuidKeys_));
        if(!issue.isEmpty()) {QMessageBox::warning(&dlg,dlg.windowTitle(),issue);return false;}
      }
      QSettings ini(workSettings(),QSettings::IniFormat);
      if(c.enabled && !next.enabled && !c.corrupt) {
        // Disabling must not persist editor defaults, unsaved edits or inferred sides.
        auto saved=QJsonDocument::fromJson(ini.value(storageKey).toByteArray()).object();
        if(!saved["enabled"].isBool()) {
          QMessageBox::warning(&dlg,dlg.windowTitle(),tr("工程配置已变化，请重新打开强制隧道设置。"));
          return false;
        }
        saved["enabled"]=false;
        ini.setValue(storageKey,QJsonDocument(saved).toJson(QJsonDocument::Compact));
      } else {
        ini.setValue(storageKey,encode(next));
      }
      ini.sync();
      if(ini.status()!=QSettings::NoError) {QMessageBox::warning(&dlg,dlg.windowTitle(),tr("工程配置写入失败，请检查目录权限。"));return false;}
      invalidateTunnelRouteCandidates(); refresh(); emit tunnelSectionChanged(); updateProjectPanel();
      return true;
    };
    if(dlg.exec()==QDialog::Accepted){refreshTunnelDevices();renderTunnelMap();}
  });
  return button;
}
