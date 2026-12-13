#include "UwbPlanarGraph.h"

#include <QFontMetrics>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPaintEvent>
#include <QPen>
#include <QtGlobal>
#include <algorithm>
#include <cmath>
#include <limits>

namespace {

constexpr int kMarginLeft = 58;
constexpr int kMarginRight = 26;
constexpr int kMarginTop = 20;
constexpr int kMarginBottom = 46;
constexpr int kPointRadiusStation = 6;
constexpr int kPointRadiusTag = 5;
constexpr float kTagSquareHalfSideMeters = 0.025f;
constexpr float kAxisPaddingMeters = 0.35f;
constexpr float kMinAxisSpanMeters = 2.0f;
constexpr float kMinLabZoomFactor = 0.1f;
constexpr float kMaxLabZoomFactor = 20.0f;
constexpr float kWheelZoomBase = 0.85f;
constexpr float kLabTickX = 1.10f;
constexpr float kLabTickY = 1.14f;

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

struct PlotGeometry {
    QRect  plotRect;
    double scale; // pixels per meter (equal for x and y)
};

PlotGeometry computePlotGeometry(const QRect &widgetRect,
                                  double xSpan, double ySpan) {
    QRect base = widgetRect.adjusted(kMarginLeft, kMarginTop, -kMarginRight, -kMarginBottom);
    const double scaleX = base.width()  / std::max(1e-9, xSpan);
    const double scaleY = base.height() / std::max(1e-9, ySpan);
    const double scale  = std::min(scaleX, scaleY);
    return { base, scale };
}

} // namespace

UwbPlanarGraph::UwbPlanarGraph(QWidget *parent)
    : QWidget(parent) {
    setMinimumSize(800, 600);
    setAutoFillBackground(true);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
}

bool UwbPlanarGraph::isFiniteVec3(const QVector3D &v) {
    return std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z());
}

float UwbPlanarGraph::roundDownToStep(float value, float step) {
    return std::floor(value / step) * step;
}

float UwbPlanarGraph::roundUpToStep(float value, float step) {
    return std::ceil(value / step) * step;
}

float UwbPlanarGraph::chooseAdaptiveStep(float span) {
    if (!std::isfinite(span) || span <= 0.0f) {
        return 1.0f;
    }

    // 目标刻度数约 8~10 个，步长选取 1/2/5*10^n 的“漂亮数”。
    const float rough = span / 9.0f;
    const float exponent = std::floor(std::log10(std::max(rough, 1e-6f)));
    const float base = std::pow(10.0f, exponent);
    const float normalized = rough / base;

    float nice = 1.0f;
    if (normalized <= 1.0f) {
        nice = 1.0f;
    } else if (normalized <= 2.0f) {
        nice = 2.0f;
    } else if (normalized <= 5.0f) {
        nice = 5.0f;
    } else {
        nice = 10.0f;
    }
    return nice * base;
}

void UwbPlanarGraph::setLabMode(bool enabled) {
    labMode_ = enabled;
    if (!labMode_) {
        labZoomFactor_ = 1.0f;
    }
    panOffsetX_ = 0.0;
    panOffsetY_ = 0.0;
    updateAxisRangesFromDataBounds();
    update();
}

void UwbPlanarGraph::setLabZoomFactor(float factor) {
    const float clamped = std::clamp(factor, kMinLabZoomFactor, kMaxLabZoomFactor);
    if (std::abs(clamped - labZoomFactor_) < 1e-6f) {
        return;
    }
    labZoomFactor_ = clamped;

    const QPointF center(0.5f * (minX_ + maxX_), 0.5f * (minY_ + maxY_));
    applyLabZoomAroundCenter(center);
    recalculateTickSpacingFromCurrentView();
    update();
}

void UwbPlanarGraph::fitToData() {
    panOffsetX_ = 0.0;
    panOffsetY_ = 0.0;
    resetViewToData();
    update();
}

void UwbPlanarGraph::setUuidLabelsEnabled(bool enabled) {
    uuidLabelsEnabled_ = enabled;
    update();
}

void UwbPlanarGraph::setErrorCirclesEnabled(bool enabled) {
    if (errorCirclesEnabled_ == enabled) {
        return;
    }
    errorCirclesEnabled_ = enabled;
    update();
}

