#pragma once

#include <QObject>
#include <QSet>
#include <QVector3D>
#include <vector>

class Q3DScatter;
class QValue3DAxis;
class QScatter3DSeries;
class QCustom3DItem;
class QCustom3DLabel;
class Q3DInputHandler;
class QWidget;
class QPoint;

// 封装全部 Q3DScatter 渲染逻辑，与 MainWindow 彻底解耦。
// MainWindow 只需：
//   1) getGraphContainer() 拿到容器插入 UI
//   2) setYawAngle()       控制视角
//   3) updateData()        喂入解算结果
class UwbScatterGraph : public QObject {
    Q_OBJECT

public:
    explicit UwbScatterGraph(QObject *parent = nullptr);
    ~UwbScatterGraph() override;

    // 返回可嵌入 UI 布局的窗口容器（首次调用时以 parentWidget 为父创建）
    QWidget *getGraphContainer(QWidget *parentWidget);

    // 设置视角偏转角（0° 恢复默认 FrontHigh 视角）
    void setYawAngle(float yawDegrees);
    void setPreserveView(bool enabled) { preserveView_ = enabled; }
    void setAdvancingStyles(const QSet<QString>& candidates, const QSet<QString>& confirmed, const QSet<QString>& optimized = {}) {
        candidates_ = candidates;
        confirmed_ = confirmed;
        optimized_ = optimized;
    }
    void setPointMarks(const QString &selected, const QSet<QString> &verified);

    // 喂入一次解算结果，内部完成散点/误差圈刷新与坐标轴自适应
    void updateData(const std::vector<QVector3D> &stations,
                    const std::vector<QVector3D> &tags,
                    const std::vector<double>    &tagErrors,
                    const std::vector<uint32_t>  &nodeAddrs = std::vector<uint32_t>(),
                    const std::vector<int>       &tagConnectionCounts = std::vector<int>());

    // 实验室模式：锁定 X/Y 轴为固定间距（1.10m / 1.14m），关闭时恢复自适应
    void setLabMode(bool enabled);

    // UUID 标签显示开关
    void setUuidLabelsEnabled(bool enabled);
    bool isUuidLabelsEnabled() const { return uuidLabelsEnabled_; }
    void setErrorCirclesEnabled(bool enabled);
    bool isErrorCirclesEnabled() const { return errorCirclesEnabled_; }
    void setHammerPoint(const QVector3D &point, const QString &label, bool enabled);

    // 截图保存：将当前 3D 图保存为图片
    bool saveScreenshot(const QString &filePath);

    // 缩放：factor < 1 放大，factor > 1 缩小；sliderValue 为 1~200 对应 0.1x~20.0x
    void setZoomBySlider(int sliderValue);

signals:
    void devicePointClicked(const QString &uuid);

private:
    void clearErrorItems();
    void clearUuidLabelItems();
    void applyAxisZoom(float zoomFactor);
    void onAxisWheelSteps(float steps);
    void applyAxisPan(const QPoint &pixelDelta);
    void onGraphClicked(const QPoint &screenPos);
    void finishGraphClick(const QPoint &screenPos,unsigned int token,int attempts);
    unsigned int pickToken_=0;
    void updateAxisPresentation();

    QSet<QString> candidates_;
    QSet<QString> confirmed_, optimized_;
    bool preserveView_ = false;
    QString selectedUuid_;
    QSet<QString> verifiedUuids_;
    std::vector<QCustom3DLabel *> markItems_;
    bool              labMode_           = false;
    bool              uuidLabelsEnabled_ = true;  // 默认启用 UUID 标签
    bool              errorCirclesEnabled_ = false;
    Q3DScatter       *scatter_          = nullptr;
    QValue3DAxis     *xAxis_            = nullptr;
    QValue3DAxis     *yAxis_            = nullptr;
    QValue3DAxis     *zAxis_            = nullptr;
    QScatter3DSeries *candidateSeries_ = nullptr;
    QScatter3DSeries *confirmedSeries_ = nullptr;
    QScatter3DSeries *optimizedSeries_ = nullptr;
    std::vector<int> optimizedIndices_;
    std::vector<int> stationIndices_, candidateIndices_, confirmedIndices_;
    QScatter3DSeries *stationSeries_    = nullptr;
    QScatter3DSeries *tagSeriesGreen_   = nullptr;
    QScatter3DSeries *tagSeriesYellow_  = nullptr;
    QScatter3DSeries *tagSeriesRed_     = nullptr;
    QScatter3DSeries *tagSeriesDefault_ = nullptr;
    QScatter3DSeries *tagSquareSeries_  = nullptr;
    QScatter3DSeries *errorRingSeries_  = nullptr;
    QScatter3DSeries *hammerSeries_     = nullptr;  // 震源/锤击点实心球，尺寸与从机一致
    Q3DInputHandler  *axisInputHandler_ = nullptr;
    QWidget          *container_        = nullptr;

    std::vector<QCustom3DItem  *> errorItems_;
    std::vector<QCustom3DLabel *> uuidLabelItems_;
    bool hammerPointEnabled_ = false;
    QVector3D hammerPoint_;
    QString hammerLabel_;
    QCustom3DLabel *hammerLabelItem_ = nullptr;
    QCustom3DLabel *hammerStarItem_  = nullptr;  // 只放 ★，精确居中在锤击点上
    float baseSpanX_ = 12.0f;
    float baseSpanY_ =  6.0f;
    float baseSpanZ_ =  8.0f;

    // 缓存最新一帧数据，供点击查询
    std::vector<QVector3D>  cachedStations_;
    std::vector<QVector3D>  cachedTags_;
    std::vector<double>     cachedTagErrors_;
    std::vector<uint32_t>   cachedNodeAddrs_;
    std::vector<int>        cachedTagConnections_;

    // 各从机系列的"系列内索引 → 原始 tags 索引"映射
    std::vector<int>        seriesIndexGreen_;
    std::vector<int>        seriesIndexYellow_;
    std::vector<int>        seriesIndexRed_;
    std::vector<int>        seriesIndexDefault_;
};
