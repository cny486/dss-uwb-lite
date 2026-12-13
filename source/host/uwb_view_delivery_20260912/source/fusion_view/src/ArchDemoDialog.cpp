#include "ArchDemoDialog.h"

#include <QImage>
#include <QPainter>
#include <QRadialGradient>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QWidget>
#include <QtDataVisualization/Q3DCamera>
#include <QtDataVisualization/Q3DSurface>
#include <QtDataVisualization/Q3DTheme>
#include <QtDataVisualization/QAbstract3DGraph>
#include <QtDataVisualization/QCustom3DItem>
#include <QtDataVisualization/QSurface3DSeries>
#include <QtDataVisualization/QSurfaceDataItem>
#include <QtDataVisualization/QSurfaceDataProxy>
#include <QtDataVisualization/QCustom3DLabel>
#include <QtDataVisualization/QValue3DAxis>
#include <QFont>
#include <algorithm>
#include <cmath>
#include <limits>

#include "SurfaceDistance.h"

// ── 默认示意模式参数（无真实数据时使用）────────────────────────
static constexpr float kDefaultHalfW  = 4.0f;
static constexpr float kDefaultH      = 3.5f;
static constexpr float kDefaultLen    = 8.0f;
static constexpr int   kThetaSteps    = 60;
static constexpr int   kZSteps        = 30;
// 默认示意模式传感器布置
static constexpr int   kSensorTheta   = 5;
static constexpr int   kSensorZ       = 4;
// 真实数据模式曲面分辨率
static constexpr int   kRealXSteps    = 50;
static constexpr int   kRealYSteps    = 40;

static constexpr float kSensorScale   = 0.12f;
static constexpr float kEndWallRenderInset = 0.02f;

