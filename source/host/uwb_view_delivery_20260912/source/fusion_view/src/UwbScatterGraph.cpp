#include "TunnelMapTicks.h"
#include "TunnelMapLegend.h"
#include <QRasterWindow>
#include <QValue3DAxisFormatter>
#include "UwbScatterGraph.h"

#include <QFont>
#include <QTimer>
#include <QApplication>
#include <QImage>
#include <QPainter>
#include <QPoint>
#include <QRadialGradient>
#include <QSize>
#include <QToolTip>
#include <QWidget>
#include <QtDataVisualization/Q3DCamera>
#include <QtDataVisualization/Q3DInputHandler>
#include <QtDataVisualization/Q3DScatter>
#include <QtDataVisualization/Q3DScene>
#include <QtDataVisualization/Q3DTheme>
#include <QtDataVisualization/QAbstract3DGraph>
#include <QtDataVisualization/QCustom3DItem>
#include <QtDataVisualization/QCustom3DLabel>
#include <QtDataVisualization/QScatter3DSeries>
#include <QtDataVisualization/QScatterDataProxy>
#include <QtDataVisualization/QValue3DAxis>
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>

namespace {
#ifdef DSS_UWB_ONLY
// A native child stays above the native 3D surface when the stacked page is shown.
class TunnelLegendWindow final : public QRasterWindow {
public:
    explicit TunnelLegendWindow(QWindow* graph) : QRasterWindow(graph) {
        setFlags(Qt::FramelessWindowHint | Qt::WindowTransparentForInput);
        resize(tunnelLegendSize(QFontMetrics(QApplication::font())));
        auto position = [this,graph] { setPosition(std::max(0,graph->width()-width()-12),12); };
        connect(graph,&QWindow::widthChanged,this,position);
        position();
        show();
    }
private:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setFont(QApplication::font());
        painter.setRenderHint(QPainter::Antialiasing);
        drawTunnelLegend(painter,QRect(QPoint(),size()));
    }
};

class TunnelAxisFormatter final : public QValue3DAxisFormatter {
    QValue3DAxisFormatter* createNewInstance() const override { return new TunnelAxisFormatter; }
    void recalculate() override {
        QValue3DAxisFormatter::recalculate();
        const double low = axis()->min(), span = double(axis()->max())-low;
        if (!(span > 0)) return;
        const auto ticks = TunnelMapTicks::forSpan(span);
        const double minor = ticks.step/ticks.divisions;
        const double first = std::ceil(low/minor);
        gridPositions().clear(); subGridPositions().clear(); labelPositions().clear(); labelStrings().clear();
        for (int i = 0; i <= int(std::ceil(span/minor)); ++i) {
            const double index = first+i, value = index*minor;
            const float pos = float((value-low)/span);
            if (pos > 1) break;
            if (std::fmod(index,ticks.divisions) == 0) {
                gridPositions().append(pos);
                labelPositions().append(pos);
                labelStrings().append(QString::number(value == 0 ? 0 : value,'g',6));
            } else subGridPositions().append(pos);
        }
    }
};
#endif


// ── 可视化常量 ────────────────────────────────────────────────
constexpr float kRingExtraDiameter    = 0.0f;
constexpr float kAxisPadding          = 0.35f;
constexpr float kMinAxisSpan          = 0.02f;
constexpr float kMaxAxisSpan          = 50.0f;
constexpr float kWheelZoomBase        = 0.85f;
constexpr int   kRingSegments         = 80;
constexpr float kRingPointSize        = 0.04f;
constexpr float kSquarePointSize      = 0.03f;
constexpr float kTagSquareHalfSideMeters = 0.025f;
constexpr int   kSquareEdgeSegments   = 12;
constexpr float kTwoPi               = 6.28318530717958647692f;
constexpr float kUuidLabelHeightOffset = 0.22f;
constexpr float kUuidLabelScale        = 0.16f;
// 在部分显卡/驱动组合上，自定义 3D Item/Label 可能触发 QtDataVisualization 原生崩溃。
// 如果遇到崩溃，可以通过 UI 按钮动态关闭此功能。
constexpr bool  kEnableCustom3DOverlays = true;
// 误差球会遮挡散点，默认禁用
constexpr bool  kEnableErrorSpheres = false;

// ── 实验室模式固定坐标轴参数 ─────────────────────────────────
constexpr int   kLabXSegments =  12;
constexpr float kLabXSpacing  = 1.10f;
constexpr float kLabXMin      = -6.60f;   // 6 × 1.10
constexpr float kLabXMax      =  6.60f;
constexpr int   kLabZSegments =   8;
constexpr float kLabZSpacing  = 1.14f;
constexpr float kLabZMin      = -4.56f;   // 4 × 1.14
constexpr float kLabZMax      =  4.56f;

// ── 默认模式坐标轴参数 ───────────────────────────────────────
constexpr float kDefaultAxisSpacing = 1.0f;  // 默认模式使用 1 米间距

QColor tagColorByConnectionCount(int connectionCount) {
    if (connectionCount < 0) {
        return QColor(135, 206, 250);
    }
    if (connectionCount >= 6) {
        return QColor(46, 204, 113);
    }
    if (connectionCount >= 4) {
        return QColor(241, 196, 15);
    }
    return QColor(231, 76, 60);
}

bool isFiniteQtVector3(const QVector3D &v) {
    return std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z());
}

float computeVisualErrorDiameter(double tagError) {
    // tagError 约定为“用于绘制误差圈的目标半径(米)”，CEP/R95 口径直接传入。
    const float radius = std::max(0.0f, static_cast<float>(tagError));
    return 2.0f * radius + kRingExtraDiameter;
}

QImage buildErrorSphereTexture() {
    QImage image(96, 96, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing, true);
    QRadialGradient gradient(QPointF(48.0, 48.0), 44.0, QPointF(42.0, 36.0));
    gradient.setColorAt(0.0,  QColor(70, 70, 70, 255));
    gradient.setColorAt(0.70, QColor(40, 40, 40, 255));
    gradient.setColorAt(1.0,  QColor(10, 10, 10, 255));
    painter.setBrush(gradient);
    painter.setPen(QPen(QColor(0, 0, 0, 255), 6.0));
    painter.drawEllipse(QRectF(6.0, 6.0, 84.0, 84.0));
    painter.end();
    return image;
}

// ── 自定义输入处理器：滚轮→轴缩放，左键拖拽→轴平移 ──────────────
class AxisZoomInputHandler : public Q3DInputHandler {
public:
    AxisZoomInputHandler(QObject *parent,
                         std::function<void(float)>          wheelCallback,
                         std::function<void(const QPoint &)> panCallback,
                         std::function<void(const QPoint &)> clickCallback)
        : Q3DInputHandler(parent)
        , wheelCallback_(std::move(wheelCallback))
        , panCallback_(std::move(panCallback))
        , clickCallback_(std::move(clickCallback)) {}

protected:
    void wheelEvent(QWheelEvent *event) override {
        if (event == nullptr) return;
        const QPoint delta = event->angleDelta();
        if (!delta.isNull() && wheelCallback_) {
            wheelCallback_(static_cast<float>(delta.y()) / 120.0f);
        }
        event->accept();
    }

    void mousePressEvent(QMouseEvent *event, const QPoint &mousePos) override {
        if (event != nullptr && event->button() == Qt::LeftButton) {
            isPanning_    = true;
            hasDragged_   = false;
            pressPos_     = mousePos;
            lastMousePos_ = mousePos;
            event->accept();
            return;
        }
        Q3DInputHandler::mousePressEvent(event, mousePos);
    }

