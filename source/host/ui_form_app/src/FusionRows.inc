#include <QButtonGroup>
#include <QPersistentModelIndex>
#include <QToolButton>

void AppWindow::installDistanceRows(QWidget* page) {
  const QVector<int> presets{0, 3, 6, 9, 12, 15, 18, 21};
  auto* layout = static_cast<QVBoxLayout*>(page->layout());
  auto* table = new QTableWidget(0, 6, page);
  table->setHorizontalHeaderLabels({tr("实际间距 (m)"), tr("UUID A"), tr("UUID B"),
                                    tr("补偿值 (m)"), tr("数值来源"), tr("操作")});
  table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
  table->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
  table->horizontalHeader()->setSectionResizeMode(5, QHeaderView::ResizeToContents);
  table->verticalHeader()->hide();
  table->verticalHeader()->setDefaultSectionSize(48);
  table->setAlternatingRowColors(true);
  layout->insertWidget(1, table, 8);

  auto* bar = new QHBoxLayout;
  layout->insertLayout(2, bar);
  auto* channel = new QSpinBox;
  channel->setRange(0, 255);
  channel->setPrefix(tr("通道 "));
  bar->addWidget(channel);
  auto* all = new QPushButton(tr("标定已选行"));
  auto* retry = new QPushButton(tr("重试失败项"));
  auto* save = new QPushButton(tr("保存本机表格"));
  bar->addWidget(all);
  bar->addWidget(retry);
  bar->addWidget(save);
  auto* status = new QLabel(tr("自动标定由后端应用；手动输入仅存本机草稿。"));
  status->setWordWrap(true);
  bar->addWidget(status, 1);

  struct Row {
    int presetMm = 0;
    QDoubleSpinBox* custom = nullptr;
    QToolButton* add = nullptr;
    QToolButton* remove = nullptr;
    QComboBox* a = new QComboBox;
    QComboBox* b = new QComboBox;
    QLineEdit* value = new QLineEdit;
    QLabel* source = new QLabel;
    QPushButton* start = new QPushButton;

    int distanceMm() const { return custom ? qRound(custom->value() * 1000) : presetMm; }
    void resetResult() const {
      value->clear();
      source->setText(AppWindow::tr("未标定"));
      start->setProperty("failed", false);
      start->setToolTip({});
    }
  };
  auto rows = std::make_shared<QVector<Row>>();
  auto* addButtons = new QButtonGroup(table);
  const auto id = [](QComboBox* box) { return box->property("selectedKey").toString(); };

  // Compare millimetres, the same keys the backend uses when replacing a calibration.
  const auto distanceCounts = [rows] {
    QHash<int, int> counts;
    for (const auto& row : *rows) ++counts[row.distanceMm()];
    return counts;
  };
  const auto refresh = [this, rows, id, distanceCounts, presets] {
    if (fusionSampling_ || fusionRowsRunning_) return;
    QStringList online;
    if (sock_ && sock_->state() == QAbstractSocket::ConnectedState) {
      for (auto it = tunnelOnlineIps_.cbegin(); it != tunnelOnlineIps_.cend(); ++it) {
        const auto d = tunnelDevices_.value(it.key());
        if (d.confirmed && d.role != TunnelRole::Robot && lastSensors_.contains(it.value()) &&
            !tunnelConflictingKeys_.contains(it.key()) && !tunnelDuplicateUuidKeys_.contains(it.key()) &&
            !tunnelUuidUpdates_.contains(it.value())) online << it.key();
      }
    }
    const auto counts = distanceCounts();
    for (const auto& row : *rows) {
      for (auto* box : {row.a, row.b}) {
        if (box->view()->isVisible() || box->property("available") == QVariant(online)) continue;
        QSignalBlocker block(box);
        box->setProperty("available", online);
        box->clear();
        box->addItem(tr("选择已确认基站"), QString());
        for (const auto& key : online) box->addItem(key, key);
        const int index = box->findData(id(box));
        box->setCurrentIndex(index);
        if (index < 0) box->setPlaceholderText(tr("不可用：%1").arg(id(box)));
        box->setToolTip(id(box));
      }
      if (row.custom) {
        row.add->setVisible(row.add == rows->last().add);
        row.remove->setVisible(rows->size() > presets.size() + 1);
      }
      const bool duplicate = row.custom && counts.value(row.distanceMm()) > 1;
      row.start->setText(duplicate ? tr("间距重复") : tr("标定"));
      row.start->setEnabled(!duplicate && online.contains(id(row.a)) &&
                            online.contains(id(row.b)) && id(row.a) != id(row.b));
    }
  };

  const auto run = [this, rows, id, table, status, refresh](int which) {
    if (fusionRowsRunning_) return;
    refresh();
    int count = 0, failed = 0;
    QScopedValueRollback<bool> guard(fusionRowsRunning_, true);
    for (int i = 0; i < rows->size(); ++i) {
      const auto& row = rows->at(i);
      if (which >= 0 && which != i) continue;
      if (which == -2 && !row.start->property("failed").toBool()) continue;
      if (!row.start->isEnabled()) continue;
      table->scrollTo(table->model()->index(i, 0));
      double bias = std::numeric_limits<double>::quiet_NaN();
      QString message;
      const bool ok = measureFusionPair(id(row.a), id(row.b), row.distanceMm() / 1000.0, bias, message);
      row.start->setProperty("failed", !ok);
      row.start->setToolTip(message);
      ui_.sys_status_texts_6->append(message);
      if (std::isfinite(bias)) {
        row.value->setText(QString::number(bias, 'f', 6));
        row.source->setText(tr("标定得到"));
      }
      if (ok) ++count;
      else {
        ++failed;
        if (message.contains(tr("取消"))) break;
      }
    }
    status->setText(count + failed ? tr("成功 %1，失败 %2。已确认的补偿按通道和距离共享。").arg(count).arg(failed)
                                   : tr("没有可标定的配对，请检查在线状态及分工。"));
  };
  connect(all, &QPushButton::clicked, page, [run] { run(-1); });
  connect(retry, &QPushButton::clicked, page, [run] { run(-2); });

  const auto appendRow = [=, this](int mm, const QJsonObject& data) {
    const int i = table->rowCount();
    table->insertRow(i);
    // Track the row through deletions above it, including for the per-row calibration button.
    const QPersistentModelIndex index(table->model()->index(i, 0));
    Row row;
    if (i < presets.size()) {
      row.presetMm = mm;
      auto* label = new QLabel(QString::number(mm / 1000));
      label->setAlignment(Qt::AlignCenter);
      table->setCellWidget(i, 0, label);
    } else {
      auto* cell = new QWidget;
      auto* controls = new QHBoxLayout(cell);
      controls->setContentsMargins(0, 0, 3, 0);
      controls->setSpacing(3);
      row.custom = new QDoubleSpinBox;
      row.custom->setDecimals(3);
      row.custom->setRange(0, 1000);
      row.custom->setSingleStep(0.001);
      row.custom->setKeyboardTracking(false);
      row.custom->setPrefix(tr("自定义 "));
      row.custom->setValue(mm / 1000.0);
      controls->addWidget(row.custom, 1);
      row.remove = new QToolButton;
      row.remove->setText(QStringLiteral("−"));
      row.remove->setAccessibleName(tr("删除自定义行"));
      row.remove->setToolTip(tr("从本机表格移除此行，已应用的补偿仍然有效"));
      row.add = new QToolButton;
      row.add->setText(QStringLiteral("+"));
      row.add->setAccessibleName(tr("新增自定义行"));
      row.add->setToolTip(tr("在下方新增自定义标定行"));
      for (auto* button : {row.remove, row.add}) {
        button->setFixedSize(26, 26);
        controls->addWidget(button);
      }
      table->setCellWidget(i, 0, cell);
      addButtons->addButton(row.add);
      connect(row.custom, &QDoubleSpinBox::valueChanged, cell, [row, refresh, status] {
        row.resetResult();
        status->clear();
        refresh();
      });
      connect(row.remove, &QToolButton::clicked, cell, [=, this] {
        if (fusionRowsRunning_ || !index.isValid() || rows->size() <= presets.size() + 1) return;
        const int removing = index.row();
        rows->removeAt(removing);
        table->removeRow(removing);
        refresh();
        status->setText(tr("已移除表格行，已应用的补偿仍然有效。点击“保存本机表格”保存更改。"));
      });
    }
    table->setCellWidget(i, 1, row.a);
    table->setCellWidget(i, 2, row.b);
    table->setCellWidget(i, 3, row.value);
    table->setCellWidget(i, 4, row.source);
    table->setCellWidget(i, 5, row.start);
    row.a->setProperty("selectedKey", data["a"].toString());
    row.b->setProperty("selectedKey", data["b"].toString());
    row.value->setPlaceholderText(tr("可手动输入"));
    row.source->setAlignment(Qt::AlignCenter);
    row.resetResult();
    if (data["offset"].isDouble()) {
      row.value->setText(QString::number(data["offset"].toDouble(), 'f', 6));
      row.source->setText(data["source"].toString().startsWith(tr("手动")) ? tr("手动草稿") : tr("历史记录"));
    }
    rows->append(row);
    for (auto* box : {row.a, row.b}) {
      connect(box, &QComboBox::currentIndexChanged, box, [box, row, refresh] {
        box->setProperty("selectedKey", box->currentData().toString());
        box->setToolTip(box->currentData().toString());
        row.start->setProperty("failed", false);
        refresh();
      });
    }
    connect(row.value, &QLineEdit::textEdited, row.value, [row](const QString& text) {
      row.source->setText(text.trimmed().isEmpty() ? tr("未标定") : tr("手动草稿"));
      row.start->setProperty("failed", false);
    });
    connect(row.start, &QPushButton::clicked, row.start, [run, index] {
      if (index.isValid()) run(index.row());
    });
  };

  connect(addButtons, &QButtonGroup::buttonClicked, page, [=, this] {
    if (fusionRowsRunning_) return;
    const auto used = distanceCounts();
    constexpr int maxMm = 1000000;
    int mm = rows->last().distanceMm() + 1000;
    while (mm <= maxMm && used.contains(mm)) mm += 1000;
    // At the upper bound, find another free distance without duplicating a preset.
    if (mm > maxMm) {
      mm = 22000;
      if (used.size() >= maxMm + 1) return;
      while (used.contains(mm)) mm = (mm + 1) % (maxMm + 1);
    }
    appendRow(mm, {});
    refresh();
    status->clear();
    table->scrollToBottom();
    auto* editor = rows->last().custom;
    editor->setFocus();
    editor->selectAll();
  });
  connect(channel, &QSpinBox::valueChanged, page, [this, rows](int ch) {
    fusionChannel_ = ch;
    for (const auto& row : *rows) row.resetResult();
  });

  const auto loadRows = [=, this] {
    QSettings settings(workSettings(), QSettings::IniFormat);
    channel->setValue(settings.value("globalCalibration/channel", 4).toInt());
    fusionChannel_ = channel->value();
    const auto saved = settings.value("globalCalibration/v2", settings.value("globalCalibration/v1"));
    const auto records = QJsonDocument::fromJson(saved.toByteArray()).array();
    QMap<int, QJsonObject> byDistance;
    QVector<int> customDistances;
    for (const auto& item : records) {
      const auto data = item.toObject();
      const double metres = data["distance"].toDouble(-1);
      if (metres < 0 || metres > 1000) continue;
      const int mm = qRound(metres * 1000);
      if (!byDistance.contains(mm) && (mm % 1000 || !presets.contains(mm / 1000)))
        customDistances.append(mm);
      byDistance.insert(mm, data);
    }
    rows->clear();
    table->setRowCount(0);
    for (int metres : presets) appendRow(metres * 1000, byDistance.value(metres * 1000));
    if (customDistances.isEmpty()) customDistances.append(22000);
    for (int mm : customDistances) appendRow(mm, byDistance.value(mm));
    refresh();
  };
  connect(this, &AppWindow::workspaceChanged, page, [loadRows, status] {
    loadRows();
    status->setText(tr("已加载当前工作区标定表。手动输入仅为草稿。"));
  });
  loadRows();
  auto* timer = new QTimer(page);
  connect(timer, &QTimer::timeout, page, [page, refresh] { if (page->isVisible()) refresh(); });
  timer->start(750);

  connect(save, &QPushButton::clicked, page, [=, this] {
    if (tunnelMeasuring_ || uwbAutoSessionActive_ || fusionRowsRunning_) {
      status->setText(tr("请等待测距结束。"));
      return;
    }
    const auto counts = distanceCounts();
    QJsonArray array;
    for (int i = 0; i < rows->size(); ++i) {
      const auto& row = rows->at(i);
      const int mm = row.distanceMm();
      if (row.custom && counts.value(mm) > 1) {
        status->setText(tr("第 %1 行间距重复，请修改自定义间距。").arg(i + 1));
        table->scrollTo(table->model()->index(i, 0));
        row.custom->setFocus();
        row.custom->selectAll();
        return;
      }
      QJsonObject obj{{"a", id(row.a)}, {"b", id(row.b)}, {"distance", mm / 1000.0}, {"source", row.source->text()}};
      if (!row.value->text().trimmed().isEmpty()) {
        bool ok = false;
        const double value = row.value->text().toDouble(&ok);
        if (!ok || !std::isfinite(value)) {
          status->setText(tr("第 %1 行补偿值无效。").arg(i + 1));
          table->scrollTo(table->model()->index(i, 0));
          return;
        }
        obj["offset"] = value;
      }
      array.append(obj);
    }
    QSettings settings(workSettings(), QSettings::IniFormat);
    settings.setValue("globalCalibration/channel", fusionChannel_);
    settings.setValue("globalCalibration/v2", QJsonDocument(array).toJson(QJsonDocument::Compact));
    settings.sync();
    status->setText(settings.status() == QSettings::NoError ? tr("本机表格已保存。") : tr("保存失败"));
  });
}
