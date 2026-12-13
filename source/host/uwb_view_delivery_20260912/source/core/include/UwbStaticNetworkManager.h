#pragma once

#include <Eigen/Dense>
#include <vector>

// UWB 静态自组网管理器
// 1) 基于距离矩阵的相对定位（MDS + 坐标系规范化）
// 2) 基于已知 4 个基站的从机联合优化（桥面约束的非线性最小二乘）
class UwbStaticNetworkManager {
public:
    enum class SurfaceConstraintMode {
        Disabled,
        Plane,
        Arch,
        Wall   // 隧道尽头的垂直墙面：Y = wallY
    };

    UwbStaticNetworkManager(double bridgeH, double bridgeA, double bridgeB);

    // 模块 1：基于 NxN 距离矩阵的相对定位 + 坐标系对齐
    // 输入：对称的 NxN 距离矩阵，Diagonal = 0
    // 输出：N×3 的相对坐标，满足：
    //   - Node 0 在原点 (0,0,0)
    //   - Node 1 落在 X 轴上 (y=z=0, x>0)
    //   - Node 2 落在 XY 平面上 (z=0)
    Eigen::MatrixXd computeRelativeCoordinatesWithGauge(const Eigen::MatrixXd &distanceMatrix) const;

    // 模块 2：在已知基站坐标下，对从机进行表面约束的非线性最小二乘优化
    // 假设：
    //   - distanceMatrix 尺寸为 (nA+nS)x(nA+nS)，前 nA 个索引对应锚点基站，后 nS 个为从机
    //   - anchorCoords 大小为 nA，对应基站的世界坐标（固定不优化）
    //   - slaveCoords 为 nS×3，从机的初始坐标（世界坐标系下），在函数内就地被优化更新
    //   - rangeSigma   为测距噪声标准差（例如 0.05 / sqrt(N_samples)）
    //   - surfaceSigma 为表面方程先验的标准差（越小，从机越贴合曲面）
    //   - mode 是全局默认约束模式（当 slaveModes 为空时所有从机使用此模式）
    //   - slaveModes 为可选的逐从机约束模式向量；非空时长度必须等于 nS，每个元素覆盖该从机的约束类型
    //   - wallY 仅在 Wall 模式下使用，表示墙面在 Y 轴上的位置
    //   - tunnelTiltRad 隧道沿 Y 方向的上坡倾角（弧度），拱面/平面方程会附加 +Y·tan(θ)
    void optimizeSlavesOnBridge(Eigen::MatrixXd &slaveCoords,
                                const std::vector<Eigen::Vector3d> &anchorCoords,
                                const Eigen::MatrixXd &distanceMatrix,
                                double rangeSigma,
                                double surfaceSigma,
                                int maxIterations = 30,
                                double tolerance = 1e-6,
                                SurfaceConstraintMode mode = SurfaceConstraintMode::Arch,
                                double surfaceBandwidth = 0.0,
                                const std::vector<SurfaceConstraintMode> &slaveModes = {},
                                double wallY = 0.0,
                                double tunnelTiltRad = 0.0) const;

private:
    double bridgeH_ = 0.0;
    double bridgeA_ = 0.0;
    double bridgeB_ = 0.0;
};
