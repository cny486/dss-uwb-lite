// ConstraintPanel.cpp —— 约束配置面板实现。
// 字段/默认值/显隐规则移植自原 MainWindow::parseConstraintConfig（2750 行）
// 与 updateConstraintEditorState（3026 行）、computeArchRadius（4473 行）。

#include "ConstraintPanel.h"

#include <QComboBox>
#ifdef DSS_UWB_ONLY
#include "CompactMapButton.h"
#include <QDoubleSpinBox>
#include <QLocale>
#include <limits>
#endif
#include <QDoubleValidator>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QString>
#include <QVBoxLayout>

#include <algorithm>

namespace {
#ifdef DSS_UWB_ONLY
// Keep the compact display used by saved configurations, including values below one step.
class SigmaSpinBox : public QDoubleSpinBox {
public:
    explicit SigmaSpinBox(QWidget* parent) : QDoubleSpinBox(parent) {
        setLocale(QLocale::c());
        setDecimals(323);
        setRange(0, std::numeric_limits<double>::max());
        setSingleStep(0.001);
    }

protected:
    QString textFromValue(double value) const override {
        return QString::number(value, 'g', 10);
    }
};
#endif
// 局部小工具：从 QLineEdit 读 double，失败返回 fallback。
double readDouble(const QLineEdit* edit, double fallback) {
    if (!edit) return fallback;
    bool ok = false;
    const double v = edit->text().trimmed().toDouble(&ok);
    return ok ? v : fallback;
}
}  // namespace