void UwbPlanarGraph::setHammerPoint(const QVector3D &point, const QString &label, bool enabled) {
    hammerPointEnabled_ = enabled;
    hammerPoint_.point = QPointF(point.x(), point.y());
    hammerPoint_.label = label;
    update();
}

void UwbPlanarGraph::updateData(const std::vector<QVector3D> &stations,
                                const std::vector<QVector3D> &tags,
                                const std::vector<double> &tagErrors,
                                const std::vector<uint32_t> &nodeAddrs,
                                const std::vector<int> &tagConnectionCounts) {
    stations_.clear();
    tags_.clear();
    tagErrors_.clear();
    tagConnectionCounts_.clear();

    float minX = std::numeric_limits<float>::max();
    float minY = std::numeric_limits<float>::max();
    float maxX = std::numeric_limits<float>::lowest();
    float maxY = std::numeric_limits<float>::lowest();

    auto expandBounds = [&](float x, float y, float radius) {
        minX = std::min(minX, x - radius);
        maxX = std::max(maxX, x + radius);
        minY = std::min(minY, y - radius);
        maxY = std::max(maxY, y + radius);
    };

    stations_.reserve(stations.size());
    for (size_t i = 0; i < stations.size(); ++i) {
        const QVector3D &p = stations[i];
        if (!isFiniteVec3(p)) {
            continue;
        }

        QString label = QStringLiteral("基站%1").arg(i);
        if (i < nodeAddrs.size()) {
            label = QStringLiteral("%1").arg(nodeAddrs[i], 6, 16, QLatin1Char('0')).toUpper();
        }

        stations_.push_back({QPointF(p.x(), p.y()), label});
        expandBounds(p.x(), p.y(), 0.2f);
    }

    tags_.reserve(tags.size());
    tagErrors_.reserve(tags.size());
    tagConnectionCounts_.reserve(tags.size());
    for (size_t i = 0; i < tags.size(); ++i) {
        const QVector3D &p = tags[i];
        if (!isFiniteVec3(p)) {
            continue;
        }

        QString label = QStringLiteral("从机%1").arg(i);
        const size_t addrIndex = stations.size() + i;
        if (addrIndex < nodeAddrs.size()) {
            label = QStringLiteral("%1").arg(nodeAddrs[addrIndex], 6, 16, QLatin1Char('0')).toUpper();
        }

        const double err = (i < tagErrors.size() && std::isfinite(tagErrors[i])) ? std::max(0.0, tagErrors[i]) : 0.0;
        const int connectionCount = i < tagConnectionCounts.size() ? tagConnectionCounts[i] : -1;
        tags_.push_back({QPointF(p.x(), p.y()), label});
        tagErrors_.push_back(err);
        tagConnectionCounts_.push_back(connectionCount);

        const float radius = static_cast<float>(err);
        expandBounds(p.x(), p.y(), radius);
    }

    if (!std::isfinite(minX) || !std::isfinite(maxX) || minX >= maxX
        || !std::isfinite(minY) || !std::isfinite(maxY) || minY >= maxY) {
        hasDataBounds_ = false;
        dataMinX_ = -6.0f;
        dataMaxX_ = 6.0f;
        dataMinY_ = -4.0f;
        dataMaxY_ = 4.0f;
        minX_ = dataMinX_;
        maxX_ = dataMaxX_;
        minY_ = dataMinY_;
        maxY_ = dataMaxY_;
    } else {
        hasDataBounds_ = true;
        dataMinX_ = minX - kAxisPaddingMeters;
        dataMaxX_ = maxX + kAxisPaddingMeters;
        dataMinY_ = minY - kAxisPaddingMeters;
        dataMaxY_ = maxY + kAxisPaddingMeters;
        updateAxisRangesFromDataBounds();
    }

    update();
}

void UwbPlanarGraph::recalculateTickSpacingFromCurrentView() {
    // 嵌入式版本没有实验室模式切换，始终沿用独立软件实验室模式的网格。
    tickSpacingX_ = kLabTickX;
    tickSpacingY_ = kLabTickY;
}

