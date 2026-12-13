#pragma once

#include <Eigen/Dense>

// 静态 UWB 传感器网络自定位优化器：
// - 输入：节点间测距矩阵（可为多次测量后的平均值）+ MDS 初始坐标
// - 目标：最小化测距残差 + 拱形桥面曲面残差，将节点固定在物理曲面上
class StaticNetworkOptimizer {
public:
    StaticNetworkOptimizer(double bridgeH, double bridgeA, double bridgeB);

    // 设置噪声标准差（单位：米）：
    // rangeSigma      —— UWB 测距噪声的标准差（如 0.05m）
    // surfaceSigma    —— 曲面方程 Z = H - a X^2 - b Y^2 的先验标准差（越小约束越强）
    void setNoiseSigmas(double rangeSigma, double surfaceSigma);

    // 高斯-牛顿迭代优化：
    // coords        —— N×3 的节点坐标，作为初值传入，收敛后在原矩阵上就地更新
    // distanceMatrix—— N×N 的对称测距矩阵，对角线应为 0
    // maxIterations —— 最大迭代次数
    // tolerance     —— 步长收敛阈值
    void optimize(Eigen::MatrixXd &coords,
                  const Eigen::MatrixXd &distanceMatrix,
                  int maxIterations = 30,
                  double tolerance = 1e-6) const;

private:
    double bridgeH_ = 0.0;
    double bridgeA_ = 0.0;
    double bridgeB_ = 0.0;

    // 权重 = 1 / sigma^2
    double wRange_ = 1.0;    // 测距残差权重
    double wSurface_ = 1.0;  // 曲面约束权重
};
