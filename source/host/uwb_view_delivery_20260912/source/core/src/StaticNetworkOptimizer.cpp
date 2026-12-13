#include "StaticNetworkOptimizer.h"

#include <stdexcept>

StaticNetworkOptimizer::StaticNetworkOptimizer(double bridgeH, double bridgeA, double bridgeB)
    : bridgeH_(bridgeH)
    , bridgeA_(bridgeA)
    , bridgeB_(bridgeB) {}

void StaticNetworkOptimizer::setNoiseSigmas(double rangeSigma, double surfaceSigma) {
    // 噪声越小，权重越大
    wRange_ = (rangeSigma > 0.0) ? 1.0 / (rangeSigma * rangeSigma) : 1.0;
    wSurface_ = (surfaceSigma > 0.0) ? 1.0 / (surfaceSigma * surfaceSigma) : 1.0;
}

void StaticNetworkOptimizer::optimize(Eigen::MatrixXd &coords,
                                      const Eigen::MatrixXd &distanceMatrix,
                                      int maxIterations,
                                      double tolerance) const {
    const int n = static_cast<int>(coords.rows());
    if (coords.cols() != 3) {
        throw std::invalid_argument("coords must be N x 3");
    }
    if (distanceMatrix.rows() != distanceMatrix.cols() || distanceMatrix.rows() != n) {
        throw std::invalid_argument("distanceMatrix must be square and compatible with coords");
    }

    const int stateDim = 3 * n;                    // 状态向量维度 [x1,y1,z1,...,xN,yN,zN]
    const int numPairs = n * (n - 1) / 2;          // 有效测距对数量
    const int numResiduals = numPairs + n;         // 距离残差 + 每个节点一条曲面残差

    // 显式构造状态向量 x = [x1,y1,z1,...,xN,yN,zN]^T，避免与 MatrixXd 的存储顺序混淆
    Eigen::VectorXd x(stateDim);
    for (int i = 0; i < n; ++i) {
        const int idx = 3 * i;
        x(idx + 0) = coords(i, 0);
        x(idx + 1) = coords(i, 1);
        x(idx + 2) = coords(i, 2);
    }

    Eigen::VectorXd residual(numResiduals);
    Eigen::MatrixXd J(numResiduals, stateDim);

    const double damping = 1e-6;                   // 轻微阻尼，防止 JTJ 奇异

    for (int iter = 0; iter < maxIterations; ++iter) {
        J.setZero();

        int row = 0;
        // ---------- 1) UWB 距离残差及其雅可比 ----------
        for (int i = 0; i < n; ++i) {
            for (int j = i + 1; j < n; ++j) {
                const double dij = distanceMatrix(i, j);
                if (dij <= 0.0) {
                    // 忽略无效测距
                    continue;
                }
                // 取出当前估计的节点坐标（从状态向量中解包）
                const int idx_i = 3 * i;
                const int idx_j = 3 * j;
                Eigen::Vector3d pi(x(idx_i + 0), x(idx_i + 1), x(idx_i + 2));
                Eigen::Vector3d pj(x(idx_j + 0), x(idx_j + 1), x(idx_j + 2));
                Eigen::Vector3d diff = pi - pj;
                const double dist = diff.norm();
                if (dist < 1e-8) {
                    // 若初值太差，避免除零；此时雅可比置零，仅靠其他约束拉回
                    residual(row) = 0.0;
                } else {
                    const double r = dist - dij;                  // 残差：估计距离 - 测量距离
                    const double wSqrt = std::sqrt(wRange_);      // 权重平方根
                    residual(row) = wSqrt * r;

                    const Eigen::Vector3d grad = diff / dist;     // 对 pi 的偏导

                    // 对节点 i: ∂r/∂pi = (pi - pj)/||pi-pj||
                    J(row, idx_i + 0) = wSqrt * grad.x();
                    J(row, idx_i + 1) = wSqrt * grad.y();
                    J(row, idx_i + 2) = wSqrt * grad.z();

                    // 对节点 j: ∂r/∂pj = -∂r/∂pi
                    J(row, idx_j + 0) = -wSqrt * grad.x();
                    J(row, idx_j + 1) = -wSqrt * grad.y();
                    J(row, idx_j + 2) = -wSqrt * grad.z();
                }
                ++row;
            }
        }

        // ---------- 2) 拱形桥面约束残差及其雅可比 ----------
        // 改用径向残差：r = sqrt(x² + (z-zc)²) - R，全域有界，|x|>=R 时不奇异。
        // ∂r/∂x = x/ρ,  ∂r/∂y = 0,  ∂r/∂z = (z-zc)/ρ
        const double R = bridgeA_;
        const double zCenter = bridgeH_ - R;
        for (int i = 0; i < n; ++i) {
            const int idx = 3 * i;
            const double x_i = x(idx + 0);
            const double z_i = x(idx + 2);

            const double dz  = z_i - zCenter;
            const double rho = std::sqrt(x_i * x_i + dz * dz);
            const double rhoSafe = (rho > 1e-9) ? rho : 1e-9;
            const double wSqrt = std::sqrt(wSurface_);
            residual(row) = wSqrt * (rhoSafe - R);

            J(row, idx + 0) = wSqrt * (x_i / rhoSafe);
            J(row, idx + 1) = 0.0;
            J(row, idx + 2) = wSqrt * (dz   / rhoSafe);

            ++row;
        }

        // ---------- 3) 高斯-牛顿步：解 (J^T J + λI) Δx = - J^T r ----------
        const double costBefore = 0.5 * residual.squaredNorm();

        Eigen::MatrixXd JTJ = J.transpose() * J;
        JTJ.diagonal().array() += damping; // 轻微对角线阻尼
        Eigen::VectorXd g = J.transpose() * residual;

        Eigen::VectorXd delta = -JTJ.ldlt().solve(g);

        const double stepNorm = delta.norm();
        const double xNorm = x.norm() + 1e-12;
        if (stepNorm / xNorm < tolerance) {
            // 步长足够小，认为收敛
            break;
        }

        // 回退线搜索：若全步长不降低代价则折半，最多 8 次
        double alpha = 1.0;
        for (int ls = 0; ls < 8; ++ls) {
            const Eigen::VectorXd xNew = x + alpha * delta;
            // 重新计算残差以评估代价
            Eigen::VectorXd resNew(numResiduals);
            int rowNew = 0;
            for (int i = 0; i < n; ++i) {
                for (int j = i + 1; j < n; ++j) {
                    const double dij = distanceMatrix(i, j);
                    if (dij <= 0.0) continue;
                    const int ii = 3 * i, jj = 3 * j;
                    Eigen::Vector3d pi(xNew(ii), xNew(ii+1), xNew(ii+2));
                    Eigen::Vector3d pj(xNew(jj), xNew(jj+1), xNew(jj+2));
                    const double dist = (pi - pj).norm();
                    resNew(rowNew++) = std::sqrt(wRange_) * (dist < 1e-8 ? 0.0 : dist - dij);
                }
            }
            for (int i = 0; i < n; ++i) {
                const int idx = 3 * i;
                const double xs = xNew(idx);
                const double dz = xNew(idx + 2) - zCenter;
                const double rho = std::sqrt(xs * xs + dz * dz);
                resNew(rowNew++) = std::sqrt(wSurface_) * (((rho > 1e-9) ? rho : 1e-9) - R);
            }
            if (0.5 * resNew.squaredNorm() < costBefore) {
                break;
            }
            alpha *= 0.5;
        }

        // 更新所有节点状态
        x += alpha * delta;

        (void)costBefore;
    }

    // 将最终状态写回坐标矩阵
    for (int i = 0; i < n; ++i) {
        const int idx = 3 * i;
        coords(i, 0) = x(idx + 0);
        coords(i, 1) = x(idx + 1);
        coords(i, 2) = x(idx + 2);
    }
}
