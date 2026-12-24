#include "RangePanel.h"
namespace { struct CurveKnot {double reference,raw,offset;QString source;}; }

bool AppWindow::setRangeModel(int channel,const QString& encoded){
    const auto epoch=projectEpoch_;
    if(!projectRoot_.isEmpty() && (!sock_ || sock_->state()!=QAbstractSocket::ConnectedState)){
        auto snapshot=readWorkspaceJson(workRoot()+"/config/calibration.json");
        const auto hash=QCryptographicHash::hash(QJsonDocument(snapshot).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex();
        if(hash!=QSettings(workSettings(),QSettings::IniFormat).value("snapshotVersion").toByteArray() ||
           snapshot["entries"].toArray()!=appliedCalibration_)return false;
        auto rows=appliedCalibration_;bool found=false;
        for(int i=0;i<rows.size();++i){
            auto row=rows.at(i).toObject();
            if(row["channel"].toInt()!=channel)continue;
            row["range_model"]=encoded;rows[i]=row;found=true;
        }
        snapshot["entries"]=rows;
        if(!found || !storeCalibrationSnapshot(this,workRoot(),snapshot))return false;
        appliedCalibration_=rows;return true;
    }
    if(!projectReady_)return false;
    if(!calibrationRequest("apply_distance_profile",{{"channel",channel},{"replace",false},{"pairs",QJsonArray{}},{"range_model",encoded}})){
        if(fusionReply_.isEmpty())projectReady_=false;
        return false;
    }
    auto r=fusionReply_["result"].toObject(),snapshot=r["snapshot"].toObject();
    if(projectEpoch_!=epoch || r["scope_epoch"].toString()!=epoch || !snapshot["entries"].isArray()) return false;
    bool match=false;
    for(auto v:snapshot["entries"].toArray()) if(v.toObject()["channel"].toInt()==channel && v.toObject()["range_model"].toString()==encoded)match=true;
    if(!match){projectReady_=false;return false;}
    if(!projectRoot_.isEmpty() && !storeCalibrationSnapshot(this,workRoot(),snapshot)){projectReady_=false;return false;}
    appliedCalibration_=snapshot["entries"].toArray();
    return true;
}

namespace {
struct CalibrationPair {
  QString a,b;
  int mm;
  bool manual=false;
  QString state,detail;
  QJsonArray samples;
  double measured=0;
  bool failed=false, applied=false;
  int plannedRounds=0;
  bool valid() const { return mm>=0 && mm<=1000000 && (manual || mm>0); }
};
struct CalibrationBatch {
  QVector<CalibrationPair> rows;
  QStringList stations;
  QString signature;
  bool dirty=false, automatic=false;
  distance_profile::Groups groups() const {
    distance_profile::Groups g;
    for(const auto& r:rows) if(r.measured>0 && !r.applied) g[r.mm].push_back(r.measured);
    return g;
  }
};
}

void AppWindow::installDistanceRows(QWidget* page) {
  auto* layout=static_cast<QVBoxLayout*>(page->layout());
  auto* bar=new QHBoxLayout;
  layout->insertLayout(1,bar);
  auto* channel=new QSpinBox;
  channel->setRange(0,255);
  channel->setPrefix(tr("通道 "));
  bar->addWidget(channel);
  auto button=[bar](const QString& text){
    auto* b=new QPushButton(text);
    bar->addWidget(b);
    return b;
  };
  auto* refresh=button(tr("刷新基站"));
  auto* start=button(tr("一键自动标定"));
  auto* retry=button(tr("重试失败项"));
  auto* manual=button(tr("手动补充标定…"));
  bar->addStretch();
  auto* curve=button(tr("补偿曲线与拟合设置…"));
  auto* save=button(tr("保存并应用"));
  auto* summary=new QLabel;
  auto* progress=new QProgressBar;
  progress->setVisible(false);
  layout->insertWidget(2,summary);
  layout->insertWidget(3,progress);
  auto* table=new QTableWidget(0,7,page);
  table->setHorizontalHeaderLabels({tr("基站 A"),tr("基站 B"),tr("参考间距 (m)"),tr("原始实测 (m)"),tr("补偿值 (m)"),tr("有效轮数"),tr("状态")});
  table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setSelectionBehavior(QAbstractItemView::SelectRows);
  table->setAlternatingRowColors(true);
  table->verticalHeader()->setDefaultSectionSize(36);
  layout->insertWidget(4,table,8);
  auto* status=new QLabel;
  status->setWordWrap(true);
  layout->insertWidget(5,status);
  auto batch=std::make_shared<CalibrationBatch>();
  const auto renderRow=[=](int index){
    const auto& r=batch->rows.at(index);
    auto metres=[](double d){return QString::number(d,'f',3);};
    const QStringList fields{r.a.right(6),r.b.right(6),metres(r.mm/1000.0),
      r.measured>0?metres(r.measured):tr("—"),r.measured>0?metres(r.mm/1000.0-r.measured):tr("—"),
      QString::number(r.samples.size()),(r.manual?tr("手动 · "):QString())+(r.valid()?r.state:tr("间距无效"))};
    for(int j=0;j<fields.size();++j) {
      auto* item=new QTableWidgetItem(fields[j]);
      item->setToolTip(j==0?r.a:j==1?r.b:r.detail);
      item->setTextAlignment(Qt::AlignCenter);
      table->setItem(index,j,item);
    }
  };
  const auto update=[=,this]{
    int good=0,failed=0,available=0;
    for(const auto& r:batch->rows) {
      good+=r.measured>0; failed+=r.failed; available+=!r.manual && r.valid();
    }
    summary->setText(tr("初始基站 %1 台    自动组合 %2 组    每组 %3 轮 × 5 次    成功 %4    失败 %5    %6")
      .arg(batch->stations.size()).arg(batch->stations.size()*(batch->stations.size()-1)/2)
      .arg(configuredCalibrationRounds()).arg(good).arg(failed).arg(batch->dirty?tr("结果待应用"):QString()));
    start->setEnabled(!fusionRowsRunning_ && available>0);
    retry->setEnabled(!fusionRowsRunning_ && failed>0);
    manual->setEnabled(!fusionRowsRunning_ && batch->stations.size()>=2);
    save->setEnabled(!fusionRowsRunning_ && batch->dirty && good>0);
    channel->setEnabled(!fusionRowsRunning_);
    refresh->setEnabled(!fusionRowsRunning_);
    curve->setEnabled(!fusionRowsRunning_);
  };
  const auto draw=[=]{
    table->setRowCount(batch->rows.size());
    for(int i=0;i<batch->rows.size();++i) renderRow(i);
    update();
  };
  const auto rebuild=[=,this](bool force){
    if(fusionRowsRunning_) return;
    QStringList keys;
    QString signature=projectEpoch_+"|"+QString::number(fusionChannel_);
    if(sock_ && sock_->state()==QAbstractSocket::ConnectedState && projectReady_) {
      for(auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it) {
        if(it->role==TunnelRole::InitialAnchor && rangingAnchorIssue(it.key()).isEmpty() &&
           !tunnelDuplicateUuidKeys_.contains(it.key()) && std::isfinite(it->position.x()) &&
           std::isfinite(it->position.y()) && std::isfinite(it->height)) keys<<it.key();
      }
    }
    keys.sort();
    for(const auto& key:keys) {
      const auto& d=tunnelDevices_.value(key);
      signature+="|"+key+":"+QString::number(d.position.x(),'g',17)+","+QString::number(d.position.y(),'g',17)+","+QString::number(d.height,'g',17);
    }
    if(!force && signature==batch->signature) {
      if (status->property("stale").toBool()) {
        status->setText(tr("基站已恢复，可以继续标定。"));
        status->setProperty("stale",false);
      }
      update();
      return;
    }
    if(!force && batch->dirty) {
      status->setProperty("stale",true);
      status->setText(tr("基站、坐标或连接已变化。请刷新基站后重新标定，或等待原基站恢复。"));
      for(auto* b:{start,manual,retry,save}) b->setEnabled(false);
      return;
    }
    status->setProperty("stale",false);
    *batch={};
    batch->signature=signature;
    batch->stations=keys;
    for(int i=0;i<keys.size();++i) for(int j=i+1;j<keys.size();++j) {
      const auto& a=tunnelDevices_.value(keys[i]);
      const auto& b=tunnelDevices_.value(keys[j]);
      const QPointF diff=a.position-b.position;
      const double distance=std::hypot(diff.x(),diff.y(),a.height-b.height);
      const int mm=distance<=1000000?qRound(distance*1000):-1;
      CalibrationPair row{keys[i],keys[j],mm};
      row.state=tr("待测");
      if(!row.valid()) row.detail=tr("自动间距需在 0.001 至 1000 米之间。");
      batch->rows.append(row);
    }
    std::stable_sort(batch->rows.begin(),batch->rows.end(),[](const auto& a,const auto& b){return a.mm<b.mm;});
    draw();
    status->setText(keys.size()<2?tr("请在「设备及分工」中确认至少两台在线初始基站的 XYZ 坐标。"):
      tr("自动标定按距离顺序采集。停止或测距失败时，已应用的补偿保持不变。"));
  };
  const auto discard=[=,this]{
    return !batch->dirty || QMessageBox::question(this,tr("未应用的标定"),tr("清除本次未应用的标定结果？"),QMessageBox::Yes|QMessageBox::No,QMessageBox::No)==QMessageBox::Yes;
  };
  const auto load=[=,this]{
    QSignalBlocker block(channel);
    appliedCalibration_=QJsonArray{};
    channel->setValue(QSettings(workSettings(),QSettings::IniFormat).value("globalCalibration/channel",4).toInt());
    fusionChannel_=channel->value();
    rebuild(true);
  };
  connect(this,&AppWindow::workspaceChanged,page,load);
  connect(channel,&QSpinBox::valueChanged,page,[=,this](int ch){
    if(!discard()){QSignalBlocker block(channel);channel->setValue(fusionChannel_);return;}
    fusionChannel_=ch;
    rebuild(true);
  });
  connect(refresh,&QPushButton::clicked,page,[=]{if(discard())rebuild(true);});
  auto* timer=new QTimer(page);
  connect(timer,&QTimer::timeout,page,[=]{if(page->isVisible()) rebuild(false);});
  timer->start(750);
  load();

  const auto run=[=,this](QVector<int> indices){
    if(indices.isEmpty() || projectBusy()) {status->setText(tr("请先停止定位并等待测距、标定或设备操作结束。"));return;}
    const int rounds=configuredCalibrationRounds();
    const auto epoch=projectEpoch_;
    bool stopped=false;
    QString offsetError;
    {
      QScopedValueRollback<bool> busy(fusionRowsRunning_,true);
      update();
      progress->setRange(0,indices.size());
      progress->setValue(0);
      progress->show();
      int done=0;
      for(int index:indices) {
        if(epoch!=projectEpoch_ || !projectReady_) {stopped=true;break;}
        auto& r=batch->rows[index];
        r.state=tr("采集中");
        r.samples={};
        r.plannedRounds=rounds;
        r.measured=0;
        renderRow(index);
        table->scrollToItem(table->item(index,0));
        status->setText(tr("第 %1/%2 组 · %3 ↔ %4").arg(done+1).arg(indices.size()).arg(r.a,r.b));
        const bool ok=measureFusionPair(r.a,r.b,rounds,r.samples,r.detail,stopped);
        if(ok) {
          std::vector<double> raw;
          for(const auto& sample:r.samples) raw.push_back(sample.toDouble());
          const double measured=distance_profile::trimmedMean(raw);
          const double offset=r.mm/1000.0-measured;
          // Allow roundoff at exactly one metre after averaging the samples.
          if(std::abs(offset)>1.0 && !qFuzzyCompare(std::abs(offset),1.0)) {
            offsetError=tr("基站 %1 ↔ %2 的补偿值为 %3 米，绝对值超过 1 米，已停止标定。\n请检查初始基站编号和坐标是否与现场对应。")
              .arg(r.a.right(6),r.b.right(6),QString::number(offset,'g',10));
            r.detail=offsetError;
            stopped=true;
          } else r.measured=measured;
        }
        r.failed=!ok || !offsetError.isEmpty();
        if(!r.failed) {
          r.state=tr("成功");
          batch->dirty=true;
          // A retry after applying a partial batch only patches the affected distances.
          if(!r.manual) {
            const bool partial=std::any_of(batch->rows.cbegin(),batch->rows.cend(),
              [](const auto& prior){return prior.applied && !prior.manual;});
            if(!partial) batch->automatic=true;
            else for(auto& prior:batch->rows) if(prior.mm==r.mm && prior.applied) prior.applied=false;
          }
        } else if(!offsetError.isEmpty()) r.state=tr("补偿超限");
        else r.state=stopped?tr("已停止"):tr("失败");
        appendUwbLog(r.a+" ↔ "+r.b+" · "+r.detail,true);
        renderRow(index);
        progress->setValue(++done);
        if(stopped) break;
      }
      if(stopped) for(int index:indices) {
        auto& r=batch->rows[index];
        if(!r.measured && !r.failed) {r.failed=true;r.state=tr("未完成");renderRow(index);}
      }
      progress->hide();
    }
    update();
    if(!offsetError.isEmpty()) {
      status->setText(offsetError);
      QMessageBox::critical(this,tr("标定补偿超限"),offsetError);
      return;
    }
    status->setText(stopped?tr("已停止，可重试未完成项。原补偿未改变。"):
      tr("采集结束。悬停状态栏查看详情，确认曲线后点击「保存并应用」。"));
  };
  connect(start,&QPushButton::clicked,page,[=,this]{
    if(projectBusy()) {status->setText(tr("请先停止定位并等待其他设备任务结束。"));return;}
    if(!discard()) return;
    rebuild(true);
    QVector<int> indices;
    for(int i=0;i<batch->rows.size();++i) if(batch->rows[i].valid()) indices<<i;
    run(indices);
  });
  connect(retry,&QPushButton::clicked,page,[=]{
    rebuild(false);
    if(!retry->isEnabled())return;
    QVector<int> indices;
    for(int i=0;i<batch->rows.size();++i) if(batch->rows[i].failed) indices<<i;
    run(indices);
  });
  connect(manual,&QPushButton::clicked,page,[=,this]{
    rebuild(false);
    if(projectBusy()) {status->setText(tr("请先停止定位并等待其他设备任务结束。"));return;}
    if(!manual->isEnabled()) return;
    const auto signature=batch->signature;
    QDialog dlg(this);
    dlg.setWindowTitle(tr("手动补充标定"));
    auto* form=new QFormLayout(&dlg);
    auto* a=new QComboBox;
    auto* b=new QComboBox;
    for(auto* box:{a,b}) box->addItems(batch->stations);
    b->setCurrentIndex(1);
    auto* distance=new QDoubleSpinBox;
    distance->setDecimals(3);
    distance->setRange(0,1000);
    distance->setValue(1);
    distance->setSuffix(" m");
    form->addRow(tr("初始基站 A"),a);
    form->addRow(tr("初始基站 B"),b);
    form->addRow(tr("已知间距"),distance);
    form->addRow(new QLabel(tr("请使用独立量取的实际间距。确定后开始测距。")));
    auto* buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel);
    form->addRow(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dlg,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dlg,&QDialog::reject);
    if(dlg.exec()!=QDialog::Accepted) return;
    rebuild(false);
    if(!manual->isEnabled() || signature!=batch->signature || projectBusy()) return;
    QString first=a->currentText(),second=b->currentText();
    if(first==second){status->setText(tr("请选择两台不同的初始基站。"));return;}
    if(first>second) std::swap(first,second);
    const int mm=qRound(distance->value()*1000);
    for(int i=0;i<batch->rows.size();++i) {
      auto& r=batch->rows[i];
      if(r.a!=first || r.b!=second || r.mm!=mm) continue;
      if(r.measured>0 && !r.applied) {status->setText(tr("这组基站在该距离已有结果，请勿重复采集。"));return;}
      r.manual=true;
      r.applied=false;
      run({i});
      return;
    }
    batch->rows.append({first,second,mm,true});
    draw();
    run({int(batch->rows.size()-1)});
  });
  const auto knots=[=,this]{
    QMap<int,CurveKnot> points;
    if(!batch->dirty || !batch->automatic) for(const auto& value:appliedCalibration_) {
      const auto e=value.toObject();
      if(e["channel"].toInt()!=fusionChannel_) continue;
      const double ref=e["coord_meters"].toDouble();
      points.insert(qRound(ref*1000),{ref,e["query_meters"].toDouble(e["actual_meters"].toDouble()),
        e["offset_meters"].toDouble(),e.contains("query_meters")?tr("已应用"):tr("旧版")});
    }
    if(batch->dirty) for(const auto& g:batch->groups()) {
      const auto point=distance_profile::combine(g.second);
      const double ref=g.first/1000.0;
      points.insert(g.first,{ref,point.measured,ref-point.measured,tr("本次 %1 / %2").arg(point.used).arg(point.total)});
    }
    return points.values();
  };
  auto choice=std::make_shared<QPair<QString,distance_profile::Model>>();
  const auto options=[=,this](bool prompt,distance_profile::Model& model){
    const auto epoch=projectEpoch_;
    const auto ch=fusionChannel_;
    distance_profile::Knots points;
    QString signature=epoch+"-"+QString::number(ch);
    bool legacy=false;
    for(auto k:knots()){
      points[k.raw]=k.offset;
      legacy|=k.source==tr("旧版");
      signature+=":"+QString::number(k.raw,'g',17)+","+QString::number(k.offset,'g',17);
    }
    auto applied=range_panel::fromEntries(appliedCalibration_,ch);
    signature+=QString::fromStdString(applied.encode());
    if(choice->first==signature) model=choice->second;
    else {
      model=applied;
      if(batch->dirty){
        bool existing=false;
        for(auto e:appliedCalibration_) if(e.toObject()["channel"].toInt()==ch)existing=true;
        if(!existing && points.size()>1){model.mode=1;model.varyA=model.varyB=true;}
        if(!model.fit(points)){
          if(existing && model.mode){status->setText(tr("当前数据不足以拟合，请补充不同距离的标定点。"));return false;}
          model={};
        }
      }
    }
    if(prompt && !range_panel::configure(page,points,model))return false;
    if(epoch!=projectEpoch_ || ch!=fusionChannel_ || projectBusy()) return false;
    if(legacy && model.mode){status->setText(tr("旧版点没有原始测距，请重新自动标定后拟合。"));return false;}
    *choice={signature,model};
    return true;
  };
  connect(curve,&QPushButton::clicked,page,[=,this]{
    distance_profile::Model model;
    if(!options(true,model))return;
    if(batch->dirty){status->setText(range_panel::formula(model)+tr(" · 点击保存并应用"));return;}
    if(model.encode()==range_panel::fromEntries(appliedCalibration_,fusionChannel_).encode())return;
    if(QMessageBox::question(page,tr("补偿设置"),tr("将新曲线应用于当前通道？已有定位坐标保留，建议随后整网重算。"))!=QMessageBox::Yes)return;
    QScopedValueRollback<bool> guard(fusionRowsRunning_,true);
    status->setText(setRangeModel(fusionChannel_,QString::fromStdString(model.encode()))?tr("已应用 · ")+range_panel::formula(model):tr("未确认应用，请检查工程连接和标定快照。"));
  });
  connect(save,&QPushButton::clicked,page,[=,this]{
    rebuild(false);
    if(!save->isEnabled() || projectBusy()) {status->setText(tr("请检查基站状态，停止定位并等待其他任务结束。"));return;}
    QJsonArray pairs;
    int incomplete=0;
    for(const auto& r:batch->rows) {
      if(r.applied) continue;
      if(!r.measured) {if(r.failed) ++incomplete;continue;}
      pairs.append(QJsonObject{{"a",r.a.right(6)},{"b",r.b.right(6)},{"distance",r.mm/1000.0},{"samples",r.samples},{"rounds",r.plannedRounds}});
    }
    const auto groups=batch->groups();
    QSet<double> seen;
    for(const auto& k:knots()) {
      if(seen.contains(k.raw)) {status->setText(tr("不同参考间距得到相同实测距离，请重新标定。"));return;}
      seen.insert(k.raw);
    }
    const auto epoch=projectEpoch_;
    distance_profile::Model model;
    if(!options(false,model))return;
    const auto prompt=range_panel::formula(model)+(model.extend?tr(" · 继续外推\n"):tr(" · 最近端点补偿\n"))+(batch->automatic?tr("将替换通道 %1 的整条曲线，包括旧的手动补点。"):
        tr("将补充通道 %1 的曲线，同一参考间距的旧值会被替换。")).arg(fusionChannel_)
        +tr("\n本次 %1 组成功，%2 组未完成，汇总为 %3 个距离点。确认保存并应用？").arg(pairs.size()).arg(incomplete).arg(groups.size());
    if(QMessageBox::question(this,tr("应用标定"),prompt,QMessageBox::Yes|QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes) return;
    rebuild(false);
    if(!save->isEnabled() || projectBusy() || epoch!=projectEpoch_) return;
    {
      QScopedValueRollback<bool> busy(fusionRowsRunning_,true);
      update();
      QProgressDialog wait(tr("正在保存标定结果…"),QString(),0,0,this);
      wait.setCancelButton(nullptr);
      wait.setWindowModality(Qt::ApplicationModal);
      wait.show();
      const bool ok=calibrationRequest("apply_distance_profile",{{"channel",fusionChannel_},{"replace",batch->automatic},{"pairs",pairs},{"range_model",QString::fromStdString(model.encode())}});
      const auto result=fusionReply_["result"].toObject();
      const auto snapshot=result["snapshot"].toObject();
      if(!ok || projectEpoch_!=epoch || result["scope_epoch"].toString()!=epoch ||
         result["count"].toInt()!=groups.size() || !snapshot["entries"].isArray()) {
        status->setText(tr("未确认应用，请重新同步并核对曲线。%1").arg(fusionReply_["error"].toObject()["message"].toString()));
        if(fusionReply_.isEmpty() || ok) projectReady_=false;
      } else if(!projectRoot_.isEmpty() && !storeCalibrationSnapshot(this,workRoot(),snapshot)) {
        projectReady_=false;
        status->setText(tr("后端已应用，工程快照保存失败。请检查目录并重新同步。"));
      } else {
        appliedCalibration_=snapshot["entries"].toArray();
        QSettings settings(workSettings(),QSettings::IniFormat);
        settings.setValue("globalCalibration/channel",fusionChannel_);
        settings.sync();
        batch->dirty=false;
        batch->automatic=false;
        for(auto& r:batch->rows) if(r.measured>0) {
          r.applied=true;
          r.state=tr("已应用");
        }
        draw();
        status->setText(tr("通道 %1 已应用 %2 个标定点，可使用独立复测检查误差。").arg(fusionChannel_).arg(groups.size()));
        if(settings.status()!=QSettings::NoError)status->setText(tr("已应用补偿，但通道偏好保存失败。"));
      }
    }
    update();
  });
}