    void mouseMoveEvent(QMouseEvent *event, const QPoint &mousePos) override {
        if (event != nullptr && isPanning_ && (event->buttons() & Qt::LeftButton)) {
            const QPoint delta = mousePos - lastMousePos_;
            // 移动超过 5px 才算拖拽
            if (!hasDragged_) {
                const QPoint totalDelta = mousePos - pressPos_;
                if (std::abs(totalDelta.x()) > 5 || std::abs(totalDelta.y()) > 5) {
                    hasDragged_ = true;
                }
            }
            lastMousePos_ = mousePos;
            if (hasDragged_ && !delta.isNull() && panCallback_) {
                panCallback_(delta);
            }
            event->accept();
            return;
        }
        Q3DInputHandler::mouseMoveEvent(event, mousePos);
    }

    void mouseReleaseEvent(QMouseEvent *event, const QPoint &mousePos) override {
        if (event != nullptr && event->button() == Qt::LeftButton) {
            if (!hasDragged_ && clickCallback_ && !suppressRelease_) {
                const unsigned int generation=++clickGeneration_;
                QTimer::singleShot(QApplication::doubleClickInterval(), this, [this,generation,mousePos]{if(generation==clickGeneration_ && clickCallback_)clickCallback_(mousePos);});
            }
            suppressRelease_=false;
            isPanning_  = false;
            hasDragged_ = false;
            event->accept();
            return;
        }
        Q3DInputHandler::mouseReleaseEvent(event, mousePos);
    }

    void mouseDoubleClickEvent(QMouseEvent *event) override {
        ++clickGeneration_;suppressRelease_=true;
        Q3DInputHandler::mouseDoubleClickEvent(event);
    }
private:
    unsigned int clickGeneration_=0;
    bool suppressRelease_=false;
    std::function<void(float)>             wheelCallback_;
    std::function<void(const QPoint &)>    panCallback_;
    std::function<void(const QPoint &)>    clickCallback_;
    bool   isPanning_    = false;
    bool   hasDragged_   = false;
    QPoint pressPos_;
    QPoint lastMousePos_;
};

} // namespace

// ── UwbScatterGraph ───────────────────────────────────────────

UwbScatterGraph::UwbScatterGraph(QObject *parent)
    : QObject(parent)
{
    // ── 创建 Q3DScatter ──
    scatter_ = new Q3DScatter();
    // createWindowContainer owns its QWindow. The container may be destroyed
    // before this controller when hosted by a different parent layout.
    connect(scatter_,&QObject::destroyed,this,[this]{
        scatter_=nullptr;container_=nullptr;hammerLabelItem_=nullptr;hammerStarItem_=nullptr;
        uuidLabelItems_.clear();errorItems_.clear();markItems_.clear();++pickToken_;
    });
    scatter_->activeTheme()->setType(Q3DTheme::ThemeQt);
    scatter_->setShadowQuality(QAbstract3DGraph::ShadowQualityNone);
    scatter_->scene()->activeCamera()->setCameraPreset(Q3DCamera::CameraPresetDirectlyAbove);
    scatter_->setOrthoProjection(false);
    scatter_->setSelectionMode(QAbstract3DGraph::SelectionItem);

    // ── 坐标轴 ──
    xAxis_ = new QValue3DAxis;
    yAxis_ = new QValue3DAxis;
    zAxis_ = new QValue3DAxis;

#ifdef DSS_UWB_ONLY
    for (auto* axis : {xAxis_,yAxis_,zAxis_}) axis->setFormatter(new TunnelAxisFormatter);
    xAxis_->setTitle(QStringLiteral("横向 X（m）"));
    zAxis_->setTitle(QStringLiteral("隧道纵向 Y（m）"));
    yAxis_->setTitle(QStringLiteral("高度 Z（m）"));
#else
    xAxis_->setTitle(QStringLiteral("X / m"));
    yAxis_->setTitle(QStringLiteral("Z / m"));   // 图表 Y 轴（垂直）= 物理 Z（高度）
    zAxis_->setTitle(QStringLiteral("Y / m"));   // 图表 Z 轴（深度）= 物理 Y（地面）
#endif
    xAxis_->setTitleVisible(true);
    yAxis_->setTitleVisible(true);
    zAxis_->setTitleVisible(true);
    xAxis_->setLabelFormat(QStringLiteral("%.3f"));
    yAxis_->setLabelFormat(QStringLiteral("%.3f"));
    zAxis_->setLabelFormat(QStringLiteral("%.3f"));

    // 初始范围仅用于界面首次显示；运行后会按数据自适应更新
    xAxis_->setRange(-6.0f, 6.0f);
    yAxis_->setRange(0.0f,  6.0f);
    zAxis_->setRange(-4.0f, 4.0f);

    scatter_->setAxisX(xAxis_);
    scatter_->setAxisY(yAxis_);
    scatter_->setAxisZ(zAxis_);

    // ── 自定义输入处理器 ──
    axisInputHandler_ = new AxisZoomInputHandler(
        scatter_,
        [this](float steps)              { onAxisWheelSteps(steps); },
        [this](const QPoint &pixelDelta) { applyAxisPan(pixelDelta); },
        [this](const QPoint &screenPos)  { onGraphClicked(screenPos); });
    scatter_->setActiveInputHandler(axisInputHandler_);

    // ── 散点系列 ──
    stationSeries_ = new QScatter3DSeries;
    stationSeries_->setName(QStringLiteral("已知基站"));
    stationSeries_->setItemLabelFormat(QStringLiteral("基站 @xLabel, @zLabel, @yLabel"));
#ifdef DSS_UWB_ONLY
    stationSeries_->setBaseColor(QColor("#dc322f"));
    stationSeries_->setMesh(QAbstract3DSeries::MeshCube);
#else
    stationSeries_->setBaseColor(QColor(220, 50, 47));
#endif
    stationSeries_->setItemSize(0.16f);

    tagSeriesGreen_ = new QScatter3DSeries;
    tagSeriesGreen_->setName(QStringLiteral("从机定位结果(>=6)"));
    tagSeriesGreen_->setItemLabelFormat(QStringLiteral("从机 @xLabel, @zLabel, @yLabel"));
    tagSeriesGreen_->setBaseColor(QColor(46, 204, 113));
    tagSeriesGreen_->setItemSize(0.16f);
    tagSeriesGreen_->setVisible(true);

    tagSeriesYellow_ = new QScatter3DSeries;
    tagSeriesYellow_->setName(QStringLiteral("从机定位结果(4-5)"));
    tagSeriesYellow_->setItemLabelFormat(QStringLiteral("从机 @xLabel, @zLabel, @yLabel"));
    tagSeriesYellow_->setBaseColor(QColor(241, 196, 15));
    tagSeriesYellow_->setItemSize(0.16f);
    tagSeriesYellow_->setVisible(true);

    tagSeriesRed_ = new QScatter3DSeries;
    tagSeriesRed_->setName(QStringLiteral("从机定位结果(<4)"));
    tagSeriesRed_->setItemLabelFormat(QStringLiteral("从机 @xLabel, @zLabel, @yLabel"));
    tagSeriesRed_->setBaseColor(QColor(231, 76, 60));
    tagSeriesRed_->setItemSize(0.16f);
    tagSeriesRed_->setVisible(true);

    tagSeriesDefault_ = new QScatter3DSeries;
    tagSeriesDefault_->setName(QStringLiteral("从机定位结果(未知连接数)"));
    tagSeriesDefault_->setItemLabelFormat(QStringLiteral("从机 @xLabel, @zLabel, @yLabel"));
    tagSeriesDefault_->setBaseColor(QColor(135, 206, 250));
    tagSeriesDefault_->setItemSize(0.16f);
    tagSeriesDefault_->setVisible(true);

    tagSquareSeries_ = new QScatter3DSeries;
    tagSquareSeries_->setName(QStringLiteral("从机5cm方形标记"));
    tagSquareSeries_->setItemLabelFormat(QStringLiteral(""));
    tagSquareSeries_->setBaseColor(QColor(35, 35, 35));
    tagSquareSeries_->setItemSize(kSquarePointSize);
    tagSquareSeries_->setVisible(true);

    errorRingSeries_ = new QScatter3DSeries;
    errorRingSeries_->setName(QStringLiteral("误差圈"));
    errorRingSeries_->setBaseColor(QColor(0, 0, 0));
    errorRingSeries_->setItemSize(kRingPointSize);

    // 震源/锤击点：实心球，尺寸与从机一致(0.16)，醒目橙黄色
    hammerSeries_ = new QScatter3DSeries;
    hammerSeries_->setName(QStringLiteral("震源"));
    hammerSeries_->setItemLabelFormat(QStringLiteral("震源 @xLabel, @zLabel, @yLabel"));
    hammerSeries_->setBaseColor(QColor(255, 140, 0));
    hammerSeries_->setItemSize(0.16f);
    hammerSeries_->setVisible(true);

    scatter_->addSeries(stationSeries_);
#ifdef DSS_UWB_ONLY
    candidateSeries_ = new QScatter3DSeries;
    candidateSeries_->setBaseColor(QColor("#b86d12"));
    candidateSeries_->setMesh(QAbstract3DSeries::MeshCube);
    candidateSeries_->setMeshRotation(QQuaternion::fromAxisAndAngle(0, 0, 1, 45));
    candidateSeries_->setItemSize(0.16f);
    candidateSeries_->setName(QStringLiteral("待确认坐标"));
    scatter_->addSeries(candidateSeries_);
    confirmedSeries_ = new QScatter3DSeries;
    confirmedSeries_->setName(QStringLiteral("已确认推进基站"));
    confirmedSeries_->setBaseColor(QColor("#167d75"));
    confirmedSeries_->setMesh(QAbstract3DSeries::MeshCube);
    confirmedSeries_->setItemSize(0.16f);
    scatter_->addSeries(confirmedSeries_);
    optimizedSeries_=new QScatter3DSeries;
    optimizedSeries_->setName(QStringLiteral("联合优化"));
    optimizedSeries_->setBaseColor(QColor("#28a745"));
    optimizedSeries_->setMesh(QAbstract3DSeries::MeshSphere);
    optimizedSeries_->setItemSize(0.16f);
    scatter_->addSeries(optimizedSeries_);
#endif
    scatter_->addSeries(tagSeriesGreen_);
    scatter_->addSeries(tagSeriesYellow_);
    scatter_->addSeries(tagSeriesRed_);
    scatter_->addSeries(tagSeriesDefault_);
    scatter_->addSeries(tagSquareSeries_);
    scatter_->addSeries(errorRingSeries_);
    scatter_->addSeries(hammerSeries_);

    setYawAngle(0.0f);
    updateAxisPresentation();
}

