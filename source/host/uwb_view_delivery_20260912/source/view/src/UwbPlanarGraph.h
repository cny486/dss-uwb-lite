#pragma once

#include <QColor>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QPointF>
#include <QString>
#include <QVector3D>
#include <QWidget>
#include <cstdint>
#include <vector>

class UwbPlanarGraph : public QWidget {
    Q_OBJECT

public:
    explicit UwbPlanarGraph(QWidget *parent = nullptr);

    void updateData(const std::vector<QVector3D> &stations,
                    const std::vector<QVector3D> &tags,
                    const std::vector<double> &tagErrors,
                    const std::vector<uint32_t> &nodeAddrs = std::vector<uint32_t>(),
                    const std::vector<int> &tagConnectionCounts = std::vector<int>());

    void setErrorCirclesEnabled(bool enabled);
    bool isErrorCirclesEnabled() const { return errorCirclesEnabled_; }

    void setUuidLabelsEnabled(bool enabled);
    bool isUuidLabelsEnabled() const { return uuidLabelsEnabled_; }
    void setHammerPoint(const QVector3D &point, const QString &label, bool enabled);
    void setLabMode(bool enabled);
    void setLabZoomFactor(float factor);
    float labZoomFactor() const { return labZoomFactor_; }
    void fitToData();

    bool saveScreenshot(const QString &filePath);

protected:
    void paintEvent(QPaintEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;

private:
    struct Item {
        QPointF point;
        QString label;
    };

    bool uuidLabelsEnabled_ = true;
    bool errorCirclesEnabled_ = false;
    bool labMode_ = false;
    // 嵌入式视图固定采用独立软件实验室模式的平面网格间隔。
    float tickSpacingX_ = 1.10f;
    float tickSpacingY_ = 1.14f;
    bool hasDataBounds_ = false;
    float dataMinX_ = -6.0f;
    float dataMaxX_ = 6.0f;
    float dataMinY_ = -4.0f;
    float dataMaxY_ = 4.0f;
    float minX_ = -6.0f;
    float maxX_ = 6.0f;
    float minY_ = -4.0f;
    float maxY_ = 4.0f;
    float labZoomFactor_ = 1.0f;
    double panOffsetX_ = 0.0;
    double panOffsetY_ = 0.0;

    std::vector<Item> stations_;
    std::vector<Item> tags_;
    std::vector<double> tagErrors_;
    std::vector<int> tagConnectionCounts_;
    bool hammerPointEnabled_ = false;
    Item hammerPoint_;
    bool dragging_ = false;
    QPoint lastMousePos_;

    static bool isFiniteVec3(const QVector3D &v);
    static float roundDownToStep(float value, float step);
    static float roundUpToStep(float value, float step);
    static float chooseAdaptiveStep(float span);
    void updateAxisRangesFromDataBounds();
    void applyLabZoomAroundCenter(const QPointF &center);
    void recalculateTickSpacingFromCurrentView();
    void resetViewToData();
    QPointF pixelToWorld(const QPoint &pixelPos) const;
    void zoomAroundPixel(const QPoint &pixelPos, float zoomFactor);
    void panByPixels(const QPoint &delta);
};
