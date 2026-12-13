#include "SetCsvDialog.h"

#include <QDateTime>
#include <QDateTimeEdit>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QSet>
#include <QTextStream>
#include <QVBoxLayout>

#include <cmath>

namespace {
constexpr double kPi = 3.14159265358979323846;

QString fmtNumber(double v) {
  return QString::number(v, 'f', 3);
}
}

SetCsvDialog::SetCsvDialog(QWidget* parent)
  : QDialog(parent) {
  //setWindowTitle(QStringLiteral("生成坐标 CSV"));
  resize(720, 520);
  buildUi();
  initDefaultValues();
}

void SetCsvDialog::buildUi() {
  auto* root = new QVBoxLayout(this);
  root->setContentsMargins(12, 12, 12, 12);
  root->setSpacing(10);

  auto* form = new QFormLayout();
  form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);

  auto* srcLayout = new QHBoxLayout();
  srcXSpin_ = new QDoubleSpinBox(this);
  srcXSpin_->setRange(-1000000000.0, 1000000000.0);
  srcXSpin_->setDecimals(3);
  srcXSpin_->setValue(0.0);
  srcYSpin_ = new QDoubleSpinBox(this);
  srcYSpin_->setRange(-1000000000.0, 1000000000.0);
  srcYSpin_->setDecimals(3);
  srcYSpin_->setValue(0.0);
  srcLayout->addWidget(new QLabel(QStringLiteral("X:"), this));
  srcLayout->addWidget(srcXSpin_);
  srcLayout->addSpacing(12);
  srcLayout->addWidget(new QLabel(QStringLiteral("Y:"), this));
  srcLayout->addWidget(srcYSpin_);
  form->addRow(QStringLiteral("SRC 坐标"), srcLayout);

  startEdit_ = new QDateTimeEdit(this);
  startEdit_->setDisplayFormat(QStringLiteral("yyyy/MM/dd HH:mm:ss:zzz"));
  startEdit_->setCalendarPopup(true);
  form->addRow(QStringLiteral("开始时间1"), startEdit_);

  endEdit_ = new QDateTimeEdit(this);
  endEdit_->setDisplayFormat(QStringLiteral("yyyy/MM/dd HH:mm:ss:zzz"));
  endEdit_->setCalendarPopup(true);
  form->addRow(QStringLiteral("结束时间1"), endEdit_);

  spacingEdit_ = new QLineEdit(this);
  spacingEdit_->setPlaceholderText(QStringLiteral("默认统一间距，例如 100"));
  spacingEdit_->setText(QStringLiteral("100"));
  form->addRow(QStringLiteral("台站间距"), spacingEdit_);

  auto* axisWidget = new QWidget(this);
  auto* axisLayout = new QHBoxLayout(axisWidget);
  axisLayout->setContentsMargins(0, 0, 0, 0);
  axisXRadio_ = new QRadioButton(QStringLiteral("沿 X 轴计算坐标"), axisWidget);
  axisYRadio_ = new QRadioButton(QStringLiteral("沿 Y 轴计算坐标"), axisWidget);
  axisXRadio_->setChecked(true);
  axisLayout->addWidget(axisXRadio_);
  axisLayout->addWidget(axisYRadio_);
  axisLayout->addStretch();
  form->addRow(QStringLiteral("坐标方向"), axisWidget);

  angleSpin_ = new QDoubleSpinBox(this);
  angleSpin_->setRange(-360.0, 360.0);
  angleSpin_->setDecimals(3);
  angleSpin_->setSuffix(QStringLiteral(" deg"));
  angleSpin_->setValue(0.0);
  form->addRow(QStringLiteral("偏移角度"), angleSpin_);

  root->addLayout(form);

  auto* uuidGroup = new QGroupBox(QStringLiteral("UUID 排序（每个 UUID 6 位，按顺序填写）"), this);
  auto* uuidLayout = new QVBoxLayout(uuidGroup);
  uuidEdit_ = new QPlainTextEdit(uuidGroup);
  uuidEdit_->setPlaceholderText(QStringLiteral("示例：\n000000,000001,000002\n或每行一个 UUID"));
  uuidEdit_->setMinimumHeight(180);
  uuidLayout->addWidget(uuidEdit_);
  root->addWidget(uuidGroup, 1);

  auto* tip = new QLabel(
    QStringLiteral("CSV 格式：首行 source,X,Y,dis；第二行 src + startTime/endTime；其后每行 UUID,X,Y,dis。"),
    this);
  tip->setWordWrap(true);
  root->addWidget(tip);

  auto* buttonBox = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
  auto* exportBtn = buttonBox->addButton(QStringLiteral("导出 CSV"), QDialogButtonBox::AcceptRole);
  connect(exportBtn, &QPushButton::clicked, this, [this]() { onExportClicked(); });
  connect(buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
  root->addWidget(buttonBox);
}