UwbScatterGraph::~UwbScatterGraph() {
    if(!scatter_)return;
    // 先清除依赖 scatter_ 的覆盖物，再销毁 scatter_
    if (hammerLabelItem_ != nullptr && scatter_ != nullptr) {
        scatter_->releaseCustomItem(hammerLabelItem_);
        delete hammerLabelItem_;
        hammerLabelItem_ = nullptr;
    }
    if (hammerStarItem_ != nullptr && scatter_ != nullptr) {
        scatter_->releaseCustomItem(hammerStarItem_);
        delete hammerStarItem_;
        hammerStarItem_ = nullptr;
    }
    clearUuidLabelItems();
    clearErrorItems();
    delete scatter_;
}

QWidget *UwbScatterGraph::getGraphContainer(QWidget *parentWidget) {
    if (container_ == nullptr) {
        container_ = QWidget::createWindowContainer(scatter_, parentWidget);
#ifdef DSS_UWB_ONLY
        new TunnelLegendWindow(scatter_);
#endif
        container_->setMinimumSize(QSize(800, 600));
        container_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        container_->setFocusPolicy(Qt::StrongFocus);
    }
    return container_;
}

void UwbScatterGraph::setLabMode(bool enabled) {
    if(labMode_==enabled)return;
    labMode_ = enabled;
    if (!enabled) {
        // 退出实验室模式：恢复初始默认范围，等待下次 updateData 重新自适应
        xAxis_->setRange(-6.0f, 6.0f);
        zAxis_->setRange(-4.0f, 4.0f);
    }
    // 实验室模式下不在这里设置范围，而是在 updateData 中根据数据自适应
    updateAxisPresentation();
}

void UwbScatterGraph::setUuidLabelsEnabled(bool enabled) {
    uuidLabelsEnabled_ = enabled;

    // 如果禁用，立即清除现有标签
    if (!enabled) {
        clearUuidLabelItems();
    }
    // 如果启用，需要重新调用 updateData 来显示标签
    // 这里不做处理，等待下次 updateData 调用
}

void UwbScatterGraph::setErrorCirclesEnabled(bool enabled) {
    errorCirclesEnabled_ = enabled;
    if (errorRingSeries_ != nullptr) {
        errorRingSeries_->setVisible(enabled);
    }
    if (!enabled) {
        clearErrorItems();
    }
}

