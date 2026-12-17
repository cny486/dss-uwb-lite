#pragma once

#include <QColor>
#include <QSet>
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
    void setPreserveView(bool enabled) { preserveView_ = enabled; }
    void setAdvancingStyles(const QSet<QString>& candidates, const QSet<QString>& confirmed, const QSet<QString>& optimized = {}) {
        candidates_ = candidates;
        confirmed_ = confirmed;
        optimized_ = optimized;
    }
    void setPointMarks(const QString &selected, const QSet<QString> &verified) { selectedUuid_=selected; verifiedUuids_=verified; update(); }

    bool saveScreenshot(const QString &filePath);

signals:
    void devicePointClicked(const QString &uuid);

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
        QString uuid;
    };

    bool uuidLabelsEnabled_ = true;
    bool errorCirclesEnabled_ = false;
    bool labMode_ = false;
    float tickSpacingX_ = 1.0f;
    float tickSpacingY_ = 1.0f;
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
    QSet<QString> candidates_;
    QSet<QString> confirmed_, optimized_;
    bool preserveView_ = false;
    QString selectedUuid_;
    QSet<QString> verifiedUuids_;
    bool dragging_ = false;
    bool dragMoved_ = false;
    bool suppressDoubleClickRelease_ = false;
    unsigned int clickGeneration_ = 0;
    QPoint lastMousePos_;
    QPoint pressPos_;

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