void UwbPlanarGraph::updateAxisRangesFromDataBounds() {
    if (!hasDataBounds_) {
        tickSpacingX_ = kLabTickX;
        tickSpacingY_ = kLabTickY;
        minX_ = -6.0f;
        maxX_ = 6.0f;
        minY_ = -4.0f;
        maxY_ = 4.0f;
        return;
    }

    float minX = dataMinX_;
    float maxX = dataMaxX_;
    float minY = dataMinY_;
    float maxY = dataMaxY_;

    if (maxX - minX < kMinAxisSpanMeters) {
        const float c = 0.5f * (minX + maxX);
        minX = c - 0.5f * kMinAxisSpanMeters;
        maxX = c + 0.5f * kMinAxisSpanMeters;
    }
    if (maxY - minY < kMinAxisSpanMeters) {
        const float c = 0.5f * (minY + maxY);
        minY = c - 0.5f * kMinAxisSpanMeters;
        maxY = c + 0.5f * kMinAxisSpanMeters;
    }

    // 数据范围仍自适应，但边界与固定网格对齐。
    tickSpacingX_ = kLabTickX;
    tickSpacingY_ = kLabTickY;

    minX_ = roundDownToStep(minX, tickSpacingX_);
    maxX_ = roundUpToStep(maxX, tickSpacingX_);
    minY_ = roundDownToStep(minY, tickSpacingY_);
    maxY_ = roundUpToStep(maxY, tickSpacingY_);

    if (labZoomFactor_ != 1.0f) {
        const QPointF center(0.5f * (minX_ + maxX_), 0.5f * (minY_ + maxY_));
        applyLabZoomAroundCenter(center);
    }
}

void UwbPlanarGraph::applyLabZoomAroundCenter(const QPointF &center) {
    const float clamped = std::clamp(labZoomFactor_, kMinLabZoomFactor, kMaxLabZoomFactor);
    labZoomFactor_ = clamped;

    const float spanX = std::max(1e-6f, maxX_ - minX_);
    const float spanY = std::max(1e-6f, maxY_ - minY_);
    const float zoomedSpanX = std::max(1e-6f, spanX / clamped);
    const float zoomedSpanY = std::max(1e-6f, spanY / clamped);

    minX_ = static_cast<float>(center.x()) - 0.5f * zoomedSpanX;
    maxX_ = static_cast<float>(center.x()) + 0.5f * zoomedSpanX;
    minY_ = static_cast<float>(center.y()) - 0.5f * zoomedSpanY;
    maxY_ = static_cast<float>(center.y()) + 0.5f * zoomedSpanY;
}

void UwbPlanarGraph::resetViewToData() {
    panOffsetX_ = 0.0;
    panOffsetY_ = 0.0;
    if (!hasDataBounds_) {
        updateAxisRangesFromDataBounds();
        return;
    }

    updateAxisRangesFromDataBounds();
}

QPointF UwbPlanarGraph::pixelToWorld(const QPoint &pixelPos) const {
    const double xSpan = std::max(1e-9, static_cast<double>(maxX_ - minX_));
    const double ySpan = std::max(1e-9, static_cast<double>(maxY_ - minY_));
    const auto [plotRect, scale] = computePlotGeometry(rect(), xSpan, ySpan);
    const double dispXSpan = plotRect.width()  / scale;
    const double dispYSpan = plotRect.height() / scale;
    const double dispMinX = 0.5 * (minX_ + maxX_) - 0.5 * dispXSpan - panOffsetX_ / scale;
    const double dispMinY = 0.5 * (minY_ + maxY_) - 0.5 * dispYSpan + panOffsetY_ / scale;
    const double x = dispMinX + (static_cast<double>(pixelPos.x()) - plotRect.left())  / scale;
    const double y = dispMinY + (static_cast<double>(plotRect.bottom()) - pixelPos.y()) / scale;
    return QPointF(x, y);
}