void UwbScatterGraph::setHammerPoint(const QVector3D &point, const QString &label, bool enabled) {
    // 清掉旧的 ★ 和文字
    if (hammerStarItem_ != nullptr && scatter_ != nullptr) {
        scatter_->releaseCustomItem(hammerStarItem_);
        delete hammerStarItem_;
        hammerStarItem_ = nullptr;
    }
    if (hammerLabelItem_ != nullptr && scatter_ != nullptr) {
        scatter_->releaseCustomItem(hammerLabelItem_);
        delete hammerLabelItem_;
        hammerLabelItem_ = nullptr;
    }

    hammerPointEnabled_ = enabled;
    hammerPoint_ = point;
    hammerLabel_ = label;

    // 震源实心球：尺寸与从机一致，比文字 ★ 醒目得多
    if (hammerSeries_ != nullptr) {
        auto *hammerArray = new QScatterDataArray;
        if (hammerPointEnabled_ && isFiniteQtVector3(hammerPoint_)) {
            // 与基站/从机一致的坐标映射：图表 Y=物理 Z(高度)，图表 Z=物理 Y(地面)
            hammerArray->push_back(QScatterDataItem(
                QVector3D(hammerPoint_.x(), hammerPoint_.z(), hammerPoint_.y())));
        }
        hammerSeries_->dataProxy()->resetArray(hammerArray);
    }

    if (!(kEnableCustom3DOverlays && hammerPointEnabled_ && isFiniteQtVector3(hammerPoint_)) || scatter_ == nullptr) {
        return;
    }

    // Qt 渲染 QCustom3DLabel 时把贴图中心对齐到 setPosition()，
    // 字符串越长，第一个字符（★）就越偏离实际位置。所以拆成两个 label：
    //   - hammerStarItem_：只放 ★，精确居中在锤击点上
    //   - hammerLabelItem_：时间戳/UUID 等长文本，主动偏移到 ★ 上方
    QFont starFont;
    starFont.setBold(true);
    starFont.setPointSize(48);

    hammerStarItem_ = new QCustom3DLabel;
    hammerStarItem_->setText(QStringLiteral("★"));
    hammerStarItem_->setPosition(QVector3D(hammerPoint_.x(),
                                           hammerPoint_.z() + kUuidLabelHeightOffset,
                                           hammerPoint_.y()));
    hammerStarItem_->setScaling(QVector3D(kUuidLabelScale * 3.0f,
                                          kUuidLabelScale * 3.0f,
                                          kUuidLabelScale * 3.0f));
    hammerStarItem_->setFont(starFont);
    hammerStarItem_->setFacingCamera(true);
    hammerStarItem_->setBackgroundEnabled(false);
    hammerStarItem_->setTextColor(QColor(255, 195, 35));
    scatter_->addCustomItem(hammerStarItem_);

    // 文字标签：向上偏移，避免遮挡 ★ 和挤到锤击点附近
    if (!hammerLabel_.isEmpty()) {
        QFont labelFont;
        labelFont.setBold(true);
        labelFont.setPointSize(20);

        hammerLabelItem_ = new QCustom3DLabel;
        hammerLabelItem_->setText(hammerLabel_);
        hammerLabelItem_->setPosition(QVector3D(hammerPoint_.x(),
                                                hammerPoint_.z() + kUuidLabelHeightOffset + 0.8f,
                                                hammerPoint_.y()));
        hammerLabelItem_->setScaling(QVector3D(kUuidLabelScale * 1.2f,
                                               kUuidLabelScale * 1.2f,
                                               kUuidLabelScale * 1.2f));
        hammerLabelItem_->setFont(labelFont);
        hammerLabelItem_->setFacingCamera(true);
        hammerLabelItem_->setBackgroundEnabled(false);
        hammerLabelItem_->setTextColor(QColor(255, 195, 35));
        scatter_->addCustomItem(hammerLabelItem_);
    }
}

void UwbScatterGraph::setYawAngle(float yawDegrees) {
    if (scatter_ == nullptr
        || scatter_->scene() == nullptr
        || scatter_->scene()->activeCamera() == nullptr) {
        return;
    }

    float normalized = std::fmod(yawDegrees, 360.0f);
    if (normalized < 0.0f) normalized += 360.0f;

    auto *camera = scatter_->scene()->activeCamera();
    if (std::abs(normalized) < 1e-4f) {
        camera->setCameraPreset(Q3DCamera::CameraPresetDirectlyAbove);
        return;  // 预设已完整设置仰角，不再用 setYRotation(0) 覆盖
    }
    camera->setYRotation(normalized);
}

