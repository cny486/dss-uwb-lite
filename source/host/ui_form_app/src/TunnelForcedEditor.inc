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
    Editor dlg(initial,sites,this);
    dlg.apply=[&](const Config& next){
      if(epoch!=projectEpoch_ || tunnelMeasuring_ || remeasureDialog_) {dlg.reject();return false;}
      const auto issue=validate(next,forcedSites(tunnelDevices_,tunnelConflictingKeys_,tunnelDuplicateUuidKeys_));
      if(next.enabled && !issue.isEmpty()) {QMessageBox::warning(&dlg,dlg.windowTitle(),issue);return false;}
      QSettings ini(workSettings(),QSettings::IniFormat); ini.setValue(storageKey,encode(next)); ini.sync();
      invalidateTunnelRouteCandidates(); refresh();
      if(ini.status()!=QSettings::NoError) {QMessageBox::warning(&dlg,dlg.windowTitle(),tr("工程配置写入失败，请检查目录权限。"));return false;}
      return true;
    };
    if(dlg.exec()==QDialog::Accepted){refreshTunnelDevices();renderTunnelMap();}
  });
  return button;
}
