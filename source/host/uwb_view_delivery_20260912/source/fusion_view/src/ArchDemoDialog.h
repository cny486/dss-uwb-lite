#pragma once

#include <QDialog>
#include <QVector3D>
#include <vector>

class Q3DSurface;
class QSurface3DSeries;
class QValue3DAxis;
class QCustom3DItem;
class QPushButton;
class QTableWidget;
class QWidget;

// 独立弹窗：拱形隧道传感器分布 3D 示意图
// 与主线逻辑完全解耦，仅用于演示展示
//
// 两种构造方式：
//   1) 无参：使用默认半椭圆示意（固定尺寸）
//   2) 带参：传入真实拱桥参数 + 基站/标签坐标，按实际数据渲染
struct ArchDemoParams {
    // 拱桥方程：z = H - A*x^2 - B*y^2
    double H = 3.5;
    double A = 0.08;
    double B = 0.03;
    double wallY = 0.0;
    // 真实坐标（物理坐标系：x, y 为地面，z 为高度）
    std::vector<QVector3D> stations;
    std::vector<QVector3D> tags;
    bool hasRealData = false;

    // 震源（锤击点）：用于显示震源到各传感器的贴面（沿拱面爬行）距离
    QVector3D hammerPoint;
    bool hasHammer = false;
};

class ArchDemoDialog : public QDialog {
    Q_OBJECT

public:
    explicit ArchDemoDialog(QWidget *parent = nullptr);
    explicit ArchDemoDialog(const ArchDemoParams &params, QWidget *parent = nullptr);
    ~ArchDemoDialog() override;

private:
    void init();
    void buildArchSurface();
    void buildEndWall();
    void buildGround();
    void buildSensors();
    // 画震源到各传感器的贴面（沿拱面爬行）距离：连线 + 中点数值标注
    void buildSurfaceDistances();
    void clearSurfaceDistanceItems();

    ArchDemoParams params_;

    Q3DSurface       *surface_      = nullptr;
    QSurface3DSeries *archSeries_   = nullptr;
    QSurface3DSeries *endWallSeries_ = nullptr;
    QSurface3DSeries *groundSeries_ = nullptr;  // 拱下方的地面（z=0 水平面）
    QValue3DAxis     *xAxis_      = nullptr;
    QValue3DAxis     *yAxis_      = nullptr;
    QValue3DAxis     *zAxis_      = nullptr;
    QPushButton      *surfaceDistanceButton_ = nullptr;
    QTableWidget     *surfaceDistanceTable_ = nullptr;

    std::vector<QCustom3DItem *> sensorItems_;
    std::vector<QCustom3DItem *> surfaceDistanceItems_;
};