void UwbScatterGraph::updateData(const std::vector<QVector3D> &stations,
                                 const std::vector<QVector3D> &tags,
                                 const std::vector<double>    &tagErrors,
                                 const std::vector<uint32_t>  &nodeAddrs,
                                 const std::vector<int>       &tagConnectionCounts) {
    ++pickToken_;
    const bool keepView=preserveView_ && (!cachedStations_.empty() || !cachedTags_.empty());
    const float oldX0=xAxis_->min(),oldX1=xAxis_->max(),oldY0=yAxis_->min(),oldY1=yAxis_->max(),oldZ0=zAxis_->min(),oldZ1=zAxis_->max();

    if (scatter_ == nullptr
        || stationSeries_   == nullptr
        || tagSeriesGreen_  == nullptr || tagSeriesYellow_  == nullptr
        || tagSeriesRed_    == nullptr || tagSeriesDefault_ == nullptr
        || tagSquareSeries_ == nullptr
        || errorRingSeries_ == nullptr || xAxis_            == nullptr
        || yAxis_           == nullptr || zAxis_            == nullptr) {
        return;
    }

    // ── 基站散点 ──
    // Q3DScatter(X, Y, Z) 中：图表 Y（垂直）= 物理 Z（高度），图表 Z（深度）= 物理 Y（地面）
    auto *stationArray = new QScatterDataArray;
    QScatterDataArray candidates, confirmed, optimized;
    optimizedIndices_.clear();
    candidateIndices_.clear();
    confirmedIndices_.clear();
    stationIndices_.clear();
    stationArray->reserve(static_cast<int>(stations.size()));
    for (int i = 0; i < static_cast<int>(stations.size()); ++i) {
        const auto &p = stations[static_cast<size_t>(i)];
        if (!isFiniteQtVector3(p)) continue;
        const auto uuid = size_t(i) < nodeAddrs.size() ? QStringLiteral("%1").arg(nodeAddrs[i],6,16,QLatin1Char('0')).toUpper() : QString();
        const QScatterDataItem point(QVector3D(p.x(), p.z(), p.y()));
        if (candidateSeries_ && candidates_.contains(uuid)) {
            candidates.push_back(point);
            candidateIndices_.push_back(i);
        } else if (optimizedSeries_ && optimized_.contains(uuid)) {
            optimized.push_back(point);optimizedIndices_.push_back(i);
        } else if (confirmedSeries_ && confirmed_.contains(uuid)) {
            confirmed.push_back(point);
            confirmedIndices_.push_back(i);
        } else {
            stationArray->push_back(point);
            stationIndices_.push_back(i);
        }
    }
    stationSeries_->dataProxy()->resetArray(stationArray);
    if (candidateSeries_) candidateSeries_->dataProxy()->resetArray(new QScatterDataArray(std::move(candidates)));
    if (optimizedSeries_) optimizedSeries_->dataProxy()->resetArray(new QScatterDataArray(std::move(optimized)));
    if (confirmedSeries_) confirmedSeries_->dataProxy()->resetArray(new QScatterDataArray(std::move(confirmed)));

    // ── 从机散点 ──
    auto *tagArrayGreen = new QScatterDataArray;
    auto *tagArrayYellow = new QScatterDataArray;
    auto *tagArrayRed = new QScatterDataArray;
    auto *tagArrayDefault = new QScatterDataArray;
    tagArrayGreen->reserve(static_cast<int>(tags.size()));
    tagArrayYellow->reserve(static_cast<int>(tags.size()));
    tagArrayRed->reserve(static_cast<int>(tags.size()));
    tagArrayDefault->reserve(static_cast<int>(tags.size()));
    // 系列内索引 → 原始 tags 索引的映射
    seriesIndexGreen_.clear();
    seriesIndexYellow_.clear();
    seriesIndexRed_.clear();
    seriesIndexDefault_.clear();
    for (int i = 0; i < static_cast<int>(tags.size()); ++i) {
        const auto &p = tags[static_cast<size_t>(i)];
        if (!isFiniteQtVector3(p)) continue;
        const QVector3D mappedPos(p.x(), p.z(), p.y());
        const int connectionCount = i < static_cast<int>(tagConnectionCounts.size()) ? tagConnectionCounts[static_cast<size_t>(i)] : -1;
        if (connectionCount >= 6) {
            seriesIndexGreen_.push_back(i);
            tagArrayGreen->push_back(QScatterDataItem(mappedPos));
        } else if (connectionCount >= 4) {
            seriesIndexYellow_.push_back(i);
            tagArrayYellow->push_back(QScatterDataItem(mappedPos));
        } else if (connectionCount >= 0) {
            seriesIndexRed_.push_back(i);
            tagArrayRed->push_back(QScatterDataItem(mappedPos));
        } else {
            seriesIndexDefault_.push_back(i);
            tagArrayDefault->push_back(QScatterDataItem(mappedPos));
        }
    }
    tagSeriesGreen_->dataProxy()->resetArray(tagArrayGreen);
    tagSeriesYellow_->dataProxy()->resetArray(tagArrayYellow);
    tagSeriesRed_->dataProxy()->resetArray(tagArrayRed);
    tagSeriesDefault_->dataProxy()->resetArray(tagArrayDefault);

    auto *ringArray = new QScatterDataArray;
    ringArray->reserve(static_cast<int>(tags.size()) * kRingSegments);
    auto *squareArray = new QScatterDataArray;
    squareArray->reserve(static_cast<int>(tags.size()) * kSquareEdgeSegments * 4);

    clearErrorItems();
    clearUuidLabelItems();

    // ── 点云包围盒（用于坐标轴自适应）──
    float minX = std::numeric_limits<float>::max();
    float minY = std::numeric_limits<float>::max();
    float minZ = std::numeric_limits<float>::max();
    float maxX = std::numeric_limits<float>::lowest();
    float maxY = std::numeric_limits<float>::lowest();
    float maxZ = std::numeric_limits<float>::lowest();

    // p 为物理坐标 (x, y, z)；minY/maxY 对应图表 Y 轴（物理 z），minZ/maxZ 对应图表 Z 轴（物理 y）
    auto expandBounds = [&](const QVector3D &p, float radius) {
        minX = std::min(minX, p.x() - radius);
        maxX = std::max(maxX, p.x() + radius);
        minY = std::min(minY, p.z() - radius); // 图表 Y 轴 = 物理 Z
        maxY = std::max(maxY, p.z() + radius);
        minZ = std::min(minZ, p.y() - radius); // 图表 Z 轴 = 物理 Y
        maxZ = std::max(maxZ, p.y() + radius);
    };

    for (const QVector3D &p : stations) {
        if (isFiniteQtVector3(p)) expandBounds(p, 0.15f);
    }
    for (const QVector3D &p : tags) {
        if (isFiniteQtVector3(p)) expandBounds(p, 0.12f);
    }

    // 从机方形标记：位于水平面（物理 XY 面），图表坐标映射为 X/Z 平面，Y(高度)=物理 Z。
    for (const QVector3D &tag : tags) {
        if (!isFiniteQtVector3(tag)) {
            continue;
        }

        const float xMin = tag.x() - kTagSquareHalfSideMeters;
        const float xMax = tag.x() + kTagSquareHalfSideMeters;
        const float yMin = tag.y() - kTagSquareHalfSideMeters;
        const float yMax = tag.y() + kTagSquareHalfSideMeters;
        const float graphY = tag.z();

        for (int s = 0; s < kSquareEdgeSegments; ++s) {
            const float t = static_cast<float>(s) / static_cast<float>(kSquareEdgeSegments - 1);
            const float xTop = xMin + (xMax - xMin) * t;
            const float xBottom = xTop;
            const float yLeft = yMin + (yMax - yMin) * t;
            const float yRight = yLeft;

            squareArray->push_back(QScatterDataItem(QVector3D(xTop, graphY, yMin)));
            squareArray->push_back(QScatterDataItem(QVector3D(xBottom, graphY, yMax)));
            squareArray->push_back(QScatterDataItem(QVector3D(xMin, graphY, yLeft)));
            squareArray->push_back(QScatterDataItem(QVector3D(xMax, graphY, yRight)));
        }

        expandBounds(tag, kTagSquareHalfSideMeters);
    }

    // ── 误差球 + 误差圈 ──
    const QImage errorSphereTexture = buildErrorSphereTexture();
    for (int i = 0; i < static_cast<int>(tags.size()) && i < static_cast<int>(tagErrors.size()); ++i) {
        const auto &tag = tags[static_cast<size_t>(i)];
        if (!isFiniteQtVector3(tag)) continue;

        const float diameter = computeVisualErrorDiameter(tagErrors[static_cast<size_t>(i)]);
        if (!std::isfinite(diameter) || diameter <= 0.0f) continue;

        if (errorCirclesEnabled_ && kEnableCustom3DOverlays && kEnableErrorSpheres) {
            auto *errorItem = new QCustom3DItem;
            errorItem->setMeshFile(QStringLiteral(":/assets/error_sphere.obj"));
            errorItem->setTextureImage(errorSphereTexture);
            errorItem->setPosition(QVector3D(tag.x(), tag.z(), tag.y()));
            errorItem->setScaling(QVector3D(diameter, diameter, diameter));
            scatter_->addCustomItem(errorItem);
            errorItems_.push_back(errorItem);
        }

        expandBounds(tag, diameter * 0.5f);

        const float ringRadius = diameter * 0.5f;
        for (int s = 0; s < kRingSegments; ++s) {
            const float theta = kTwoPi * static_cast<float>(s) / static_cast<float>(kRingSegments);
            const float ringX = tag.x() + ringRadius * std::cos(theta);
            const float ringZ = tag.y() + ringRadius * std::sin(theta); // 物理 Y 方向的圆
            // 图表 Y 轴对应物理 Z（高度固定），图表 X/Z 构成水平面
            ringArray->push_back(QScatterDataItem(QVector3D(ringX, tag.z(), ringZ)));
        }
    }
    errorRingSeries_->dataProxy()->resetArray(ringArray);
    errorRingSeries_->setVisible(errorCirclesEnabled_);
    tagSquareSeries_->dataProxy()->resetArray(squareArray);

    // ── UUID 标签 ──
    if (kEnableCustom3DOverlays && uuidLabelsEnabled_) {
        const auto details = property("fusionDeviceDetails").toMap();
        auto addDeviceLabel = [&](QCustom3DLabel* label) {
            const auto uuid = label->text();
            label->setProperty("deviceUuid", uuid);
            scatter_->addCustomItem(label);
            uuidLabelItems_.push_back(label);
            const auto text = details.value(uuid).toString();
            if (text.isEmpty()) return;
            auto* detail = new QCustom3DLabel;
            detail->setText(text);
            detail->setProperty("deviceUuid", uuid);
            detail->setPosition(label->position() - QVector3D(0, kUuidLabelHeightOffset * 0.75f, 0));
            detail->setProperty("pointPosition", detail->position());
            detail->setScaling(QVector3D(0.25f, 0.25f, 0.25f));
            detail->setFacingCamera(true);
            detail->setBackgroundColor(Qt::white);
            detail->setBackgroundEnabled(true);
            detail->setBorderEnabled(false);
            detail->setTextColor(label->textColor());
            scatter_->addCustomItem(detail);
            uuidLabelItems_.push_back(detail);
        };
        // 显示基站 UUID
        for (size_t i = 0; i < stations.size(); ++i) {
            const QVector3D &pos = stations[i];
            if (!isFiniteQtVector3(pos)) continue;

            auto *label = new QCustom3DLabel;

            // 如果有地址信息，显示实际 UUID；否则显示索引
            if (i < nodeAddrs.size() && nodeAddrs[i]) {
                const uint32_t addr = nodeAddrs[i];
                const QString uuid = QStringLiteral("%1").arg(addr, 6, 16, QLatin1Char('0')).toUpper();
                label->setText(uuid);
            } else {
                label->setText(QStringLiteral("基站%1").arg(i));
            }

            label->setPosition(QVector3D(pos.x(), pos.z() + kUuidLabelHeightOffset, pos.y()));
            label->setScaling(QVector3D(kUuidLabelScale, kUuidLabelScale, kUuidLabelScale));
            label->setFacingCamera(true);
#ifdef DSS_UWB_ONLY
            label->setProperty("pointPosition", label->position());
            label->setScaling(QVector3D(0.36f, 0.36f, 0.36f));
            label->setBackgroundColor(Qt::white);
            label->setBackgroundEnabled(true);
            label->setBorderEnabled(false);
#else
            label->setBackgroundEnabled(false);
#endif
#ifdef DSS_UWB_ONLY
            label->setTextColor(QColor(candidates_.contains(label->text())?"#b86d12":optimized_.contains(label->text())?"#28a745":confirmed_.contains(label->text())?"#167d75":"#dc322f"));
#else
            label->setTextColor(QColor(220, 50, 47));
#endif  // 红色，与基站颜色一致
            addDeviceLabel(label);
        }

        // 显示从机 UUID
        const size_t stationCount = stations.size();
        for (size_t i = 0; i < tags.size(); ++i) {
            const QVector3D &pos = tags[i];
            if (!isFiniteQtVector3(pos)) continue;

            auto *label = new QCustom3DLabel;

            // 如果有地址信息，显示实际 UUID；否则显示索引
            const size_t addrIndex = stationCount + i;
            if (addrIndex < nodeAddrs.size() && nodeAddrs[addrIndex]) {
                const uint32_t addr = nodeAddrs[addrIndex];
                const QString uuid = QStringLiteral("%1").arg(addr, 6, 16, QLatin1Char('0')).toUpper();
                label->setText(uuid);
            } else {
                label->setText(QStringLiteral("从机%1").arg(i));
            }

            label->setPosition(QVector3D(pos.x(), pos.z() + kUuidLabelHeightOffset, pos.y()));
            label->setScaling(QVector3D(kUuidLabelScale, kUuidLabelScale, kUuidLabelScale));
            label->setFacingCamera(true);
#ifdef DSS_UWB_ONLY
            label->setProperty("pointPosition", label->position());
            label->setScaling(QVector3D(0.36f, 0.36f, 0.36f));
            label->setBackgroundColor(Qt::white);
            label->setBackgroundEnabled(true);
            label->setBorderEnabled(false);
#else
            label->setBackgroundEnabled(false);
#endif
            const int connectionCount = i < tagConnectionCounts.size() ? tagConnectionCounts[i] : -1;
            label->setTextColor(tagColorByConnectionCount(connectionCount));
            addDeviceLabel(label);
        }
    }

    setHammerPoint(hammerPoint_, hammerLabel_, hammerPointEnabled_);

    // ── 坐标轴范围自适应 ──
    auto applyAxisRangeSafe = [](QValue3DAxis *axis,
                                  float lo, float hi, float fbLo, float fbHi) {
        if (!std::isfinite(lo) || !std::isfinite(hi) || lo >= hi) {
            axis->setRange(fbLo, fbHi);
        } else {
            axis->setRange(lo, hi);
        }
    };

    // 实验室模式和默认模式都根据数据自适应范围
    if (!std::isfinite(minX) || !std::isfinite(maxX)
        || !std::isfinite(minY) || !std::isfinite(maxY)
        || !std::isfinite(minZ) || !std::isfinite(maxZ)) {
        applyAxisRangeSafe(xAxis_, -6.0f,  6.0f, -6.0f,  6.0f);
        applyAxisRangeSafe(yAxis_,  0.0f,  6.0f,  0.0f,  6.0f);
        applyAxisRangeSafe(zAxis_, -4.0f,  4.0f, -4.0f,  4.0f);
    } else {
#ifdef DSS_UWB_ONLY
        auto fit = [](QValue3DAxis* axis, float low, float high) {
            const float half = std::max(2.f,high-low)*0.625f;
            const float center = (low+high)*0.5f;
            axis->setRange(center-half,center+half);
        };
        fit(xAxis_,minX,maxX); fit(yAxis_,minY,maxY); fit(zAxis_,minZ,maxZ);
#else
        const float spacing = labMode_ ? kLabXSpacing : kDefaultAxisSpacing;
        const float spacingZ = labMode_ ? kLabZSpacing : kDefaultAxisSpacing;
        // 对齐到步长整数倍，确保刻度落在整数米上
        const float xLo = std::floor((minX - kAxisPadding) / spacing)  * spacing;
        const float xHi = std::ceil ((maxX + kAxisPadding) / spacing)  * spacing;
        const float yLo = std::floor((minY - kAxisPadding) / kDefaultAxisSpacing) * kDefaultAxisSpacing;
        const float yHi = std::ceil ((maxY + kAxisPadding) / kDefaultAxisSpacing) * kDefaultAxisSpacing;
        const float zLo = std::floor((minZ - kAxisPadding) / spacingZ) * spacingZ;
        const float zHi = std::ceil ((maxZ + kAxisPadding) / spacingZ) * spacingZ;
        applyAxisRangeSafe(xAxis_, xLo, xHi, -6.0f,  6.0f);
        applyAxisRangeSafe(yAxis_, yLo, yHi,  0.0f,  6.0f);
        applyAxisRangeSafe(zAxis_, zLo, zHi, -4.0f,  4.0f);
#endif
    }

    updateAxisPresentation();

    // 记录数据加载后的基准 span，供 setZoomBySlider 使用
    baseSpanX_ = xAxis_->max() - xAxis_->min();
    baseSpanY_ = yAxis_->max() - yAxis_->min();
    baseSpanZ_ = zAxis_->max() - zAxis_->min();

    // ── 缓存点数据供点击查询 ──
    cachedStations_         = stations;
    cachedTags_             = tags;
    cachedTagErrors_        = tagErrors;
    cachedNodeAddrs_        = nodeAddrs;
    cachedTagConnections_   = tagConnectionCounts;
    if (keepView) { xAxis_->setRange(oldX0,oldX1); yAxis_->setRange(oldY0,oldY1); zAxis_->setRange(oldZ0,oldZ1); updateAxisPresentation(); }
    setPointMarks(selectedUuid_, verifiedUuids_);
}