void UwbPlanarGraph::zoomAroundPixel(const QPoint &pixelPos, float zoomFactor) {
    if (zoomFactor <= 0.0f || !std::isfinite(zoomFactor)) {
        return;
    }

    const double xSpan = std::max(1e-9, static_cast<double>(maxX_ - minX_));
    const double ySpan = std::max(1e-9, static_cast<double>(maxY_ - minY_));
    const auto [plotRect, scale] = computePlotGeometry(rect(), xSpan, ySpan);
    if (!plotRect.contains(pixelPos)) {
        return;
    }

    // 先将像素偏移提交到数据范围，清零偏移
    const float dxData = -static_cast<float>(panOffsetX_ / scale);
    const float dyData =  static_cast<float>(panOffsetY_ / scale);
    minX_ += dxData; maxX_ += dxData;
    minY_ += dyData; maxY_ += dyData;
    panOffsetX_ = 0.0;
    panOffsetY_ = 0.0;

    // 以鼠标位置为锚点缩放
    const QPointF anchor = pixelToWorld(pixelPos);
    const float newXSpan = std::clamp(static_cast<float>(xSpan) * zoomFactor, 0.25f, 200.0f);
    const float newYSpan = std::clamp(static_cast<float>(ySpan) * zoomFactor, 0.25f, 200.0f);

    const double fracX = (pixelPos.x() - plotRect.left()) / static_cast<double>(plotRect.width());
    const double fracY = (plotRect.bottom() - pixelPos.y()) / static_cast<double>(plotRect.height());
    minX_ = static_cast<float>(anchor.x()) - static_cast<float>(fracX) * newXSpan;
    maxX_ = minX_ + newXSpan;
    minY_ = static_cast<float>(anchor.y()) - static_cast<float>(fracY) * newYSpan;
    maxY_ = minY_ + newYSpan;

    recalculateTickSpacingFromCurrentView();
    update();
}

void UwbPlanarGraph::panByPixels(const QPoint &delta) {
    panOffsetX_ += delta.x();
    panOffsetY_ += delta.y();
    update();
}

