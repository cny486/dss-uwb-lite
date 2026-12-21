#include <QScrollArea>
#include <QScrollBar>
#include <QScroller>
#include <QGroupBox>
#include <QFormLayout>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QHostAddress>
#include <QTabBar>
#include <QSettings>
#include "TunnelRounds.h"
#include "../../common/DistanceProfile.h"

namespace {
constexpr auto calibrationRoundsKey = "positioning/calibrationRounds";
int configuredCalibrationRounds() {
  const int n = QSettings("dss","uwb_station_fusion").value(calibrationRoundsKey,distance_profile::defaultRounds).toInt();
  return n>=distance_profile::minRounds && n<=distance_profile::maxRounds ? n : distance_profile::defaultRounds;
}
}

void AppWindow::installFusionPages() {
  auto* tabs = tunnelTabs_;
  auto* control = tabs->widget(2);
  auto* calibration = tabs->widget(3);
  auto* appearance = tabs->widget(4);
  tabs->removeTab(4);
  tabs->tabBar()->moveTab(3,2);
  tabs->setTabText(3,tr("指令控制"));
  installFusionMeasure(calibration,control);
  installDistanceRows(calibration);
  tabs->addTab(makeFusionScan(),tr("工程与扫码"));
  auto* settings = new QScrollArea;
  settings->setWidgetResizable(true);
  auto* body = new QWidget;
  settings->setWidget(body);
  tabs->addTab(settings,tr("设置"));
  auto* grid = new QGridLayout(body);
  grid->setColumnStretch(0,1); grid->setColumnStretch(1,1);
  auto* themes = new QGroupBox(tr("外观"));
  grid->addWidget(themes,1,0,1,2);
  auto* strip = new QHBoxLayout(themes);
  auto* gallery = appearance->findChild<QListWidget*>("themeGallery");
  gallery->setFlow(QListView::LeftToRight);
  gallery->setWrapping(false);
  gallery->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
  gallery->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  gallery->setMinimumHeight(232);
  QScroller::grabGesture(gallery->viewport(),QScroller::TouchGesture);
  auto arrow = [=](int direction){
    auto* b = new QPushButton(direction<0?tr("◀"):tr("▶"));
    b->setAccessibleName(direction<0?tr("向左浏览主题"):tr("向右浏览主题"));
    connect(b,&QPushButton::clicked,gallery,[=]{auto* bar=gallery->horizontalScrollBar();bar->setValue(bar->value()+direction*gallery->gridSize().width());});
    strip->addWidget(b);
  };
  arrow(-1); strip->addWidget(appearance,1); arrow(1);
  appearance->layout()->setContentsMargins(2,2,2,2);
  appearance->show();
  setWindowTitle(tr("UWB Station Lite · Fusion 09"));
  QSettings cfg("dss","uwb_station_fusion");
  auto* net = new QGroupBox(tr("网络"));
  grid->addWidget(net,0,0);
  auto* form = new QFormLayout(net);
  form->setContentsMargins(24,24,24,24);
  form->setVerticalSpacing(14);
  auto* external = new QCheckBox(tr("使用外部后端（启动器不启动本机 Backend）"));
  external->setChecked(cfg.value("network/external",0).toInt()!=0);
  form->addRow(external);
  auto* host = new QLineEdit(cfg.value("network/host","127.0.0.1").toString());
  auto* bind = new QLineEdit(cfg.value("network/bind","192.168.137.201").toString());
  auto port = [&](const char* key,int fallback){auto* p=new QSpinBox; p->setRange(1,65535);p->setValue(cfg.value(key,fallback).toInt());return p;};
  auto* ctl = port("network/control",54320);
  auto* sensor = port("network/device",55321);
  form->addRow(tr("后端 IPv4"),host);
  form->addRow(tr("控制端口"),ctl);
  form->addRow(tr("本机设备监听 IPv4"),bind);
  form->addRow(tr("设备 TCP 端口"),sensor);
  auto toggle = [=](bool remote){ host->setEnabled(remote); bind->setEnabled(!remote);sensor->setEnabled(!remote); if(!remote)host->setText("127.0.0.1"); };
  connect(external,&QCheckBox::toggled,net,toggle);toggle(external->isChecked());
  if (!cloud_gateway_mode_) {current_backend_host_=host->text();control_port_=ctl->value();}
  form->addRow(new QLabel(tr("本机控制仅监听 127.0.0.1，兼容端口固定 54322。修改设备端口不会改写固件。")));
  auto* save = new QPushButton(tr("保存网络配置 · 重启后生效"));
  auto* reset = new QPushButton(tr("填入默认值"));
  form->addRow(reset,save);
  connect(reset,&QPushButton::clicked,net,[=]{external->setChecked(false);host->setText("127.0.0.1");bind->setText("192.168.137.201");ctl->setValue(54320);sensor->setValue(55321);});
  connect(save,&QPushButton::clicked,net,[=,this]{
    auto ipv4=[](QLineEdit* e){return QHostAddress(e->text().trimmed()).protocol()==QAbstractSocket::IPv4Protocol;};
    if(!ipv4(host)||QHostAddress(host->text().trimmed()).isNull()||host->text().trimmed()=="0.0.0.0"||!ipv4(bind)||(!external->isChecked()&&(ctl->value()==sensor->value()||ctl->value()==54322||sensor->value()==54322))){ QMessageBox::warning(this,tr("网络"),tr("请检查 IPv4 地址及端口冲突。"));return; }
    QSettings s("dss","uwb_station_fusion");
    s.setValue("network/external",int(external->isChecked()));s.setValue("network/host",host->text().trimmed());s.setValue("network/bind",bind->text().trimmed());s.setValue("network/control",ctl->value());s.setValue("network/device",sensor->value());s.sync();
    QMessageBox::information(this,tr("网络"),s.status()==QSettings::NoError?tr("已保存。请退出后重新运行启动器。 "):tr("保存失败"));
  });
  auto* constraints = new QGroupBox(tr("测距与定位"));
  grid->addWidget(constraints,0,1);
  auto* f = new QFormLayout(constraints);f->setContentsMargins(24,24,24,24);f->setVerticalSpacing(14);
  auto number=[&](QString name,QString key,double min,double max,double def){auto* box=new QDoubleSpinBox;box->setRange(min,max);box->setSingleStep(0.05);box->setSuffix(" m");box->setValue(cfg.value(key,def).toDouble());f->addRow(name,box);return box;};
  auto* width=number(tr("两侧天线有效宽度（0 关闭）"),"Fusion/width",0,500,0);
  width->setObjectName("fusionSettingsWidth");
  auto* residual=number(tr("最大测距残差"),"Fusion/residual",0.01,20,0.5);
  auto* rounds = new QSpinBox;
  rounds->setObjectName("advancingRounds");
  rounds->setRange(tunnel_rounds::defaultCount, tunnel_rounds::maximumCount);
  auto updateRequired = [rounds](int count) {
    rounds->setSuffix(tr(" 轮（至少 %1 轮合格）").arg(tunnel_rounds::required(count)));
  };
  connect(rounds, &QSpinBox::valueChanged, rounds, updateRequired);
  updateRequired(rounds->value());
  f->addRow(new QLabel(tr("全局变量 · 所有工程和自由模式共用")));
  f->addRow(tr("推进基站测量轮数（全局）"), rounds);
  auto* calibrationRounds = new QSpinBox;
  calibrationRounds->setObjectName("calibrationRounds");
  calibrationRounds->setRange(distance_profile::minRounds,distance_profile::maxRounds);
  calibrationRounds->setSuffix(tr(" 轮 / 组"));
  f->addRow(tr("基站标定轮数（全局）"),calibrationRounds);
  f->addRow(new QLabel(tr("当前工作区")));
  auto* repeat=number(tr("合格轮次坐标最大偏差"),"Fusion/repeat",0.01,20,0.75);
  auto* interval=new QSpinBox;interval->setRange(200,60000);interval->setSuffix(" ms");interval->setValue(cfg.value("Fusion/interval",1000).toInt());f->addRow(tr("跟踪定时周期"),interval);
  auto* fast=new QCheckBox(tr("快速实时定位（仅机器狗跟踪）"));f->addRow(fast);
  auto* resident=new QCheckBox(tr("常驻单站 V2（机器狗和推进定位，优先于快速模式）"));f->addRow(resident);
  resident->setToolTip(tr("需配套后端和固件。T 为单站总时限，W 不适用。未就绪时不切回旧模式。"));
  connect(resident,&QCheckBox::toggled,fast,&QWidget::setDisabled);
  auto* samples=new QComboBox;samples->addItems({"1","3","5","7"});f->addRow(tr("目标样本数 N"),samples);
  auto* failures=new QSpinBox;failures->setRange(3,5);f->addRow(tr("连续失败次数 F"),failures);
  auto milliseconds=[&](int low,const QString& name){auto* w=new QSpinBox;w->setRange(low,500);w->setSingleStep(10);w->setSuffix(" ms");f->addRow(name,w);return w;};
  auto* stall=milliseconds(50,tr("无进展超时 T"));auto* grace=milliseconds(0,tr("失败确认窗口 W"));
  auto* defaults=new QPushButton(tr("填入默认值"));auto* apply=new QPushButton(tr("应用定位参数"));f->addRow(defaults,apply);
  auto* hint=new QLabel(tr("有效宽度为两侧天线间距，不是隧道直径。跟踪周期不代表实际测距耗时。"));hint->setWordWrap(true);f->addRow(hint);
  connect(defaults,&QPushButton::clicked,constraints,[=]{
    rounds->setValue(tunnel_rounds::defaultCount);
    calibrationRounds->setValue(distance_profile::defaultRounds);
    width->setValue(0);residual->setValue(0.5);repeat->setValue(0.75);interval->setValue(1000);
    resident->setChecked(false);
    fast->setChecked(false);samples->setCurrentText("3");failures->setValue(5);stall->setValue(100);grace->setValue(100);
  });
  connect(apply,&QPushButton::clicked,constraints,[=,this]{
    if(tunnelMeasuring_){hint->setText(tr("正在测距，请在本轮结束后应用。"));return;}
    QSettings s(workSettings(),QSettings::IniFormat);s.setValue("Fusion/width",width->value());s.setValue("Fusion/residual",residual->value());s.setValue("Fusion/repeat",repeat->value());s.setValue("Fusion/interval",interval->value());
    for(auto* w:{stall,grace})w->setValue(w->value()/10*10);
    s.setValue("Fusion/resident",resident->isChecked());
    s.setValue("Fusion/fast",fast->isChecked());s.setValue("Fusion/N",samples->currentText().toInt());s.setValue("Fusion/F",failures->value());s.setValue("Fusion/T",stall->value());s.setValue("Fusion/W",grace->value());s.sync();
    if(s.status()!=QSettings::NoError){hint->setText(tr("保存失败"));return;}
    if(auto* w=findChild<QDoubleSpinBox*>("fusionPanelWidth"))w->setValue(width->value());
    tunnelTrackingTimer_->setInterval(interval->value());
    QSettings global("dss","uwb_station_fusion");
    global.setValue(tunnel_rounds::settingsKey, rounds->value());
    global.setValue(calibrationRoundsKey,calibrationRounds->value());
    global.sync();
    if (global.status()!=QSettings::NoError) {
      hint->setText(tr("工作区参数已保存，全局测量轮数保存失败。"));
      return;
    }
    hint->setText(tr("已保存，两项全局轮数从下一次测量或标定生效。"));
  });
  auto reload=[=,this]{QSettings s(workSettings(),QSettings::IniFormat);
    resident->setChecked(s.value("Fusion/resident",false).toBool());
    rounds->setValue(tunnel_rounds::configuredCount());
    calibrationRounds->setValue(configuredCalibrationRounds());
    fast->setChecked(s.value("Fusion/fast",false).toBool());samples->setCurrentText("3");samples->setCurrentText(s.value("Fusion/N",3).toString());failures->setValue(s.value("Fusion/F",5).toInt());stall->setValue(s.value("Fusion/T",100).toInt());grace->setValue(s.value("Fusion/W",100).toInt());
    width->setValue(s.value("Fusion/width",0).toDouble());residual->setValue(s.value("Fusion/residual",0.5).toDouble());repeat->setValue(s.value("Fusion/repeat",0.75).toDouble());interval->setValue(s.value("Fusion/interval",1000).toInt());
    if(auto* w=findChild<QDoubleSpinBox*>("fusionPanelWidth"))w->setValue(width->value());
    if(auto* h=findChild<QDoubleSpinBox*>("advancingHeight")){QSignalBlocker block(h);h->setValue(s.value("Fusion/advancingHeight",0).toDouble());}
    hint->setText(tr("两项全局轮数适用于所有工程和自由模式，其他定位参数按工作区保存。"));
  };connect(this,&AppWindow::workspaceChanged,body,reload);reload();
  tabs->setCurrentWidget(tunnelMapPage_);
}