// ── 私有方法 ──────────────────────────────────────────────────

void UwbScatterGraph::clearErrorItems() {
    if (scatter_ == nullptr) return;
    for (QCustom3DItem *item : errorItems_) {
        scatter_->releaseCustomItem(item);
        delete item;
    }
    errorItems_.clear();
}

void UwbScatterGraph::clearUuidLabelItems() {
    if (scatter_ == nullptr) return;
    for (QCustom3DLabel *label : uuidLabelItems_) {
        scatter_->releaseCustomItem(label);
        delete label;
    }
    uuidLabelItems_.clear();
}

void UwbScatterGraph::setZoomBySlider(int sliderValue) {
    if (xAxis_ == nullptr || yAxis_ == nullptr || zAxis_ == nullptr) return;
    // slider 10 = 1.0x，值越大倍率越大，轴范围越小（放大）
    const float factor = static_cast<float>(sliderValue) / 10.0f;
    auto setSpan = [](QValue3DAxis *axis, float baseSpan, float f) {
        const float center = 0.5f * (axis->min() + axis->max());
        const float span = std::clamp(baseSpan / f, kMinAxisSpan, kMaxAxisSpan);
        axis->setRange(center - 0.5f * span, center + 0.5f * span);
    };
    setSpan(xAxis_, baseSpanX_, factor);
    setSpan(yAxis_, baseSpanY_, factor);
    setSpan(zAxis_, baseSpanZ_, factor);
    updateAxisPresentation();
}