bool UwbPlanarGraph::saveScreenshot(const QString &filePath) {
    QImage image(size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    render(&image);
    return image.save(filePath);
}

void UwbPlanarGraph::paintEvent(QPaintEvent *event) {
    QWidget::paintEvent(event);
    Q_UNUSED(event);

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    painter.fillRect(rect(), QColor(248, 249, 250));

    QRect plotRect = rect().adjusted(kMarginLeft, kMarginTop, -kMarginRight, -kMarginBottom);
    if (plotRect.width() <= 0 || plotRect.height() <= 0) {
        return;
    }

    const double xSpanData = std::max(1e-9, static_cast<double>(maxX_ - minX_));
    const double ySpanData = std::max(1e-9, static_cast<double>(maxY_ - minY_));
    const auto [equalPlotRect, scale] = computePlotGeometry(rect(), xSpanData, ySpanData);
    plotRect = equalPlotRect;

    // 用等比例 scale 反推铺满 plotRect 所需的显示范围，以数据中心为基准扩展
    const double dispXSpan = plotRect.width()  / scale;
    const double dispYSpan = plotRect.height() / scale;
    const double centerX = 0.5 * (minX_ + maxX_);
    const double centerY = 0.5 * (minY_ + maxY_);
    // panOffset 折算进显示范围，确保网格/刻度始终覆盖实际可见区域
    const double dispMinX = centerX - 0.5 * dispXSpan - panOffsetX_ / scale;
    const double dispMinY = centerY - 0.5 * dispYSpan + panOffsetY_ / scale;

    auto mapToPixel = [&](const QPointF &p) {
        const double px = plotRect.left()   + (p.x() - dispMinX) * scale;
        const double py = plotRect.bottom() - (p.y() - dispMinY) * scale;
        return QPointF(px, py);
    };

    const float dispMinXf = static_cast<float>(dispMinX);
    const float dispMinYf = static_cast<float>(dispMinY);
    const float dispMaxXf = static_cast<float>(dispMinX + dispXSpan);
    const float dispMaxYf = static_cast<float>(dispMinY + dispYSpan);

    // 网格线从 disp 范围内对齐到刻度步长的起点开始绘制
    const float gridStartX = roundDownToStep(dispMinXf, tickSpacingX_);
    const float gridStartY = roundDownToStep(dispMinYf, tickSpacingY_);

    painter.setClipRect(plotRect);

    painter.setPen(QPen(QColor(220, 223, 228), 1));
    for (float x = gridStartX; x <= dispMaxXf + 1e-4f; x += tickSpacingX_) {
        const QPointF a = mapToPixel(QPointF(x, dispMinYf));
        const QPointF b = mapToPixel(QPointF(x, dispMaxYf));
        painter.drawLine(a, b);
    }
    for (float y = gridStartY; y <= dispMaxYf + 1e-4f; y += tickSpacingY_) {
        const QPointF a = mapToPixel(QPointF(dispMinXf, y));
        const QPointF b = mapToPixel(QPointF(dispMaxXf, y));
        painter.drawLine(a, b);
    }

    painter.setPen(QPen(QColor(130, 135, 145), 1));
    painter.drawRect(plotRect);

    if (dispMinYf <= 0.0f && dispMaxYf >= 0.0f) {
        painter.setPen(QPen(QColor(90, 94, 103), 1.4));
        painter.drawLine(mapToPixel(QPointF(dispMinXf, 0.0f)), mapToPixel(QPointF(dispMaxXf, 0.0f)));
    }
    if (dispMinXf <= 0.0f && dispMaxXf >= 0.0f) {
        painter.setPen(QPen(QColor(90, 94, 103), 1.4));
        painter.drawLine(mapToPixel(QPointF(0.0f, dispMinYf)), mapToPixel(QPointF(0.0f, dispMaxYf)));
    }

    painter.setClipping(false);

    QFontMetrics fm(painter.font());
    painter.setPen(QPen(QColor(90, 94, 103), 1));
    for (float x = gridStartX; x <= dispMaxXf + 1e-4f; x += tickSpacingX_) {
        const QPointF p = mapToPixel(QPointF(x, dispMinYf));
        const QString text = QString::number(x, 'f', 2);
        painter.drawText(QPointF(p.x() - fm.horizontalAdvance(text) * 0.5, plotRect.bottom() + 20), text);
    }
    for (float y = gridStartY; y <= dispMaxYf + 1e-4f; y += tickSpacingY_) {
        const QPointF p = mapToPixel(QPointF(dispMinXf, y));
        const QString text = QString::number(y, 'f', 2);
        painter.drawText(QPointF(plotRect.left() - 12 - fm.horizontalAdvance(text), p.y() + fm.ascent() * 0.4), text);
    }

    painter.setPen(QPen(QColor(60, 66, 77), 1.2));
    painter.drawText(QPointF(plotRect.center().x() - 24, height() - 12), QStringLiteral("X / m"));
    painter.save();
    painter.translate(14, plotRect.center().y() + 24);
    painter.rotate(-90.0);
    painter.drawText(QPointF(0, 0), QStringLiteral("Y / m"));
    painter.restore();

    if (errorCirclesEnabled_) {
        for (size_t i = 0; i < tags_.size() && i < tagErrors_.size(); ++i) {
            const QPointF center = mapToPixel(tags_[i].point);
            const double radiusMeter = std::max(0.0, tagErrors_[i]);
            const double radiusPixel = radiusMeter * scale;

            painter.setPen(QPen(QColor(30, 30, 30), 1, Qt::DashLine));
            painter.setBrush(Qt::NoBrush);
            painter.drawEllipse(center, radiusPixel, radiusPixel);
        }
    }

    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(220, 50, 47));
    for (const Item &item : stations_) {
        const QPointF p = mapToPixel(item.point);
        painter.drawEllipse(p, kPointRadiusStation, kPointRadiusStation);
    }

    for (size_t i = 0; i < tags_.size(); ++i) {
        const Item &item = tags_[i];
        const int connectionCount = i < tagConnectionCounts_.size() ? tagConnectionCounts_[i] : -1;
        painter.setBrush(tagColorByConnectionCount(connectionCount));
        const QPointF p = mapToPixel(item.point);
        painter.drawEllipse(p, kPointRadiusTag, kPointRadiusTag);
    }

    painter.setBrush(Qt::NoBrush);
    for (size_t i = 0; i < tags_.size(); ++i) {
        const Item &item = tags_[i];
        const int connectionCount = i < tagConnectionCounts_.size() ? tagConnectionCounts_[i] : -1;
        const QColor squareColor = tagColorByConnectionCount(connectionCount).darker(150);
        painter.setPen(QPen(squareColor, 1.1));

        const QPointF w0(item.point.x() - kTagSquareHalfSideMeters, item.point.y() - kTagSquareHalfSideMeters);
        const QPointF w1(item.point.x() + kTagSquareHalfSideMeters, item.point.y() - kTagSquareHalfSideMeters);
        const QPointF w2(item.point.x() + kTagSquareHalfSideMeters, item.point.y() + kTagSquareHalfSideMeters);
        const QPointF w3(item.point.x() - kTagSquareHalfSideMeters, item.point.y() + kTagSquareHalfSideMeters);

        QPolygonF square;
        square << mapToPixel(w0) << mapToPixel(w1) << mapToPixel(w2) << mapToPixel(w3);
        painter.drawPolygon(square);
    }

    if (hammerPointEnabled_) {
        const QPointF center = mapToPixel(hammerPoint_.point);
        const double outerRadius = 11.0;
        const double innerRadius = outerRadius * 0.46;
        constexpr double kPi = 3.14159265358979323846;
        QPolygonF star;
        for (int i = 0; i < 10; ++i) {
            const double angleDeg = -90.0 + i * 36.0;
            const double angleRad = angleDeg * kPi / 180.0;
            const double radius = (i % 2 == 0) ? outerRadius : innerRadius;
            const QPointF vertex(center.x() + radius * std::cos(angleRad),
                                 center.y() + radius * std::sin(angleRad));
            star << vertex;
        }

        painter.setPen(QPen(QColor(155, 88, 0), 1.2));
        painter.setBrush(QColor(255, 195, 35));
        painter.drawPolygon(star);
        painter.setPen(QPen(QColor(155, 88, 0), 1));
        painter.drawText(QPointF(center.x() + 12, center.y() - 10), hammerPoint_.label);
    }

    if (uuidLabelsEnabled_) {
        painter.setPen(QPen(QColor(95, 30, 30), 1));
        for (const Item &item : stations_) {
            const QPointF p = mapToPixel(item.point);
            painter.drawText(QPointF(p.x() + 8, p.y() - 8), item.label);
        }

        for (size_t i = 0; i < tags_.size(); ++i) {
            const Item &item = tags_[i];
            const int connectionCount = i < tagConnectionCounts_.size() ? tagConnectionCounts_[i] : -1;
            painter.setPen(QPen(tagColorByConnectionCount(connectionCount).darker(170), 1));
            const QPointF p = mapToPixel(item.point);
            painter.drawText(QPointF(p.x() + 8, p.y() - 8), item.label);
        }
    }
}