ConstraintPanel::ConstraintPanel(QWidget* parent) : QWidget(parent) {
    modeCombo_ = new QComboBox(this);
    modeCombo_->addItem(QString::fromUtf8("自由空间"));   // 0 -> Disabled
    modeCombo_->addItem(QString::fromUtf8("平面"));       // 1 -> Plane
    modeCombo_->addItem(QString::fromUtf8("拱形"));       // 2 -> Arch
    modeCombo_->addItem(QString::fromUtf8("墙面"));       // 3 -> Wall

    auto* posValidator = new QDoubleValidator(this);      // 允许负值的场景另设，H/R/sigma 用非负更稳
    posValidator->setNotation(QDoubleValidator::StandardNotation);

    hLabel_  = new QLabel(QString::fromUtf8("H / 平面高度 z0"), this);
    hEdit_   = new QLineEdit(this);
    hEdit_->setValidator(new QDoubleValidator(this));

    rLabel_  = new QLabel(QString::fromUtf8("半宽 a (m)"), this);
    rEdit_   = new QLineEdit(this);
    rEdit_->setValidator(posValidator);

    bLabel_  = new QLabel(QString::fromUtf8("半高 b (m)"), this);
    bEdit_   = new QLineEdit(this);
    bEdit_->setValidator(posValidator);
    bEdit_->setToolTip(QString::fromUtf8("椭圆拱半高；留 0 或与 a 相同则退化为圆弧"));

    lxLabel_ = new QLabel(QString::fromUtf8("Lx (m)"), this);
    lxEdit_  = new QLineEdit(this);
    lxEdit_->setValidator(posValidator);
    computeRBtn_ = new QPushButton(QString::fromUtf8("H,Lx→R"), this);

    sigmaLabel_ = new QLabel(QString::fromUtf8("约束先验 sigma (m)"), this);
#ifdef DSS_UWB_ONLY
    sigmaEdit_ = new SigmaSpinBox(this);
    sigmaEdit_->setValue(0.003);
#else
    sigmaEdit_  = new QLineEdit(this);
    sigmaEdit_->setValidator(posValidator);
    sigmaEdit_->setText(QStringLiteral("0.003"));
#endif

    bwLabel_ = new QLabel(QString::fromUtf8("带宽死区"), this);
    bwEdit_  = new QLineEdit(this);
    bwEdit_->setValidator(posValidator);

    wallYLabel_ = new QLabel(QString::fromUtf8("墙面 Y"), this);
    wallYEdit_  = new QLineEdit(this);
    wallYEdit_->setValidator(new QDoubleValidator(this));

    wallPxLabel_ = new QLabel(QString::fromUtf8("分组阈值"), this);
    wallPxEdit_  = new QLineEdit(this);
    wallPxEdit_->setValidator(posValidator);

    tiltLabel_ = new QLabel(QString::fromUtf8("倾角(°)"), this);
    tiltEdit_  = new QLineEdit(this);
    tiltEdit_->setValidator(new QDoubleValidator(this));

    applyBtn_ = new QPushButton(QString::fromUtf8("应用约束"), this);
#ifdef DSS_UWB_ONLY
    modeCombo_->setObjectName(QStringLiteral("constraintMode"));
    sigmaEdit_->setObjectName(QStringLiteral("constraintSigma"));
    applyBtn_->setObjectName(QStringLiteral("applyConstraint"));
    setStyleSheet(QStringLiteral(R"(
        #constraintMode {
            min-height: 0; padding: 0 5px; margin: 0;
            border: 1px solid #d7dce2; border-radius: 4px;
            background: #fbfcfd; color: #18232e;
        }
        #constraintMode::drop-down { border: none; width: 18px; }
        #constraintMode::down-arrow { image: url(:/assets/constraint-chevron.svg); width: 10px; height: 6px; }
        #constraintMode:focus { border-color: #2675bc; }
    )"));
    const int controlHeight = modeCombo_->fontMetrics().height() + 8;
    modeCombo_->setFixedHeight(controlHeight);
    sigmaEdit_->setFixedSize(92, controlHeight);
    styleCompactMapButton(applyBtn_);
#endif
    statusLabel_ = new QLabel(QString(), this);
    statusLabel_->setStyleSheet(QStringLiteral("color:#888;"));

    // 默认值（对齐原软件缺省：拱形 sigma 0.003）
    hEdit_->setText(QStringLiteral("0"));
    rEdit_->setText(QStringLiteral("0"));
    bEdit_->setText(QStringLiteral("0"));
    lxEdit_->setText(QStringLiteral("0"));
    bwEdit_->setText(QStringLiteral("0"));
    wallYEdit_->setText(QStringLiteral("0"));
    wallPxEdit_->setText(QStringLiteral("0"));
    tiltEdit_->setText(QStringLiteral("0"));

    // ---- 布局：紧凑两行 ----
    auto* row1 = new QHBoxLayout();
    row1->addWidget(new QLabel(QString::fromUtf8("约束模式"), this));
    row1->addWidget(modeCombo_);
    row1->addWidget(hLabel_);       row1->addWidget(hEdit_);
    row1->addWidget(rLabel_);       row1->addWidget(rEdit_);
    row1->addWidget(bLabel_);       row1->addWidget(bEdit_);
    row1->addWidget(lxLabel_);      row1->addWidget(lxEdit_);
    row1->addWidget(computeRBtn_);
    row1->addWidget(sigmaLabel_);   row1->addWidget(sigmaEdit_);
    row1->addStretch();

    auto* row2 = new QHBoxLayout();
    row2->addWidget(bwLabel_);      row2->addWidget(bwEdit_);
    row2->addWidget(wallYLabel_);   row2->addWidget(wallYEdit_);
    row2->addWidget(wallPxLabel_);  row2->addWidget(wallPxEdit_);
    row2->addWidget(tiltLabel_);    row2->addWidget(tiltEdit_);
    row2->addWidget(applyBtn_);
#ifndef DSS_UWB_ONLY
    row2->addWidget(statusLabel_, /*stretch=*/1);
#endif

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(4, 2, 4, 2);
    root->setSpacing(3);
    root->addLayout(row1);
    root->addLayout(row2);
#ifdef DSS_UWB_ONLY
    statusLabel_->setWordWrap(true);
    statusLabel_->hide();
    root->addWidget(statusLabel_);
#endif

    connect(modeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) { onModeChanged(); });
    connect(computeRBtn_, &QPushButton::clicked, this, &ConstraintPanel::onComputeArchR);
    connect(applyBtn_, &QPushButton::clicked, this, &ConstraintPanel::onApplyClicked);

    modeCombo_->setCurrentIndex(modeToIndex(uwb::SurfaceMode::Arch));   // 默认拱形（隧道常用）
    refreshFieldStates();
}