void UwbScatterGraph::onGraphClicked(const QPoint &screenPos) {
    if (scatter_ == nullptr || container_ == nullptr) return;

    scatter_->clearSelection();
    const auto token=++pickToken_;
    scatter_->scene()->setSelectionQueryPosition(screenPos);
    QTimer::singleShot(20,this,[this,screenPos,token]{finishGraphClick(screenPos,token,0);});
}
void UwbScatterGraph::finishGraphClick(const QPoint &screenPos,unsigned int token,int attempts) {
    if(token!=pickToken_) return;
#ifdef DSS_UWB_ONLY
    if (auto* label = qobject_cast<QCustom3DLabel*>(scatter_->selectedCustomItem())) {
        if (std::find(uuidLabelItems_.begin(), uuidLabelItems_.end(), label) != uuidLabelItems_.end()) {
            bool valid = false;
            const auto uuid = label->property("deviceUuid").toString();
            uuid.toUInt(&valid, 16);
            if (valid && uuid.size() == 6) emit devicePointClicked(uuid);
            return;
        }
    }
#endif
    // GPU selection is asynchronous. Never reuse selection from a prior click.
    if(scatter_->selectedSeries()==nullptr) {
        if(attempts<15)QTimer::singleShot(20,this,[this,screenPos,token,attempts]{finishGraphClick(screenPos,token,attempts+1);});
        return;
    }

    QScatter3DSeries *series = qobject_cast<QScatter3DSeries *>(scatter_->selectedSeries());
    if (series == nullptr) return;

    int itemIdx = series->selectedItem();
    if (itemIdx == QScatter3DSeries::invalidSelectionIndex()) return;

    // 根据系列和系列内索引反查原始数据
    QString text;
    QString pointUuid;

    if (series == stationSeries_ || series == candidateSeries_ || series == confirmedSeries_ || series == optimizedSeries_) {
        const auto& indices = series == stationSeries_ ? stationIndices_ : series == candidateSeries_ ? candidateIndices_ : series == optimizedSeries_ ? optimizedIndices_ : confirmedIndices_;
        if (itemIdx < 0 || size_t(itemIdx) >= indices.size()) return;
        itemIdx = indices[itemIdx];
        if (itemIdx >= static_cast<int>(cachedStations_.size())) return;
        const QVector3D &p = cachedStations_[static_cast<size_t>(itemIdx)];
        QString uuid;
        if (itemIdx < static_cast<int>(cachedNodeAddrs_.size()) && cachedNodeAddrs_[itemIdx]) {
            uuid = QStringLiteral("%1").arg(cachedNodeAddrs_[static_cast<size_t>(itemIdx)], 6, 16, QLatin1Char('0')).toUpper();
            pointUuid = uuid;
        } else {
            uuid = QStringLiteral("基站%1").arg(itemIdx);
        }
        text = QStringLiteral("类型: 基站\nUUID: %1\nX: %2 m\nY: %3 m\nZ: %4 m")
                   .arg(uuid)
                   .arg(static_cast<double>(p.x()), 0, 'f', 3)
                   .arg(static_cast<double>(p.y()), 0, 'f', 3)
                   .arg(static_cast<double>(p.z()), 0, 'f', 3);
    } else {
        // 从机系列：通过映射表找原始索引
        const std::vector<int> *indexMap = nullptr;
        if      (series == tagSeriesGreen_)   indexMap = &seriesIndexGreen_;
        else if (series == tagSeriesYellow_)  indexMap = &seriesIndexYellow_;
        else if (series == tagSeriesRed_)     indexMap = &seriesIndexRed_;
        else if (series == tagSeriesDefault_) indexMap = &seriesIndexDefault_;
        else return;  // 点到了误差圈或方形标记，忽略

        if (itemIdx >= static_cast<int>(indexMap->size())) return;
        const int origIdx = (*indexMap)[static_cast<size_t>(itemIdx)];
        if (origIdx >= static_cast<int>(cachedTags_.size())) return;

        const QVector3D &p = cachedTags_[static_cast<size_t>(origIdx)];
        const size_t addrIdx = cachedStations_.size() + static_cast<size_t>(origIdx);
        QString uuid;
        if (addrIdx < cachedNodeAddrs_.size() && cachedNodeAddrs_[addrIdx]) {
            uuid = QStringLiteral("%1").arg(cachedNodeAddrs_[addrIdx], 6, 16, QLatin1Char('0')).toUpper();
            pointUuid = uuid;
        } else {
            uuid = QStringLiteral("从机%1").arg(origIdx);
        }
        const double err = origIdx < static_cast<int>(cachedTagErrors_.size())
                               ? cachedTagErrors_[static_cast<size_t>(origIdx)]
                               : -1.0;
        const int conn = origIdx < static_cast<int>(cachedTagConnections_.size())
                             ? cachedTagConnections_[static_cast<size_t>(origIdx)]
                             : -1;
        text = QStringLiteral("类型: 从机\nUUID: %1\nX: %2 m\nY: %3 m\nZ: %4 m\n误差: %5 m\n连接数: %6")
                   .arg(uuid)
                   .arg(static_cast<double>(p.x()), 0, 'f', 3)
                   .arg(static_cast<double>(p.y()), 0, 'f', 3)
                   .arg(static_cast<double>(p.z()), 0, 'f', 3)
                   .arg(err < 0.0 ? QStringLiteral("N/A") : QStringLiteral("%1").arg(err, 0, 'f', 3))
                   .arg(conn < 0 ? QStringLiteral("N/A") : QString::number(conn));
    }

    const QPoint globalPos = container_->mapToGlobal(screenPos);
    QToolTip::showText(globalPos, text, container_);
    if (!pointUuid.isEmpty()) {
        QVector3D chosen;bool have=false;
        std::vector<QVector3D> all=cachedStations_;all.insert(all.end(),cachedTags_.begin(),cachedTags_.end());
        for(size_t i=0;i<all.size() && i<cachedNodeAddrs_.size();++i)if(QStringLiteral("%1").arg(cachedNodeAddrs_[i],6,16,QLatin1Char('0')).toUpper()==pointUuid){chosen=all[i];have=true;break;}
        if(!have)return;
        auto normalized=[this](const QVector3D &p){return QVector3D((p.x()-xAxis_->min())/(xAxis_->max()-xAxis_->min()),(p.z()-yAxis_->min())/(yAxis_->max()-yAxis_->min()),(p.y()-zAxis_->min())/(zAxis_->max()-zAxis_->min()));};
        auto camera=scatter_->scene()->activeCamera();const double rad=3.14159265358979323846/180.0;
        const double h=camera->xRotation()*rad,v=camera->yRotation()*rad;
        const QVector3D direction(std::sin(h)*std::cos(v),std::sin(v),std::cos(h)*std::cos(v));
        int hits=0;const auto center=normalized(chosen);
        for(auto p:all){auto d=normalized(p)-center;auto projected=d-direction*QVector3D::dotProduct(d,direction);if(projected.length()<0.025f)++hits;}
        if(hits!=1){QToolTip::showText(container_->mapToGlobal(screenPos),QStringLiteral("点位重叠或过近，无法唯一选择设备；请缩放、调整视角或查询 UUID。"),container_);return;}
        emit devicePointClicked(pointUuid);
    }
}