static QImage buildSensorTexture() {
    QImage img(64, 64, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    QRadialGradient g(QPointF(32, 32), 28, QPointF(26, 24));
    g.setColorAt(0.0, QColor(100, 230, 140));
    g.setColorAt(0.6, QColor(46, 180, 90));
    g.setColorAt(1.0, QColor(20, 100, 50));
    p.setBrush(g);
    p.setPen(Qt::NoPen);
    p.drawEllipse(QRectF(4, 4, 56, 56));
    p.end();
    return img;
}

ArchDemoDialog::ArchDemoDialog(QWidget *parent)
    : QDialog(parent)
{
    init();
}

ArchDemoDialog::ArchDemoDialog(const ArchDemoParams &params, QWidget *parent)
    : QDialog(parent)
    , params_(params)
{
    init();
}

void ArchDemoDialog::init() {
    setWindowTitle(params_.hasRealData
                   ? QStringLiteral("拱形传感器分布（实测数据）")
                   : QStringLiteral("拱形隧道传感器分布示意"));
    resize(1200, 700);

    surface_ = new Q3DSurface();
    surface_->activeTheme()->setType(Q3DTheme::ThemeQt);
    surface_->activeTheme()->setBackgroundEnabled(false);
    surface_->setShadowQuality(QAbstract3DGraph::ShadowQualityNone);
    surface_->scene()->activeCamera()->setCameraPreset(Q3DCamera::CameraPresetIsometricRight);

    xAxis_ = new QValue3DAxis;
    yAxis_ = new QValue3DAxis;
    zAxis_ = new QValue3DAxis;
    xAxis_->setTitle(QStringLiteral("X / m"));
    yAxis_->setTitle(QStringLiteral("高度 / m"));
    zAxis_->setTitle(QStringLiteral("Y / m"));
    xAxis_->setTitleVisible(true);
    yAxis_->setTitleVisible(true);
    zAxis_->setTitleVisible(true);
    xAxis_->setLabelFormat(QStringLiteral("%.1f"));
    yAxis_->setLabelFormat(QStringLiteral("%.1f"));
    zAxis_->setLabelFormat(QStringLiteral("%.1f"));
    surface_->setAxisX(xAxis_);
    surface_->setAxisY(yAxis_);
    surface_->setAxisZ(zAxis_);

    archSeries_ = new QSurface3DSeries;
    archSeries_->setDrawMode(QSurface3DSeries::DrawSurface);
    archSeries_->setFlatShadingEnabled(false);
    archSeries_->setBaseColor(QColor(160, 160, 160));
    archSeries_->setColorStyle(Q3DTheme::ColorStyleUniform);
    surface_->addSeries(archSeries_);

    endWallSeries_ = new QSurface3DSeries;
    endWallSeries_->setDrawMode(QSurface3DSeries::DrawSurface);
    endWallSeries_->setFlatShadingEnabled(false);
    endWallSeries_->setBaseColor(QColor(105, 135, 165));
    endWallSeries_->setColorStyle(Q3DTheme::ColorStyleUniform);
    surface_->addSeries(endWallSeries_);

    groundSeries_ = new QSurface3DSeries;
    groundSeries_->setDrawMode(QSurface3DSeries::DrawSurface);
    groundSeries_->setFlatShadingEnabled(true);
    groundSeries_->setBaseColor(QColor(120, 110, 95));  // 土黄灰色地面
    groundSeries_->setColorStyle(Q3DTheme::ColorStyleUniform);
    surface_->addSeries(groundSeries_);

    buildArchSurface();
    buildEndWall();
    buildGround();
    buildSensors();

    QWidget *container = QWidget::createWindowContainer(surface_, this);
    container->setMinimumSize(QSize(880, 640));
    container->setFocusPolicy(Qt::StrongFocus);

    surfaceDistanceTable_ = new QTableWidget(this);
    surfaceDistanceTable_->setColumnCount(2);
    surfaceDistanceTable_->setHorizontalHeaderLabels(
        {QStringLiteral("对象"), QStringLiteral("贴面距离 (m)")});
    surfaceDistanceTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    surfaceDistanceTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    surfaceDistanceTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    surfaceDistanceTable_->setMinimumWidth(280);
    surfaceDistanceTable_->horizontalHeader()->setStretchLastSection(true);
    surfaceDistanceTable_->verticalHeader()->setVisible(false);
    surfaceDistanceTable_->setVisible(false);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    auto *contentLayout = new QHBoxLayout;
    contentLayout->addWidget(container, 1);
    contentLayout->addWidget(surfaceDistanceTable_);
    layout->addLayout(contentLayout, 1);

    surfaceDistanceButton_ = new QPushButton(QStringLiteral("贴面距离"), this);
    surfaceDistanceButton_->setCheckable(true);
    const bool canShowSurfaceDistances = params_.hasRealData && params_.hasHammer;
    surfaceDistanceButton_->setEnabled(canShowSurfaceDistances);
    if (!canShowSurfaceDistances) {
        surfaceDistanceButton_->setToolTip(QStringLiteral("需要有效震源和拱形解算数据"));
    }
    connect(surfaceDistanceButton_, &QPushButton::toggled, this, [this](bool checked) {
        if (checked) {
            buildSurfaceDistances();
        } else {
            clearSurfaceDistanceItems();
        }
    });
    layout->addWidget(surfaceDistanceButton_, 0, Qt::AlignRight);
}

ArchDemoDialog::~ArchDemoDialog() {
    clearSurfaceDistanceItems();
    for (QCustom3DItem *item : sensorItems_) {
        surface_->releaseCustomItem(item);
        delete item;
    }
    delete surface_;
}

// ── 曲面生成 ──────────────────────────────────────────────────

void ArchDemoDialog::buildArchSurface() {
    if (params_.hasRealData) {
        // 真实数据模式：圆弧方程 z = (H - R) + sqrt(R² - x²)，R = A
        float minX = std::numeric_limits<float>::max();
        float maxX = std::numeric_limits<float>::lowest();
        float minY = std::numeric_limits<float>::max();
        float maxY = std::numeric_limits<float>::lowest();

        for (const QVector3D &s : params_.stations) {
            minX = std::min(minX, s.x()); maxX = std::max(maxX, s.x());
            minY = std::min(minY, s.y()); maxY = std::max(maxY, s.y());
        }
        for (const QVector3D &t : params_.tags) {
            minX = std::min(minX, t.x()); maxX = std::max(maxX, t.x());
            minY = std::min(minY, t.y()); maxY = std::max(maxY, t.y());
        }

        // Q3DSurface 映射：图表 X = 物理 X，图表 Y（垂直）= 物理 Z（高度），图表 Z（深度）= 物理 Y
        const float H = static_cast<float>(params_.H);
        const float R = static_cast<float>(params_.A);  // A 存的是圆弧半径 R
        const float zCenter = H - R;
        const float pad = 0.5f;
        minX = std::min(minX - pad, -R - pad);
        maxX = std::max(maxX + pad, R + pad);
        // 端墙是隧道边界，不允许拱面和地面在墙外一侧继续生成。
        // 根据解算点分布自动判断隧道从 wallY 向 Y+ 还是 Y- 延伸。
        const float wallY = static_cast<float>(params_.wallY);
        const float positiveExtent = std::max(0.0f, maxY - wallY);
        const float negativeExtent = std::max(0.0f, wallY - minY);
        if (positiveExtent >= negativeExtent) {
            minY = wallY;
            maxY = std::max(maxY, wallY + pad) + pad;
        } else {
            minY = std::min(minY, wallY - pad) - pad;
            maxY = wallY;
        }

        // 计算 Z 轴（高度）范围
        float minZ = H, maxZ = H;
        for (const QVector3D &s : params_.stations) {
            minZ = std::min(minZ, s.z()); maxZ = std::max(maxZ, s.z());
        }
        for (const QVector3D &t : params_.tags) {
            minZ = std::min(minZ, t.z()); maxZ = std::max(maxZ, t.z());
        }

        xAxis_->setRange(minX, maxX);
        // 下界含 0，保证地面（z=0 水平面）不被裁掉
        yAxis_->setRange(std::min(0.0f, minZ) - 0.3f, maxZ + 0.5f);
        zAxis_->setRange(minY, maxY);

        // One continuous cross-section: left wall, arch and right wall share
        // one grid, preventing the visible seams caused by separate surfaces.
        auto *dataArray = new QSurfaceDataArray;
        dataArray->reserve(kRealYSteps + 1);

        for (int yi = 0; yi <= kRealYSteps; ++yi) {
            float physY = minY + (maxY - minY) * static_cast<float>(yi) / static_cast<float>(kRealYSteps);
            if (yi == 0 && std::abs(minY - wallY) < 1e-6f) {
                physY += kEndWallRenderInset;
            }
            if (yi == kRealYSteps && std::abs(maxY - wallY) < 1e-6f) {
                physY -= kEndWallRenderInset;
            }
            auto *row = new QSurfaceDataRow;
            row->reserve(kRealXSteps + 3);
            if (zCenter > 1e-6f) {
                row->push_back(QSurfaceDataItem(QVector3D(-R - 1e-4f, 0.0f, physY)));
            }
            for (int xi = 0; xi <= kRealXSteps; ++xi) {
                const float phi = -static_cast<float>(M_PI_2)
                                  + static_cast<float>(M_PI) * static_cast<float>(xi) / static_cast<float>(kRealXSteps);
                const float physX = R * std::sin(phi);
                const float physZ = zCenter + R * std::cos(phi);
                row->push_back(QSurfaceDataItem(QVector3D(physX, physZ, physY)));
            }
            if (zCenter > 1e-6f) {
                row->push_back(QSurfaceDataItem(QVector3D(R + 1e-4f, 0.0f, physY)));
            }
            dataArray->push_back(row);
        }
        archSeries_->dataProxy()->resetArray(dataArray);

    } else {
        // 默认示意模式：半椭圆截面沿 Z 轴拉伸
        xAxis_->setRange(-kDefaultHalfW - 0.5f, kDefaultHalfW + 0.5f);
        yAxis_->setRange(-0.3f, kDefaultH + 0.5f);
        zAxis_->setRange(-kDefaultLen * 0.5f - 0.5f, kDefaultLen * 0.5f + 0.5f);

        auto *dataArray = new QSurfaceDataArray;
        dataArray->reserve(kZSteps + 1);

        for (int zi = 0; zi <= kZSteps; ++zi) {
            const float z = -kDefaultLen * 0.5f
                            + kDefaultLen * static_cast<float>(zi) / static_cast<float>(kZSteps);
            auto *row = new QSurfaceDataRow;
            row->reserve(kThetaSteps + 1);
            // theta π→0，X 从 -W 单调增到 +W
            for (int ti = kThetaSteps; ti >= 0; --ti) {
                const float theta = static_cast<float>(M_PI)
                                    * static_cast<float>(ti) / static_cast<float>(kThetaSteps);
                const float x = kDefaultHalfW * std::cos(theta);
                const float y = kDefaultH     * std::sin(theta);
                row->push_back(QSurfaceDataItem(QVector3D(x, y, z)));
            }
            dataArray->push_back(row);
        }
        archSeries_->dataProxy()->resetArray(dataArray);
    }
}

// ── 地面（z=0 水平面）────────────────────────────────────────
// 铺在拱正下方，覆盖当前 X（横向）与 Z 轴（纵深）范围，高度固定为 0。
// 图表坐标映射：Y（垂直）= 物理高度，此处恒为 0。

void ArchDemoDialog::buildEndWall() {
    if (!params_.hasRealData || !(params_.A > 0.0)) {
        return;
    }

    const float R = static_cast<float>(params_.A);
    const float zCenter = static_cast<float>(params_.H - params_.A);
    const float wallY = static_cast<float>(params_.wallY);
    const float interiorDirection = std::abs(zAxis_->min() - wallY) < 1e-6f ? 1.0f : -1.0f;
    constexpr int kWallHeightSteps = 24;

    auto *dataArray = new QSurfaceDataArray;
    dataArray->reserve(kWallHeightSteps + 1);
    for (int zi = 0; zi <= kWallHeightSteps; ++zi) {
        const float u = static_cast<float>(zi) / static_cast<float>(kWallHeightSteps);
        auto *row = new QSurfaceDataRow;
        row->reserve(kRealXSteps + 1);
        for (int xi = 0; xi <= kRealXSteps; ++xi) {
            const float phi = -static_cast<float>(M_PI_2)
                              + static_cast<float>(M_PI) * static_cast<float>(xi) / static_cast<float>(kRealXSteps);
            const float x = R * std::sin(phi);
            const float zTop = zCenter + R * std::cos(phi);
            row->push_back(QSurfaceDataItem(
                QVector3D(x, u * zTop, wallY + interiorDirection * u * kEndWallRenderInset)));
        }
        dataArray->push_back(row);
    }
    endWallSeries_->dataProxy()->resetArray(dataArray);
}

void ArchDemoDialog::buildGround() {
    const float x0 = xAxis_->min();
    const float x1 = xAxis_->max();
    const float d0 = zAxis_->min();   // 纵深（物理 Y）方向
    const float d1 = zAxis_->max();

    // 平面只需 2×2 顶点：行 = 纵深，列 = 横向（列必须单调递增）
    auto *dataArray = new QSurfaceDataArray;
    dataArray->reserve(2);
    for (int di = 0; di < 2; ++di) {
        const float depth = (di == 0) ? d0 : d1;
        auto *row = new QSurfaceDataRow;
        row->reserve(2);
        for (int xi = 0; xi < 2; ++xi) {
            const float x = (xi == 0) ? x0 : x1;
            // 图表坐标 (physX, physZ=高度=0, physY=纵深)
            row->push_back(QSurfaceDataItem(QVector3D(x, 0.0f, depth)));
        }
        dataArray->push_back(row);
    }
    groundSeries_->dataProxy()->resetArray(dataArray);
}

// ── 传感器球体 ────────────────────────────────────────────────

void ArchDemoDialog::buildSensors() {
    const QImage tex = buildSensorTexture();

    auto addSensor = [&](float physX, float physY, float physZ) {
        auto *item = new QCustom3DItem;
        item->setMeshFile(QStringLiteral(":/assets/error_sphere.obj"));
        item->setTextureImage(tex);
        // 图表坐标：(physX, physZ, physY)
        item->setPosition(QVector3D(physX, physZ, physY));
        item->setScaling(QVector3D(kSensorScale, kSensorScale, kSensorScale));
        surface_->addCustomItem(item);
        sensorItems_.push_back(item);
    };

    if (params_.hasRealData) {
        // 真实数据：基站用红色球（复用绿色纹理，后续可扩展），标签用绿色球
        // 这里统一用绿色纹理，位置直接取真实坐标
        for (const QVector3D &s : params_.stations) {
            addSensor(s.x(), s.y(), s.z());
        }
        for (const QVector3D &t : params_.tags) {
            addSensor(t.x(), t.y(), t.z());
        }
    } else {
        // 默认示意：均匀分布在半椭圆面上
        for (int si = 0; si < kSensorZ; ++si) {
            const float z = -kDefaultLen * 0.5f
                            + kDefaultLen * (static_cast<float>(si) + 1.0f)
                              / static_cast<float>(kSensorZ + 1);
            for (int ti = 0; ti < kSensorTheta; ++ti) {
                const float thetaDeg = 15.0f + 150.0f * static_cast<float>(ti)
                                               / static_cast<float>(kSensorTheta - 1);
                const float theta = thetaDeg * static_cast<float>(M_PI) / 180.0f;
                const float x = kDefaultHalfW * std::cos(theta);
                const float y = kDefaultH     * std::sin(theta);
                // 默认模式：物理 Z = y（高度），物理 Y = z（纵深）
                addSensor(x, z, y);
            }
        }
    }
}

// ── 震源到各传感器的贴面（沿拱面爬行）距离 ────────────────────────

void ArchDemoDialog::buildSurfaceDistances() {
    // 仅在真实数据模式且有震源时绘制
    if (!params_.hasRealData || !params_.hasHammer) {
        return;
    }
    clearSurfaceDistanceItems();
    if (surfaceDistanceTable_ != nullptr) {
        surfaceDistanceTable_->setRowCount(0);
        surfaceDistanceTable_->setVisible(true);
    }

    surfdist::ArchGeom g;
    g.R = params_.A;   // A 存的是圆弧半径 R
    g.H = params_.H;
    g.wallY = params_.wallY;
    // wallY 目前拱-拱情形用不到，保持默认

    const QVector3D &src = params_.hammerPoint;

    // 图表坐标映射：(physX, physZ, physY)。src 物理坐标 (x=横向, y=纵深, z=高度)
    auto toChart = [](const QVector3D &p) {
        return QVector3D(p.x(), p.z(), p.y());
    };

    // 拱面上按角度 φ、纵深 y 反算物理坐标（用于沿面画爬行路径）
    auto archPointAtChart = [&](double phi, double y) {
        const double zc = g.zc();
        const float physX = static_cast<float>(g.R * std::sin(phi));
        const float physZ = static_cast<float>(zc + g.R * std::cos(phi));
        return QVector3D(physX, physZ, static_cast<float>(y));  // 已是图表坐标
    };

    // 1) 震源球（红色实心，区别于绿色传感器）+ "src" 标注
    {
        QImage srcTex(64, 64, QImage::Format_ARGB32_Premultiplied);
        srcTex.fill(Qt::transparent);
        QPainter p(&srcTex);
        p.setRenderHint(QPainter::Antialiasing);
        QRadialGradient rg(QPointF(32, 32), 28, QPointF(26, 24));
        rg.setColorAt(0.0, QColor(255, 140, 120));
        rg.setColorAt(0.6, QColor(220, 60, 50));
        rg.setColorAt(1.0, QColor(120, 20, 20));
        p.setBrush(rg);
        p.setPen(Qt::NoPen);
        p.drawEllipse(QRectF(4, 4, 56, 56));
        p.end();

        auto *item = new QCustom3DItem;
        item->setMeshFile(QStringLiteral(":/assets/error_sphere.obj"));
        item->setTextureImage(srcTex);
        item->setPosition(toChart(src));
        item->setScaling(QVector3D(kSensorScale * 1.3f, kSensorScale * 1.3f, kSensorScale * 1.3f));
        surface_->addCustomItem(item);
        surfaceDistanceItems_.push_back(item);

        auto *label = new QCustom3DLabel;
        label->setText(QStringLiteral("src"));
        label->setPosition(toChart(src) + QVector3D(0.0f, 0.25f, 0.0f));
        label->setScaling(QVector3D(0.9f, 0.9f, 0.9f));
        label->setFacingCamera(true);
        surface_->addCustomItem(label);
        surfaceDistanceItems_.push_back(label);
    }

    // 2) 对每个传感器（真实数据模式下 tags + stations 都在拱面上）画贴面路径 + 距离标注
    std::vector<QVector3D> targets;
    targets.reserve(params_.tags.size() + params_.stations.size());
    for (const QVector3D &t : params_.tags)     targets.push_back(t);
    for (const QVector3D &s : params_.stations) targets.push_back(s);

    constexpr double kWallFaceToleranceMeters = 0.10;
    auto faceForPoint = [&](const QVector3D &point) {
        return std::abs(static_cast<double>(point.y()) - g.wallY) <= kWallFaceToleranceMeters
            ? surfdist::Face::Wall
            : surfdist::Face::Arch;
    };
    auto appendWallSegment = [&](const QVector3D &from, const QVector3D &to,
                                 int steps, std::vector<QVector3D> &path) {
        for (int i = 0; i <= steps; ++i) {
            const float u = static_cast<float>(i) / static_cast<float>(steps);
            path.push_back(toChart(from * (1.0f - u) + to * u));
        }
    };
    auto appendArchSegment = [&](double fromPhi, double fromY, double toPhi, double toY,
                                 int steps, std::vector<QVector3D> &path) {
        for (int i = 0; i <= steps; ++i) {
            const double u = static_cast<double>(i) / static_cast<double>(steps);
            path.push_back(archPointAtChart(fromPhi + (toPhi - fromPhi) * u,
                                            fromY + (toY - fromY) * u));
        }
    };
    const surfdist::Face srcFace = faceForPoint(src);

    for (size_t targetIndex = 0; targetIndex < targets.size(); ++targetIndex) {
        const QVector3D &tgt = targets[targetIndex];
        // 拱-拱贴面距离（径向天线偏移已在 archPhi 内自动消除）
        const surfdist::Face tgtFace = faceForPoint(tgt);
        const double dist = surfdist::surfaceDistance(src, tgt, srcFace, tgtFace, g);
        if (std::isnan(dist)) {
            continue;
        }

        if (targetIndex < params_.tags.size() && surfaceDistanceTable_ != nullptr) {
            const int row = surfaceDistanceTable_->rowCount();
            surfaceDistanceTable_->insertRow(row);
            surfaceDistanceTable_->setItem(
                row, 0, new QTableWidgetItem(QStringLiteral("从机 %1 - 震源").arg(targetIndex + 1)));
            surfaceDistanceTable_->setItem(
                row, 1, new QTableWidgetItem(QStringLiteral("%1").arg(dist, 0, 'f', 3)));
        }

        std::vector<QVector3D> path;
        constexpr int kPathSteps = 24;
        if (srcFace == surfdist::Face::Arch && tgtFace == surfdist::Face::Arch) {
            appendArchSegment(surfdist::archPhi(src, g), src.y(),
                              surfdist::archPhi(tgt, g), tgt.y(), kPathSteps, path);
        } else if (srcFace == surfdist::Face::Wall && tgtFace == surfdist::Face::Wall) {
            appendWallSegment(src, tgt, kPathSteps, path);
        } else {
            const QVector3D &wallPoint = srcFace == surfdist::Face::Wall ? src : tgt;
            const QVector3D &archPoint = srcFace == surfdist::Face::Arch ? src : tgt;
            const double seamPhi = surfdist::wallArchSeamPhi(wallPoint, archPoint, g);
            const QVector3D seam = surfdist::archBoundaryPoint(seamPhi, g);
            if (srcFace == surfdist::Face::Wall) {
                appendWallSegment(src, seam, kPathSteps / 2, path);
                appendArchSegment(seamPhi, g.wallY, surfdist::archPhi(tgt, g), tgt.y(),
                                  kPathSteps / 2, path);
            } else {
                appendArchSegment(surfdist::archPhi(src, g), src.y(), seamPhi, g.wallY,
                                  kPathSteps / 2, path);
                appendWallSegment(seam, tgt, kPathSteps / 2, path);
            }
        }

        // 沿拱面撒点画爬行路径（φ、y 线性插值，映射回圆弧）
        for (const QVector3D &point : path) {
            auto *dot = new QCustom3DItem;
            dot->setMeshFile(QStringLiteral(":/assets/error_sphere.obj"));
            QImage lineTex(8, 8, QImage::Format_ARGB32_Premultiplied);
            lineTex.fill(QColor(255, 200, 40));
            dot->setTextureImage(lineTex);
            dot->setPosition(point);
            dot->setScaling(QVector3D(0.025f, 0.025f, 0.025f));
            surface_->addCustomItem(dot);
            surfaceDistanceItems_.push_back(dot);
        }

        // 路径中点放距离标注
        auto *label = new QCustom3DLabel;
        label->setText(QStringLiteral("%1 m").arg(dist, 0, 'f', 2));
        label->setPosition(path[path.size() / 2] + QVector3D(0.0f, 0.15f, 0.0f));
        label->setScaling(QVector3D(0.7f, 0.7f, 0.7f));
        label->setFacingCamera(true);
        surface_->addCustomItem(label);
        surfaceDistanceItems_.push_back(label);
    }
}

void ArchDemoDialog::clearSurfaceDistanceItems() {
    for (QCustom3DItem *item : surfaceDistanceItems_) {
        surface_->releaseCustomItem(item);
        delete item;
    }
    surfaceDistanceItems_.clear();
    if (surfaceDistanceTable_ != nullptr) {
        surfaceDistanceTable_->setRowCount(0);
        surfaceDistanceTable_->setVisible(false);
    }
}