uwb::SurfaceMode ConstraintPanel::indexToMode(int index) {
    switch (index) {
        case 0: return uwb::SurfaceMode::Disabled;
        case 1: return uwb::SurfaceMode::Plane;
        case 2: return uwb::SurfaceMode::Arch;
        case 3: return uwb::SurfaceMode::Wall;
        default: return uwb::SurfaceMode::Arch;
    }
}

int ConstraintPanel::modeToIndex(uwb::SurfaceMode mode) {
    switch (mode) {
        case uwb::SurfaceMode::Disabled: return 0;
        case uwb::SurfaceMode::Plane:    return 1;
        case uwb::SurfaceMode::Arch:     return 2;
        case uwb::SurfaceMode::Wall:     return 3;
        default: return 2;
    }
}

QString ConstraintPanel::modeText(uwb::SurfaceMode mode) {
    switch (mode) {
        case uwb::SurfaceMode::Disabled: return QString::fromUtf8("自由空间");
        case uwb::SurfaceMode::Plane:    return QString::fromUtf8("平面");
        case uwb::SurfaceMode::Arch:     return QString::fromUtf8("拱形");
        case uwb::SurfaceMode::Wall:     return QString::fromUtf8("墙面");
        default: return QString::fromUtf8("拱形");
    }
}

void ConstraintPanel::setConfig(const uwb::ConstraintConfig& cfg) {
    modeCombo_->setCurrentIndex(modeToIndex(cfg.mode));
    hEdit_->setText(QString::number(cfg.surfaceH, 'g', 10));
    rEdit_->setText(QString::number(cfg.surfaceA, 'g', 10));
    bEdit_->setText(QString::number(cfg.surfaceB, 'g', 10));
    const double sigma = cfg.surfaceSigma > 0.0 ? cfg.surfaceSigma : 0.003;
#ifdef DSS_UWB_ONLY
    sigmaEdit_->setValue(sigma);
#else
    sigmaEdit_->setText(QString::number(sigma, 'g', 10));
#endif
    bwEdit_->setText(QString::number(cfg.surfaceBandwidth, 'g', 10));
    wallYEdit_->setText(QString::number(cfg.wallY, 'g', 10));
    wallPxEdit_->setText(QString::number(cfg.wallProximity, 'g', 10));
    tiltEdit_->setText(QString::number(cfg.tunnelTiltDeg, 'g', 10));
    refreshFieldStates();
}

uwb::ConstraintConfig ConstraintPanel::currentConfig() const {
    uwb::ConstraintConfig cfg;
    const uwb::SurfaceMode mode = indexToMode(modeCombo_->currentIndex());
    cfg.mode = mode;
    cfg.modeText = modeText(mode).toStdString();

    if (mode == uwb::SurfaceMode::Disabled) {
        cfg.surfaceH = 0.0;
        cfg.surfaceA = 0.0;
        cfg.surfaceB = 0.0;
        cfg.surfaceSigma = 1.0;   // 对齐原软件无约束缺省
        return cfg;
    }

    cfg.surfaceH = readDouble(hEdit_, 0.0);
#ifdef DSS_UWB_ONLY
    const double sigma = sigmaEdit_->value();
#else
    const double sigma = readDouble(sigmaEdit_, 0.003);
#endif
    cfg.surfaceSigma = (sigma > 0.0) ? sigma : 0.003;
    cfg.surfaceBandwidth = std::max(0.0, readDouble(bwEdit_, 0.0));
    cfg.tunnelTiltDeg = readDouble(tiltEdit_, 0.0);
    cfg.wallY = readDouble(wallYEdit_, 0.0);
    cfg.wallProximity = readDouble(wallPxEdit_, 0.0);

    cfg.surfaceA = (mode == uwb::SurfaceMode::Arch) ? readDouble(rEdit_, 0.0) : 0.0;
    cfg.surfaceB = (mode == uwb::SurfaceMode::Arch) ? readDouble(bEdit_, 0.0) : 0.0;
    return cfg;
}

