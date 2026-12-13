#pragma once

// ConstraintPanel.h —— uwb_view 库内部的"约束配置面板"控件（不进对外头 UwbView.h）。
//
// 背景：交付物 2 当初去掉了原软件的约束选择 UI，约束改由宿主 setConfig 下发。
// 实际现场需要运行时切换约束模式（自由空间/平面/拱形/墙面），故把这套 UI 做回库内，
// 让所有宿主自动获得，无需宿主再实现。
//
// 设计：本控件仅库内使用，可自由用 Qt / uwb:: 类型。对外只通过 configChanged 信号
// 把一份 uwb::ConstraintConfig 交出去，由 UwbView 负责重新 setConfig + 持久化。
// 字段语义与默认值参照原 MainWindow::parseConstraintConfig / updateConstraintEditorState。

#include "uwb/UwbSolveTypes.h"   // uwb::ConstraintConfig / SurfaceMode（纯标准 C++）

#include <QWidget>

class QComboBox;
class QDoubleSpinBox;
class QLineEdit;
class QLabel;
class QPushButton;

// 约束配置面板：一排模式下拉 + 动态参数框 + 应用按钮 + 拱形辅助（H,Lx→R）。
class ConstraintPanel : public QWidget {
    Q_OBJECT

public:
    explicit ConstraintPanel(QWidget* parent = nullptr);

    // 用一份配置回填面板控件（构造后从 QSettings 恢复上次值时调用）。
    void setConfig(const uwb::ConstraintConfig& cfg);

    // 读取当前面板控件组成的配置（点"应用"或需要落盘时用）。
    uwb::ConstraintConfig currentConfig() const;

signals:
    // 点"应用"且参数合法时发出，携带最新配置。
    void configChanged(const uwb::ConstraintConfig& cfg);

private slots:
    void onModeChanged();       // 模式切换 → 动态显隐/禁用参数框
    void onApplyClicked();      // 应用 → 校验 + 发 configChanged
    void onComputeArchR();      // 拱形辅助：R=(H²+Lx²)/(2H)

private:
    // 下拉 index ↔ SurfaceMode。顺序：0 自由空间 / 1 平面 / 2 拱形 / 3 墙面。
    static uwb::SurfaceMode indexToMode(int index);
    static int              modeToIndex(uwb::SurfaceMode mode);
    static QString          modeText(uwb::SurfaceMode mode);

    void refreshFieldStates();  // 依当前模式启停/改标签（照抄 updateConstraintEditorState）

    QComboBox*   modeCombo_   = nullptr;

    QLabel*      hLabel_      = nullptr;   // H / 平面高度 z0
    QLineEdit*   hEdit_       = nullptr;
    QLabel*      rLabel_      = nullptr;   // 半宽 a（Arch）
    QLineEdit*   rEdit_       = nullptr;
    QLabel*      bLabel_      = nullptr;   // 半高 b（Arch 椭圆）
    QLineEdit*   bEdit_       = nullptr;
    QLabel*      lxLabel_     = nullptr;   // 拱形辅助 Lx
    QLineEdit*   lxEdit_      = nullptr;
    QPushButton* computeRBtn_ = nullptr;   // H,Lx → R
    QLabel*      sigmaLabel_  = nullptr;   // 约束先验 sigma
#ifdef DSS_UWB_ONLY
    QDoubleSpinBox* sigmaEdit_ = nullptr;
#else
    QLineEdit*   sigmaEdit_   = nullptr;
#endif
    QLabel*      bwLabel_     = nullptr;   // 带宽死区
    QLineEdit*   bwEdit_      = nullptr;
    QLabel*      wallYLabel_  = nullptr;   // 墙面 Y
    QLineEdit*   wallYEdit_   = nullptr;
    QLabel*      wallPxLabel_ = nullptr;   // 墙面自动分组阈值 wallProximity
    QLineEdit*   wallPxEdit_  = nullptr;
    QLabel*      tiltLabel_   = nullptr;   // 隧道倾角
    QLineEdit*   tiltEdit_    = nullptr;

    QPushButton* applyBtn_    = nullptr;
    QLabel*      statusLabel_ = nullptr;   // 应用后提示"约束已更新，正在重新累积测距…"
};