void SetCsvDialog::initDefaultValues() {
  const QDateTime now = QDateTime::currentDateTime();
  startEdit_->setDateTime(now);
  endEdit_->setDateTime(now.addSecs(5 * 60));
}

QStringList SetCsvDialog::parseUuidOrder(bool* ok, QString* errMsg) const {
  QString raw = uuidEdit_->toPlainText().trimmed();
  raw.replace(QChar(0xFF0C), QLatin1Char(','));
  raw.replace(';', ',');
  raw.replace('\n', ',');
  raw.replace('\r', ',');
  raw.replace('\t', ',');

  QStringList parts = raw.split(',', Qt::SkipEmptyParts);
  QStringList uuids;
  QSet<QString> dedup;
  QRegularExpression re(QStringLiteral("^[0-9A-Fa-f]{6}$"));

  for (QString item : parts) {
    item = item.trimmed().toUpper();
    if (item.isEmpty()) {
      continue;
    }
    if (!re.match(item).hasMatch()) {
      *ok = false;
      *errMsg = QStringLiteral("UUID 格式错误：%1（必须是 6 位十六进制）").arg(item);
      return {};
    }
    if (dedup.contains(item)) {
      *ok = false;
      *errMsg = QStringLiteral("UUID 重复：%1").arg(item);
      return {};
    }
    dedup.insert(item);
    uuids.push_back(item);
  }

  if (uuids.isEmpty()) {
    *ok = false;
    *errMsg = QStringLiteral("请至少输入一个 UUID");
    return {};
  }

  *ok = true;
  return uuids;
}

void SetCsvDialog::onExportClicked() {
  bool okSpacing = false;
  const double spacing = spacingEdit_->text().trimmed().toDouble(&okSpacing);
  if (!okSpacing || spacing <= 0.0) {
    QMessageBox::warning(this, QStringLiteral("参数错误"), QStringLiteral("台站间距必须为大于 0 的数字"));
    return;
  }

  if (startEdit_->dateTime() >= endEdit_->dateTime()) {
    QMessageBox::warning(this, QStringLiteral("参数错误"), QStringLiteral("结束时间必须晚于开始时间"));
    return;
  }

  bool okUuid = false;
  QString uuidErr;
  const QStringList uuidList = parseUuidOrder(&okUuid, &uuidErr);
  if (!okUuid) {
    QMessageBox::warning(this, QStringLiteral("参数错误"), uuidErr);
    return;
  }

  QString savePath = QFileDialog::getSaveFileName(
    this,
    QStringLiteral("导出坐标 CSV"),
    QStringLiteral("coordinate_%1.csv").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"))),
    QStringLiteral("CSV 文件 (*.csv)"));
  if (savePath.isEmpty()) {
    return;
  }

  QFile f(savePath);
  if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
    QMessageBox::warning(this, QStringLiteral("保存失败"), QStringLiteral("无法写入文件：%1").arg(savePath));
    return;
  }

  QTextStream out(&f);
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
  out.setCodec("UTF-8");
#endif

  const double srcX = srcXSpin_->value();
  const double srcY = srcYSpin_->value();
  const double baseDeg = axisXRadio_->isChecked() ? 0.0 : 90.0;
  const double theta = (baseDeg + angleSpin_->value()) * kPi / 180.0;
  const double dx = std::cos(theta);
  const double dy = std::sin(theta);

  out << "source,X,Y,dis\n";
  out << "src,"
      << fmtNumber(srcX) << ","
      << fmtNumber(srcY) << ","
      << "startTime," << startEdit_->dateTime().toString(QStringLiteral("yyyy/MM/dd HH:mm:ss:zzz")) << ","
      << "endTime," << endEdit_->dateTime().toString(QStringLiteral("yyyy/MM/dd HH:mm:ss:zzz")) << "\n";

  for (int i = 0; i < uuidList.size(); ++i) {
    const double dis = spacing * static_cast<double>(i + 1);
    const double x = srcX + dis * dx;
    const double y = srcY + dis * dy;
    const double distToSrc = std::sqrt((x - srcX) * (x - srcX) + (y - srcY) * (y - srcY));

    out << uuidList[i] << ","
        << fmtNumber(x) << ","
        << fmtNumber(y) << ","
        << fmtNumber(distToSrc) << "\n";
  }

  f.close();
  QMessageBox::information(this, QStringLiteral("导出成功"), QStringLiteral("CSV 已导出：\n%1").arg(savePath));
  accept();
}
