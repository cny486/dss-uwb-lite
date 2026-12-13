#include "UwbAutoCalibration.h"

#include <stdexcept>

// 使用多维标度法 (MDS) 将测距矩阵转换为相对 3D 坐标
Eigen::MatrixXd UwbAutoCalibration::calculateBaseCoordinates(const Eigen::MatrixXd &distanceMatrix) const {
    if (distanceMatrix.rows() != distanceMatrix.cols()) {
        throw std::invalid_argument("distanceMatrix must be square");
    }

    const int n = static_cast<int>(distanceMatrix.rows());
    if (n < 3) {
        throw std::invalid_argument("At least 3 base stations are required for 3D reconstruction");
    }

    // Step 1: 距离平方矩阵（保留原始几何量级）
    Eigen::MatrixXd squaredDistances = distanceMatrix.array().square().matrix();

    // Step 2: 构建中心化矩阵 J = I - 1/n * 11^T，完成空间去中心化
    Eigen::MatrixXd identity = Eigen::MatrixXd::Identity(n, n);
    Eigen::MatrixXd ones = Eigen::MatrixXd::Constant(n, n, 1.0 / static_cast<double>(n));
    Eigen::MatrixXd centering = identity - ones;

    // Step 3: 内积矩阵 B = -0.5 * J * D^2 * J，将距离信息转换为几何结构
    Eigen::MatrixXd gram = -0.5 * centering * squaredDistances * centering;

    // Step 4: 特征值分解，提取主要空间方向（处理噪声时仅保留最大特征）
    Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> eigensolver(gram);
    if (eigensolver.info() != Eigen::Success) {
        throw std::runtime_error("Eigen decomposition failed for MDS");
    }

    const Eigen::VectorXd eigenvalues = eigensolver.eigenvalues();   // 升序
    const Eigen::MatrixXd eigenvectors = eigensolver.eigenvectors();

    // Step 5: 选取最大的 2 个特征值，生成二维平面坐标（基站共面时避免 Z 轴自由度飞天）
    const int outputDim = std::min(2, n);
    Eigen::MatrixXd coordinates = Eigen::MatrixXd::Zero(n, 2);

    for (int k = 0; k < outputDim; ++k) {
        const int idx = n - 1 - k;  // 最大特征值对应的列
        double lambda = eigenvalues(idx);
        if (lambda < 0.0) {
            lambda = 0.0; // 噪声导致的负特征值直接截断
        }
        const double scale = std::sqrt(lambda);
        // 对应列的特征向量刻画了方向，乘以 sqrt(特征值) 得到真实长度
        coordinates.col(k) = eigenvectors.col(idx) * scale;
    }

    // 注：此结果为二维”相对坐标系”——原点位于几何中心，方向依据特征向量决定
    // 调用方负责补零第三列后再做 Procrustes 对齐；Z 坐标由拱桥约束优化填入。

    return coordinates;
}

// 预留的 Procrustes 对齐：根据锚点估算旋转+平移（桥面约束可在此施加）
Eigen::Affine3d UwbAutoCalibration::solveProcrustesAlignment(
    const Eigen::MatrixXd &relativeCoords,
    const std::vector<AlignmentAnchor> &anchors) const {
    const int n = static_cast<int>(relativeCoords.rows());
    if (n <= 0 || relativeCoords.cols() != 3) {
        throw std::invalid_argument("relativeCoords must be N x 3");
    }

    const int m = static_cast<int>(anchors.size());
    if (m < 3) {
        // 少于 3 个锚点时无法稳定估计 3D 刚体变换，直接返回单位变换
        return Eigen::Affine3d::Identity();
    }

    Eigen::MatrixXd src(3, m); // 相对坐标系中的点集
    Eigen::MatrixXd dst(3, m); // 真实世界坐标系中的对应点集

    int used = 0;
    for (const auto &anchor : anchors) {
        if (anchor.index < 0 || anchor.index >= n) {
            continue;
        }
        src.col(used) = relativeCoords.row(anchor.index).transpose();
        dst.col(used) = anchor.worldPosition;
        ++used;
        if (used == m) {
            break;
        }
    }

    if (used < 3) {
        return Eigen::Affine3d::Identity();
    }

    src.conservativeResize(3, used);
    dst.conservativeResize(3, used);

    // 使用 Eigen::umeyama 估计刚体变换（不允许尺度缩放）
    Eigen::Matrix4d T = Eigen::umeyama(src, dst, false);
    Eigen::Affine3d transform(T);
    return transform;
}