void ConstraintPanel::refreshFieldStates() {
    const uwb::SurfaceMode mode = indexToMode(modeCombo_->currentIndex());
    const bool isNone  = (mode == uwb::SurfaceMode::Disabled);
    const bool isPlane = (mode == uwb::SurfaceMode::Plane);
    const bool isArch  = (mode == uwb::SurfaceMode::Arch);
    const bool isWall  = (mode == uwb::SurfaceMode::Wall);

    // H / sigma：非自由空间可用
    hEdit_->setEnabled(!isNone);
    sigmaEdit_->setEnabled(!isNone);
    bwEdit_->setEnabled(!isNone);

    // R(a) / b / Lx / 计算按钮：仅拱形
    const bool archFields = isArch;
    rEdit_->setEnabled(archFields);
    bEdit_->setEnabled(archFields);
    lxEdit_->setEnabled(archFields);
    computeRBtn_->setEnabled(archFields);
    rLabel_->setVisible(archFields);   rEdit_->setVisible(archFields);
    bLabel_->setVisible(archFields);   bEdit_->setVisible(archFields);
    lxLabel_->setVisible(archFields);  lxEdit_->setVisible(archFields);
    computeRBtn_->setVisible(archFields);

    // 墙面/自动分组字段：拱形（可选自动分组）或墙面模式显示
    const bool wallFields = isArch || isWall;
    wallYLabel_->setVisible(wallFields);   wallYEdit_->setVisible(wallFields);
    wallPxLabel_->setVisible(wallFields);  wallPxEdit_->setVisible(wallFields);
    tiltLabel_->setVisible(wallFields);    tiltEdit_->setVisible(wallFields);

#ifdef DSS_UWB_ONLY
    hLabel_->setVisible(isArch || isWall);
    hEdit_->setVisible(isArch || isWall);
    hLabel_->setText(QStringLiteral("H (m)"));
    bwLabel_->setVisible(isArch || isWall);
    bwEdit_->setVisible(isArch || isWall);
    sigmaLabel_->setVisible(!isNone);
    sigmaEdit_->setVisible(!isNone);
#else
    hLabel_->setText(isPlane ? QString::fromUtf8("平面高度 z0")
                             : QString::fromUtf8("H / 平面高度 z0"));
#endif
}

void ConstraintPanel::onModeChanged() {
    refreshFieldStates();
}

void ConstraintPanel::onComputeArchR() {
#ifdef DSS_UWB_ONLY
    statusLabel_->show();
#endif
    bool okH = false, okLx = false;
    const double H  = hEdit_->text().trimmed().toDouble(&okH);
    const double Lx = lxEdit_->text().trimmed().toDouble(&okLx);
    if (!okH || !okLx || H <= 0.0 || Lx <= 0.0) {
        statusLabel_->setText(QString::fromUtf8("H/Lx 需为正数"));
        return;
    }
    // 椭圆拱：a = Lx（横向半跨），b = H（拱顶高度）
    rEdit_->setText(QString::number(Lx, 'f', 6));
    bEdit_->setText(QString::number(H,  'f', 6));
    statusLabel_->setText(QString::fromUtf8("a=%1 b=%2").arg(Lx, 0, 'f', 4).arg(H, 0, 'f', 4));
}

void ConstraintPanel::onApplyClicked() {
#ifdef DSS_UWB_ONLY
    statusLabel_->show();
#endif
    const uwb::ConstraintConfig cfg = currentConfig();
    statusLabel_->setText(QString::fromUtf8("约束已更新（%1），正在重新累积测距…")
                              .arg(modeText(cfg.mode)));
    emit configChanged(cfg);
}
