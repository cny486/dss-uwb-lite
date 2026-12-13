#pragma once

#include <Eigen/Dense>
#include <Eigen/Geometry>
#include <vector>

// UWB 基站自校准：基于 MDS 的三维相对坐标求解
class UwbAutoCalibration {
public:
    struct AlignmentAnchor {
        int index = -1;                 // 相对坐标系中的基站索引
        Eigen::Vector3d worldPosition;  // 已知的世界坐标，用于桥面约束对齐
    };

    UwbAutoCalibration() = default;

    // 核心：根据 NxN 的测距矩阵估算 Nx3 的相对坐标
    Eigen::MatrixXd calculateBaseCoordinates(const Eigen::MatrixXd &distanceMatrix) const;

    // 预留接口：利用若干锚点（已知真实 Z 或完整坐标），执行 Procrustes 对齐
    // 在桥面场景下，可将若干基站的 Z 设为桥面函数 f(X,Y)，并通过该接口对齐到真实世界
    Eigen::Affine3d solveProcrustesAlignment(const Eigen::MatrixXd &relativeCoords,
                                             const std::vector<AlignmentAnchor> &anchors) const;
};