void UwbScatterGraph::applyAxisZoom(float zoomFactor) {
    if (xAxis_ == nullptr || yAxis_ == nullptr || zAxis_ == nullptr) return;

    auto zoomOne = [&](QValue3DAxis *axis) {
        const float center = 0.5f * (axis->min() + axis->max());
        float span = (axis->max() - axis->min()) * zoomFactor;
        span = std::clamp(span, kMinAxisSpan, kMaxAxisSpan);
        axis->setRange(center - 0.5f * span, center + 0.5f * span);
    };

    zoomOne(xAxis_);
    zoomOne(yAxis_);
    zoomOne(zAxis_);
    updateAxisPresentation();
}

void UwbScatterGraph::onAxisWheelSteps(float steps) {
    // steps > 0 向上（放大），steps < 0 向下（缩小）
    applyAxisZoom(std::pow(kWheelZoomBase, steps));
}

void UwbScatterGraph::applyAxisPan(const QPoint &pixelDelta) {
    if (xAxis_ == nullptr || yAxis_ == nullptr || zAxis_ == nullptr
        || container_ == nullptr) {
        return;
    }

    const int w = std::max(1, container_->width());
    const int h = std::max(1, container_->height());

    const float xSpan = xAxis_->max() - xAxis_->min();
    const float ySpan = yAxis_->max() - yAxis_->min();
    const float zSpan = zAxis_->max() - zAxis_->min();

    // 水平拖动平移 X 轴；垂直拖动主移地面 Y 轴（图表 Z 轴），兼带少量高度轴
    const float shiftX       = -static_cast<float>(pixelDelta.x()) / w * xSpan;
    const float shiftGroundY =  static_cast<float>(pixelDelta.y()) / h * zSpan;
    const float shiftHeight  =  static_cast<float>(pixelDelta.y()) / h * ySpan * 0.35f;

    xAxis_->setRange(xAxis_->min() + shiftX,        xAxis_->max() + shiftX);
    zAxis_->setRange(zAxis_->min() + shiftGroundY,   zAxis_->max() + shiftGroundY);
    yAxis_->setRange(yAxis_->min() + shiftHeight,    yAxis_->max() + shiftHeight);
    updateAxisPresentation();
}

void UwbScatterGraph::updateAxisPresentation() {
#ifdef DSS_UWB_ONLY
    for (auto* axis : {xAxis_, yAxis_, zAxis_})
        if (axis) axis->setLabelFormat(QStringLiteral("%.6g"));
    for (auto* label : uuidLabelItems_) {
        const auto anchor = label->property("pointPosition").value<QVector3D>();
        const float span = xAxis_->max() - xAxis_->min();
        const float offset = anchor.x() > xAxis_->max() - 0.12f * span ? -0.075f : 0.075f;
        label->setPosition(anchor + QVector3D(offset * span, 0, 0));
    }
    return;
#endif
    // X 轴（物理 X）
    if (xAxis_ != nullptr) {
        const float span = xAxis_->max() - xAxis_->min();
        if (labMode_) {
            // 实验室模式：按 1.10m 间距计算分段数
            const int seg = std::max(1, static_cast<int>(std::round(span / kLabXSpacing)));
            xAxis_->setSegmentCount(seg);
            xAxis_->setSubSegmentCount(2);
            xAxis_->setLabelFormat(QStringLiteral("%.2f m"));
        } else {
            // 默认模式：按 1.0m 间距计算分段数
            const int seg = std::max(1, static_cast<int>(std::round(span / kDefaultAxisSpacing)));
            xAxis_->setSegmentCount(seg);
            xAxis_->setSubSegmentCount(2);
            xAxis_->setLabelFormat(QStringLiteral("%.2f m"));
        }
    }

    // 图表 Z 轴（物理 Y，标签 "Y / m"）
    if (zAxis_ != nullptr) {
        const float span = zAxis_->max() - zAxis_->min();
        if (labMode_) {
            // 实验室模式：按 1.14m 间距计算分段数
            const int seg = std::max(1, static_cast<int>(std::round(span / kLabZSpacing)));
            zAxis_->setSegmentCount(seg);
            zAxis_->setSubSegmentCount(2);
            zAxis_->setLabelFormat(QStringLiteral("%.2f m"));
        } else {
            // 默认模式：按 1.0m 间距计算分段数
            const int seg = std::max(1, static_cast<int>(std::round(span / kDefaultAxisSpacing)));
            zAxis_->setSegmentCount(seg);
            zAxis_->setSubSegmentCount(2);
            zAxis_->setLabelFormat(QStringLiteral("%.2f m"));
        }
    }

    // 图表 Y 轴（物理 Z，高度轴）：按 1m 间距计算分段数
    if (yAxis_ != nullptr) {
        const float span = yAxis_->max() - yAxis_->min();
        const int seg = std::max(1, static_cast<int>(std::round(span / kDefaultAxisSpacing)));
        yAxis_->setSegmentCount(seg);
        yAxis_->setSubSegmentCount(2);
        yAxis_->setLabelFormat(QStringLiteral("%.2f m"));
    }
}

bool UwbScatterGraph::saveScreenshot(const QString &filePath) {
    if (scatter_ == nullptr) {
        return false;
    }

    // 使用 Qt 的 renderToImage 方法截取 3D 图
    QImage image = scatter_->renderToImage();

    if (image.isNull()) {
        return false;
    }

    // 保存图片
#ifdef DSS_UWB_ONLY
    QPainter painter(&image);
    const auto size = tunnelLegendSize(painter.fontMetrics());
    drawTunnelLegend(painter,QRect(QPoint(image.width()-size.width()-12,12),size));
    painter.end();
#endif
    return image.save(filePath);
}

void UwbScatterGraph::setPointMarks(const QString &selected, const QSet<QString> &verified) {
    selectedUuid_=selected; verifiedUuids_=verified;
    if(!scatter_)return;
    for(auto *item:markItems_) { scatter_->releaseCustomItem(item);delete item; } markItems_.clear();
    auto mark=[&](const QVector3D &p,size_t index) {
        if(index>=cachedNodeAddrs_.size()) return;
        const QString uuid=QStringLiteral("%1").arg(cachedNodeAddrs_[index],6,16,QLatin1Char('0')).toUpper();
        if(uuid!=selected && !verified.contains(uuid)) return;
        auto *label=new QCustom3DLabel(verified.contains(uuid)?QStringLiteral("✓"):QStringLiteral("◎"), QFont(QStringLiteral("Microsoft YaHei"),14), QVector3D(p.x(),p.z(),p.y()), QVector3D(0.5f,0.5f,0.5f), QQuaternion());
        label->setTextColor(uuid==selected?QColor(0,110,240):QColor(20,130,100)); label->setBackgroundEnabled(false);label->setFacingCamera(true);
        scatter_->addCustomItem(label);markItems_.push_back(label);
    };
    for(size_t i=0;i<cachedStations_.size();++i) mark(cachedStations_[i],i);
    for(size_t i=0;i<cachedTags_.size();++i) mark(cachedTags_[i],cachedStations_.size()+i);
}
