void AppWindow::installDistanceRows(QWidget* page) {
  auto* layout=static_cast<QVBoxLayout*>(page->layout());
  const QVector<int> presets{0,3,6,9,12,15,18,21};
  const int customRow=int(presets.size());
  auto* table=new QTableWidget(customRow+1,6,page);
  table->setHorizontalHeaderLabels({tr("实际间距 (m)"),tr("UUID A"),tr("UUID B"),tr("补偿值 (m)"),tr("数值来源"),tr("操作")});
  table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  table->verticalHeader()->hide();table->verticalHeader()->setDefaultSectionSize(48);
  table->setAlternatingRowColors(true);
  layout->insertWidget(1,table,8);
  auto* custom=new QDoubleSpinBox;
  custom->setDecimals(3);custom->setRange(0,1000);custom->setSingleStep(0.001);
  custom->setKeyboardTracking(false);custom->setPrefix(tr("自定义 "));
  const auto duplicate=[custom,presets]{
    const int mm=qRound(custom->value()*1000);
    return mm%1000==0 && presets.contains(mm/1000);
  };
  table->setCellWidget(customRow,0,custom);
  struct Row { QComboBox *a,*b; QLineEdit* value; QLabel* source; QPushButton* start; };
  QVector<Row> rows;
  QSettings store(workSettings(),QSettings::IniFormat);
  const auto saved=QJsonDocument::fromJson(store.value("globalCalibration/v2",store.value("globalCalibration/v1")).toByteArray()).array();
  QMap<int,QJsonObject> byDistance;
  for(const auto& item:saved){
    auto record=item.toObject();
    const double meters=record["distance"].toDouble(-1);
    if(meters>=0 && meters<=1000) byDistance.insert(qRound(meters*1000),record);
  }
  custom->setValue(saved.isEmpty()?22:saved.last().toObject()["distance"].toDouble(22));
  auto distance=[custom,presets,customRow](int i){return i==customRow?custom->value():double(presets.at(i));};
  auto id=[](QComboBox* box){return box->property("selectedKey").toString();};
  for(int i=0;i<=customRow;i++) {
    if(i<customRow){auto* label=new QLabel(QString::number(presets.at(i)));label->setAlignment(Qt::AlignCenter);table->setCellWidget(i,0,label);}
    Row r{new QComboBox,new QComboBox,new QLineEdit,new QLabel,new QPushButton(tr("标定"))};rows<<r;
    table->setCellWidget(i,1,r.a);table->setCellWidget(i,2,r.b);table->setCellWidget(i,3,r.value);table->setCellWidget(i,4,r.source);table->setCellWidget(i,5,r.start);
    const auto data=byDistance.value(qRound(distance(i)*1000));
    r.a->setProperty("selectedKey",data["a"].toString());r.b->setProperty("selectedKey",data["b"].toString());
    r.value->setPlaceholderText(tr("可手动输入"));r.source->setText(tr("未标定"));r.source->setAlignment(Qt::AlignCenter);
    if(data["offset"].isDouble()){
      double bias=data["offset"].toDouble();r.value->setText(QString::number(bias,'f',6));r.source->setText(data["source"].toString());
      r.source->setText(data["source"].toString().startsWith(tr("手动"))?tr("手动草稿"):tr("历史记录"));
    }
    auto reset=[r]{r.value->clear();r.source->setText(tr("未标定"));r.start->setProperty("failed",false);};
    for(auto* box:{r.a,r.b})connect(box,&QComboBox::currentIndexChanged,page,[=](int){if(id(box)!=box->currentData().toString()){box->setProperty("selectedKey",box->currentData().toString());r.start->setProperty("failed",false);}});
    if(i==customRow)connect(custom,&QDoubleSpinBox::valueChanged,page,reset);
    connect(r.value,&QLineEdit::textEdited,page,[r](const QString& text){r.source->setText(text.trimmed().isEmpty()?tr("未标定"):tr("手动草稿"));r.start->setProperty("failed",false);});
  }
  auto refresh=[this,rows,id,duplicate]{
    if(fusionSampling_)return;
    QStringList online;
    if(sock_ && sock_->state()==QAbstractSocket::ConnectedState)for(auto it=tunnelOnlineIps_.cbegin();it!=tunnelOnlineIps_.cend();++it){
      const auto d=tunnelDevices_.value(it.key());
      if(d.confirmed && d.role!=TunnelRole::Robot && lastSensors_.contains(it.value()) && !tunnelConflictingKeys_.contains(it.key()) && !tunnelDuplicateUuidKeys_.contains(it.key()) && !tunnelUuidUpdates_.contains(it.value())) online<<it.key();
    }
    for(const auto& r:rows){
      for(auto* box:{r.a,r.b}){
        if(box->view()->isVisible()||box->property("available")==QVariant(online))continue;
        QSignalBlocker block(box);box->setProperty("available",online);box->clear();box->addItem(tr("选择已确认基站"),QString());
        for(const auto& key:online)box->addItem(key,key);
        int index=box->findData(id(box));box->setCurrentIndex(index);
        if(index<0)box->setPlaceholderText(tr("不可用：%1").arg(id(box)));
        box->setToolTip(id(box));
      }
      r.start->setEnabled((r.start!=rows.last().start || !duplicate()) && online.contains(id(r.a))&&online.contains(id(r.b))&&id(r.a)!=id(r.b));
    }
  };
  connect(custom,&QDoubleSpinBox::valueChanged,page,[=]{
    if(duplicate())rows.last().source->setText(tr("请用预设行"));
    refresh();
  });
  auto* timer=new QTimer(page);connect(timer,&QTimer::timeout,page,[page,refresh]{if(page->isVisible())refresh();});timer->start(750);refresh();
  auto* bar=new QHBoxLayout;layout->insertLayout(2,bar);
  auto button=[bar](QString text){auto* b=new QPushButton(text);bar->addWidget(b);return b;};
  auto* channel=new QSpinBox;channel->setRange(0,255);channel->setPrefix(tr("通道 "));
  channel->setValue(store.value("globalCalibration/channel",4).toInt());fusionChannel_=channel->value();bar->addWidget(channel);
  connect(channel,&QSpinBox::valueChanged,page,[=,this](int ch){
    fusionChannel_=ch;
    for(auto r:rows){r.value->clear();r.source->setText(tr("未标定"));r.start->setProperty("failed",false);}
  });
  auto* all=button(tr("标定已选行"));auto* retry=button(tr("重试失败项"));auto* save=button(tr("保存本机表格"));
  auto* status=new QLabel(tr("自动标定由后端应用；手动输入仅存本机草稿。"));status->setWordWrap(true);bar->addWidget(status,1);
  connect(this,&AppWindow::workspaceChanged,page,[=,this]{
    QSettings cfg(workSettings(),QSettings::IniFormat);auto records=QJsonDocument::fromJson(cfg.value("globalCalibration/v2",cfg.value("globalCalibration/v1")).toByteArray()).array();
    channel->setValue(cfg.value("globalCalibration/channel",4).toInt());custom->setValue(records.isEmpty()?22:records.last().toObject()["distance"].toDouble(22));
    for(int i=0;i<rows.size();++i){auto r=rows[i];auto obj=records.size()>i?records.at(i).toObject():QJsonObject{};
      r.a->setProperty("selectedKey",obj["a"].toString());r.b->setProperty("selectedKey",obj["b"].toString());
      for(auto* box:{r.a,r.b})box->setProperty("available",QVariant());
      r.value->setText(obj["offset"].isDouble()?QString::number(obj["offset"].toDouble(),'f',6):QString());
      r.start->setProperty("failed",false);r.start->setToolTip({});r.source->setText(obj["source"].toString(tr("未标定")));
    }status->setText(tr("已加载当前工作区标定表。手动输入仅为草稿。"));refresh();
  });
  auto run=[=,this](int which){
    if(fusionRowsRunning_) return;
    refresh();int count=0,failed=0;
    QScopedValueRollback<bool> guard(fusionRowsRunning_,true);
    for(int i=0;i<rows.size();i++){
      auto r=rows[i];if(which>=0&&which!=i)continue;
      if(which==-2&&!r.start->property("failed").toBool())continue;
      if(!r.start->isEnabled())continue;
      table->scrollTo(table->model()->index(i,0));double bias=std::numeric_limits<double>::quiet_NaN();QString msg;
      bool ok=measureFusionPair(id(r.a),id(r.b),distance(i),bias,msg);
      r.start->setProperty("failed",!ok);r.start->setToolTip(msg);ui_.sys_status_texts_6->append(msg);
      if(std::isfinite(bias)){r.value->setText(QString::number(bias,'f',6));r.source->setText(tr("标定得到"));}
      if(ok){++count;}
      else {++failed;if(msg.contains(tr("取消")))break;}
    }
    status->setText(count+failed?tr("成功 %1，失败 %2。已确认的补偿按通道和距离共享。").arg(count).arg(failed):tr("没有可标定的配对，请检查在线状态及分工。"));
  };
  for(int i=0;i<rows.size();++i)connect(rows[i].start,&QPushButton::clicked,page,[run,i]{run(i);});
  connect(all,&QPushButton::clicked,page,[run]{run(-1);});connect(retry,&QPushButton::clicked,page,[run]{run(-2);});
  connect(save,&QPushButton::clicked,page,[=,this]{
    if(tunnelMeasuring_||uwbAutoSessionActive_||fusionRowsRunning_){status->setText(tr("请等待测距结束。"));return;}
    if(duplicate()){status->setText(tr("自定义间距与预设重复，请使用对应预设行并修改自定义间距。"));return;}
    QJsonArray array;
    for(int i=0;i<rows.size();i++){
      const auto r=rows[i];QString a=id(r.a),b=id(r.b);double d=distance(i);
      QJsonObject obj{{"a",a},{"b",b},{"distance",d},{"source",r.source->text()}};
      if(!r.value->text().trimmed().isEmpty()){
        bool ok=false;double v=r.value->text().toDouble(&ok);
        if(!ok||!std::isfinite(v)){
          status->setText(tr("第 %1 行：补偿值不是有效数字。").arg(i+1));table->scrollTo(table->model()->index(i,0));return;}
        obj["offset"]=v;
      }
      array.append(obj);
    }
    QSettings s(workSettings(),QSettings::IniFormat);s.setValue("globalCalibration/channel",fusionChannel_);s.setValue("globalCalibration/v2",QJsonDocument(array).toJson(QJsonDocument::Compact));s.sync();
    if(s.status()!=QSettings::NoError){status->setText(tr("保存失败"));return;}
    status->setText(tr("已保存本机表格，未改动后端补偿。"));
  });
}