void UwbPlanarGraph::wheelEvent(QWheelEvent *event) {
    if (event == nullptr) {
        return;
    }

    const float steps = static_cast<float>(event->angleDelta().y()) / 120.0f;
    if (steps == 0.0f) {
        event->accept();
        return;
    }

    const float zoomFactor = std::pow(kWheelZoomBase, steps);
    zoomAroundPixel(event->position().toPoint(), zoomFactor);
    event->accept();
}

void UwbPlanarGraph::mousePressEvent(QMouseEvent *event) {
    if (event == nullptr) {
        return;
    }

    if (event->button() == Qt::LeftButton) {
        dragging_ = true;
        lastMousePos_ = event->pos();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }

    QWidget::mousePressEvent(event);
}

void UwbPlanarGraph::mouseMoveEvent(QMouseEvent *event) {
    if (event == nullptr) {
        return;
    }

    if (dragging_ && (event->buttons() & Qt::LeftButton)) {
        const QPoint delta = event->pos() - lastMousePos_;
        lastMousePos_ = event->pos();
        panByPixels(delta);
        event->accept();
        return;
    }

    QWidget::mouseMoveEvent(event);
}

void UwbPlanarGraph::mouseReleaseEvent(QMouseEvent *event) {
    if (event == nullptr) {
        return;
    }

    if (event->button() == Qt::LeftButton) {
        dragging_ = false;
        unsetCursor();
        event->accept();
        return;
    }

    QWidget::mouseReleaseEvent(event);
}

void UwbPlanarGraph::mouseDoubleClickEvent(QMouseEvent *event) {
    if (event == nullptr) {
        return;
    }

    if (event->button() == Qt::LeftButton) {
        resetViewToData();
        event->accept();
        return;
    }

    QWidget::mouseDoubleClickEvent(event);
}
