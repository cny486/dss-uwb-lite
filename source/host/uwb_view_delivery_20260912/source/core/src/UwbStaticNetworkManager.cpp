#include "UwbStaticNetworkManager.h"

#include <cmath>
#include <stdexcept>

#include "UwbAutoCalibration.h"

namespace {

// Solver states use arch sensor antenna phase centers; displayed coordinates
// are projected back to the physical installation surface after optimization.
constexpr double kArchAntennaInwardOffsetMeters = 0.025;

} // namespace

UwbStaticNetworkManager::UwbStaticNetworkManager(double bridgeH, double bridgeA, double bridgeB)
    : bridgeH_(bridgeH)
    , bridgeA_(bridgeA)
    , bridgeB_(bridgeB) {}

Eigen::MatrixXd UwbStaticNetworkManager::computeRelativeCoordinatesWithGauge(const Eigen::MatrixXd &distanceMatrix) const {
    if (distanceMatrix.rows() != distanceMatrix.cols()) {
        throw std::invalid_argument("distanceMatrix must be square");
    }
    const int n = static_cast<int>(distanceMatrix.rows());
    if (n < 3) {
        throw std::invalid_argument("At least 3 nodes are required for gauge fixing");
    }

    // 1) 先用 MDS 得到二维布局（几何中心为原点，方向任意），补零第三列升为 N×3
    UwbAutoCalibration calibrator;
    Eigen::MatrixXd coords2d = calibrator.calculateBaseCoordinates(distanceMatrix);
    Eigen::MatrixXd coords(n, 3);
    coords.leftCols(2) = coords2d;
    coords.col(2).setZero();

    // 2) 对坐标进行规范化：Node0 -> 原点；Node1 -> X 轴；Node2 -> XY 平面
    //    Z 列此时全为 0，规范化后仍保持在 XY 平面内
    Eigen::Vector3d p0 = coords.row(0).transpose();
    Eigen::Vector3d p1 = coords.row(1).transpose();
    Eigen::Vector3d p2 = coords.row(2).transpose();

    // 平移：以 Node0 为原点，所有点减去 p0
    for (int i = 0; i < n; ++i) {
        coords.row(i) -= p0.transpose();
    }
    p1 -= p0;
    p2 -= p0;

    const double eps = 1e-9;

    // e1：Node1 的方向，归一化后定义为 X 轴
    Eigen::Vector3d e1 = p1;
    const double norm1 = e1.norm();
    if (norm1 < eps) {
        throw std::runtime_error("Degenerate geometry: Node0 and Node1 are too close");
    }
    e1 /= norm1;

    // e2：由 Node2 与 e1 所在平面张成，并在该平面内与 e1 正交，定义为 Y 轴
    Eigen::Vector3d v2 = p2;
    // 去掉在 e1 方向上的分量，只保留与 e1 正交的部分
    v2 -= v2.dot(e1) * e1;
    double norm2 = v2.norm();
    if (norm2 < eps) {
        // 若 Node2 与 Node1 近乎共线，任选一个与 e1 垂直的方向作为 e2
        if (std::abs(e1.x()) < 0.9) {
            v2 = Eigen::Vector3d::UnitX().cross(e1);
        } else {
            v2 = Eigen::Vector3d::UnitY().cross(e1);
        }
        norm2 = v2.norm();
    }
    Eigen::Vector3d e2 = v2 / norm2;

    // e3：右手系 Z 轴，使得 Node2 自动落在 XY 平面内（因为构造在 span(e1,e2)）
    Eigen::Vector3d e3 = e1.cross(e2);

    // 构造旋转矩阵 R，其行向量分别为 e1^T, e2^T, e3^T
    Eigen::Matrix3d R;
    R.row(0) = e1.transpose();
    R.row(1) = e2.transpose();
    R.row(2) = e3.transpose();

    // 应用旋转，将所有点表达到新坐标系下
    for (int i = 0; i < n; ++i) {
        Eigen::Vector3d p = coords.row(i).transpose();
        Eigen::Vector3d q = R * p;
        coords.row(i) = q.transpose();
    }

    // 此时：Node0 在 (0,0,0)，Node1 在 (||p1||,0,0)，Node2 的 Z 分量应接近 0
    return coords;
}

void UwbStaticNetworkManager::optimizeSlavesOnBridge(Eigen::MatrixXd &slaveCoords,
                                                     const std::vector<Eigen::Vector3d> &anchorCoords,
                                                     const Eigen::MatrixXd &distanceMatrix,
                                                     double rangeSigma,
                                                     double surfaceSigma,
                                                     int maxIterations,
                                                     double tolerance,
                                                     SurfaceConstraintMode mode,
                                                     double surfaceBandwidth,
                                                     const std::vector<SurfaceConstraintMode> &slaveModes,
                                                     double wallY,
                                                     double tunnelTiltRad) const {
    const int nAnchors = static_cast<int>(anchorCoords.size());
    const int nSlaves = static_cast<int>(slaveCoords.rows());

    if (slaveCoords.cols() != 3) {
        throw std::invalid_argument("slaveCoords must be M x 3");
    }
    if (nAnchors < 1) {
        throw std::invalid_argument("At least 1 anchor is required");
    }
    if (distanceMatrix.rows() != distanceMatrix.cols()) {
        throw std::invalid_argument("distanceMatrix must be square");
    }
    const int nTotal = static_cast<int>(distanceMatrix.rows());
    if (nTotal != nAnchors + nSlaves) {
        throw std::invalid_argument("distanceMatrix size must match anchors + slaves");
    }
    if (!slaveModes.empty() && static_cast<int>(slaveModes.size()) != nSlaves) {
        throw std::invalid_argument("slaveModes size must match nSlaves when provided");
    }

    // 为每个从机解析最终生效的约束模式（slaveModes 非空时优先使用，否则全部使用全局 mode）
    std::vector<SurfaceConstraintMode> perSlaveMode(nSlaves, mode);
    if (!slaveModes.empty()) {
        perSlaveMode = slaveModes;
    }

    // 统计实际带约束的从机数（Disabled 模式不贡献残差行）
    int constrainedSlaveCount = 0;
    for (int s = 0; s < nSlaves; ++s) {
        if (perSlaveMode[s] != SurfaceConstraintMode::Disabled) {
            ++constrainedSlaveCount;
        }
    }

    const int stateDim = 3 * nSlaves; // 仅优化从机的三维坐标

    // 预计算：有多少条测距残差与从机相关（即至少含一个从机）
    int numPairsWithSlave = 0;
    for (int i = 0; i < nTotal; ++i) {
        for (int j = i + 1; j < nTotal; ++j) {
            const double dij = distanceMatrix(i, j);
            if (dij <= 0.0) {
                continue;
            }
            const bool iIsSlave = (i >= nAnchors);
            const bool jIsSlave = (j >= nAnchors);
            if (iIsSlave || jIsSlave) {
                ++numPairsWithSlave;
            }
        }
    }

    const bool useSurfaceConstraint = (constrainedSlaveCount > 0);
    const int numResiduals = numPairsWithSlave + constrainedSlaveCount;

    // 状态向量：按 [x4,y4,z4,x5,y5,z5,...] 方式展开（假设前 4 为锚点，后 M 为从机）
    // 拱面圆心高度，用于判断初值是否在上半拱
    const double initArchB   = (bridgeB_ > 1e-9) ? bridgeB_ : bridgeA_;
    const double initZCenter = bridgeH_ - initArchB;

    Eigen::VectorXd x(stateDim);
    for (int s = 0; s < nSlaves; ++s) {
        const int idx = 3 * s;
        x(idx + 0) = slaveCoords(s, 0);
        x(idx + 1) = slaveCoords(s, 1);
        // 拱面从机：直接设为拱顶 bridgeH_，保证从上半拱出发。
        // z0 可能来自 MDS(≈0) 或 Multilateration，常低于圆心或恰好等于圆心(zc=0时)，
        // 此时椭圆残差的 z 偏导为零，优化器无法判断方向，必须强制拉到拱顶。
        if (perSlaveMode[s] == SurfaceConstraintMode::Arch) {
            x(idx + 2) = bridgeH_;
        } else {
            x(idx + 2) = std::max(0.0, slaveCoords(s, 2));
        }
    }

    const double wRange = (rangeSigma > 0.0) ? 1.0 / (rangeSigma * rangeSigma) : 1.0;
    const double wSurface = (surfaceSigma > 0.0) ? 1.0 / (surfaceSigma * surfaceSigma) : 1.0;

    // Huber 鲁棒阈值（米）：测距残差超过此值的边按 delta/|r| 降权，抑制 NLOS/反射粗差。
    // 取 ~3×rangeSigma，可按现场调整；<=0 时退化为纯最小二乘。
    const double huberDelta = (rangeSigma > 0.0) ? 3.0 * rangeSigma : 0.15;
    auto robustWeight = [huberDelta](double r) -> double {
        if (huberDelta <= 0.0) return 1.0;
        const double a = std::abs(r);
        return (a <= huberDelta) ? 1.0 : (huberDelta / a);
    };

    Eigen::VectorXd residual(numResiduals);
    Eigen::MatrixXd J(numResiduals, stateDim);

    const double damping = 1e-6;

    auto getNodePosition = [&](int globalIndex, const Eigen::VectorXd &state) -> Eigen::Vector3d {
        if (globalIndex < nAnchors) {
            return anchorCoords[globalIndex];
        }
        const int slaveIdx = globalIndex - nAnchors;
        const int base = 3 * slaveIdx;
        return Eigen::Vector3d(state(base + 0), state(base + 1), state(base + 2));
    };

    for (int iter = 0; iter < maxIterations; ++iter) {
        J.setZero();
        int row = 0;

        // ---------- 1) 与从机相关的测距残差 ----------
        for (int i = 0; i < nTotal; ++i) {
            for (int j = i + 1; j < nTotal; ++j) {
                const double dij = distanceMatrix(i, j);
                if (dij <= 0.0) {
                    continue;
                }
                const bool iIsSlave = (i >= nAnchors);
                const bool jIsSlave = (j >= nAnchors);
                if (!iIsSlave && !jIsSlave) {
                    // 纯锚点之间的测距不会影响从机优化，可忽略其梯度
                    continue;
                }

                Eigen::Vector3d pi = getNodePosition(i, x);
                Eigen::Vector3d pj = getNodePosition(j, x);
                Eigen::Vector3d diff = pi - pj;
                const double dist = diff.norm();

                if (dist < 1e-8) {
                    residual(row) = 0.0;
                } else {
                    const double r = dist - dij;
                    // Huber 鲁棒：对大残差边降权，权重并入 wSqrt
                    const double wSqrt = std::sqrt(wRange * robustWeight(r));
                    residual(row) = wSqrt * r;

                    const Eigen::Vector3d grad = diff / dist; // 对 pi 的偏导

                    if (iIsSlave) {
                        const int slaveIdx = i - nAnchors;
                        const int base = 3 * slaveIdx;
                        J(row, base + 0) = wSqrt * grad.x();
                        J(row, base + 1) = wSqrt * grad.y();
                        J(row, base + 2) = wSqrt * grad.z();
                    }
                    if (jIsSlave) {
                        const int slaveIdx = j - nAnchors;
                        const int base = 3 * slaveIdx;
                        J(row, base + 0) = -wSqrt * grad.x();
                        J(row, base + 1) = -wSqrt * grad.y();
                        J(row, base + 2) = -wSqrt * grad.z();
                    }
                }
                ++row;
            }
        }

        // ---------- 2) 从机的表面约束残差（每个从机独立选择约束类型） ----------
        // 圆弧模式(bridgeB_≈0或==bridgeA_): 径向残差 r = sqrt(x²+(z-zc)²) - RPhase
        // 椭圆模式(bridgeB_>0且≠bridgeA_): 椭圆归一化残差 r = sqrt((x/a)²+((z-zc)/b)²) - 1
        //   其中 a = bridgeA_（半宽），b = bridgeB_（半高），天线偏移 L 折算为 a/b 缩放后的等效半径收缩
        // 平面方程：z = H + y·tan(θ)
        // 墙面方程：y = wallY
        if (useSurfaceConstraint) {
            const double archA   = bridgeA_;
            const double archB   = (bridgeB_ > 1e-9) ? bridgeB_ : archA;
            const bool   isEllipse = std::abs(archB - archA) > 1e-6;
            const double archAPhase = archA - kArchAntennaInwardOffsetMeters;
            const double archBPhase = archB - kArchAntennaInwardOffsetMeters;
            const double zCenter = bridgeH_ - archB;
            const double tanTilt = std::tan(tunnelTiltRad);
            for (int s = 0; s < nSlaves; ++s) {
                const SurfaceConstraintMode m_s = perSlaveMode[s];
                if (m_s == SurfaceConstraintMode::Disabled) {
                    continue;
                }

                const int base = 3 * s;
                const double x_s = x(base + 0);
                const double y_s = x(base + 1);
                const double z_s = x(base + 2);

                const double wSqrt = std::sqrt(wSurface);

                double rRaw = 0.0;
                double dRdX = 0.0;
                double dRdY = 0.0;
                double dRdZ = 0.0;

                if (m_s == SurfaceConstraintMode::Arch) {
                    const double zc = zCenter + y_s * tanTilt;
                    const double dz = z_s - zc;
                    if (isEllipse) {
                        const double u  = x_s / archAPhase;
                        const double v  = dz  / archBPhase;
                        const double q  = std::sqrt(u*u + v*v);
                        const double qSafe = (q > 1e-9) ? q : 1e-9;
                        rRaw = qSafe - 1.0;
                        dRdX = (x_s / (archAPhase * archAPhase)) / qSafe;
                        dRdZ = (dz   / (archBPhase * archBPhase)) / qSafe;
                        dRdY = -(dz  / (archBPhase * archBPhase)) / qSafe * tanTilt;
                    } else {
                        const double rho = std::sqrt(x_s * x_s + dz * dz);
                        const double rhoSafe = (rho > 1e-9) ? rho : 1e-9;
                        rRaw = rhoSafe - archAPhase;
                        dRdX = x_s / rhoSafe;
                        dRdZ = dz  / rhoSafe;
                        dRdY = (-dz / rhoSafe) * tanTilt;
                    }
                } else if (m_s == SurfaceConstraintMode::Plane) {
                    const double modelZ = bridgeH_ + y_s * tanTilt;
                    rRaw = z_s - modelZ;
                    dRdY = -tanTilt;
                    dRdZ = 1.0;
                } else if (m_s == SurfaceConstraintMode::Wall) {
                    rRaw = y_s - wallY;
                    dRdY = 1.0;
                }

                // 带宽死区：|rRaw| <= surfaceBandwidth 时残差为 0
                if (std::abs(rRaw) <= surfaceBandwidth) {
                    residual(row) = 0.0;
                    J(row, base + 0) = 0.0;
                    J(row, base + 1) = 0.0;
                    J(row, base + 2) = 0.0;
                } else {
                    const double sign = (rRaw > 0.0) ? 1.0 : -1.0;
                    residual(row) = wSqrt * (rRaw - sign * surfaceBandwidth);
                    J(row, base + 0) = wSqrt * dRdX;
                    J(row, base + 1) = wSqrt * dRdY;
                    J(row, base + 2) = wSqrt * dRdZ;
                }

                ++row;
            }
        }

        Eigen::MatrixXd JTJ = J.transpose() * J;
        JTJ.diagonal().array() += damping;
        Eigen::VectorXd g = J.transpose() * residual;

        Eigen::VectorXd delta = -JTJ.ldlt().solve(g);

        const double stepNorm = delta.norm();
        const double xNorm = x.norm() + 1e-12;
        if (stepNorm / xNorm < tolerance) {
            break;
        }

        // 回退线搜索：若全步长不降低代价则折半，最多 8 次
        const double costBefore = 0.5 * residual.squaredNorm();
        double alpha = 1.0;
        for (int ls = 0; ls < 8; ++ls) {
            Eigen::VectorXd xNew = x + alpha * delta;
            // 与正式更新一致：评估代价前先把从机 Z 投影到地面以上
            for (int s = 0; s < nSlaves; ++s) {
                if (xNew(3 * s + 2) < 0.0) xNew(3 * s + 2) = 0.0;
            }
            Eigen::VectorXd resNew(numResiduals);
            int rowNew = 0;
            for (int i = 0; i < nTotal; ++i) {
                for (int j = i + 1; j < nTotal; ++j) {
                    const double dij = distanceMatrix(i, j);
                    if (dij <= 0.0) continue;
                    const bool iIs = (i >= nAnchors), jIs = (j >= nAnchors);
                    if (!iIs && !jIs) continue;
                    Eigen::Vector3d pi = (iIs)
                        ? Eigen::Vector3d(xNew(3*(i-nAnchors)), xNew(3*(i-nAnchors)+1), xNew(3*(i-nAnchors)+2))
                        : anchorCoords[i];
                    Eigen::Vector3d pj = (jIs)
                        ? Eigen::Vector3d(xNew(3*(j-nAnchors)), xNew(3*(j-nAnchors)+1), xNew(3*(j-nAnchors)+2))
                        : anchorCoords[j];
                    const double dist = (pi - pj).norm();
                    const double rr = (dist < 1e-8 ? 0.0 : dist - dij);
                    resNew(rowNew++) = std::sqrt(wRange * robustWeight(rr)) * rr;
                }
            }
            if (useSurfaceConstraint) {
                const double archA    = bridgeA_;
                const double archB    = (bridgeB_ > 1e-9) ? bridgeB_ : archA;
                const bool   isEllipse = std::abs(archB - archA) > 1e-6;
                const double archAPhase = archA - kArchAntennaInwardOffsetMeters;
                const double archBPhase = archB - kArchAntennaInwardOffsetMeters;
                const double zCenter  = bridgeH_ - archB;
                const double tanTilt  = std::tan(tunnelTiltRad);
                for (int s = 0; s < nSlaves; ++s) {
                    const SurfaceConstraintMode m_s = perSlaveMode[s];
                    if (m_s == SurfaceConstraintMode::Disabled) {
                        continue;
                    }
                    const int base = 3 * s;
                    const double xs = xNew(base);
                    const double ys = xNew(base + 1);
                    const double zs = xNew(base + 2);

                    double rRaw = 0.0;
                    if (m_s == SurfaceConstraintMode::Arch) {
                        const double zc = zCenter + ys * tanTilt;
                        const double dz = zs - zc;
                        if (isEllipse) {
                            const double u = xs / archAPhase;
                            const double v = dz / archBPhase;
                            const double q = std::sqrt(u*u + v*v);
                            rRaw = ((q > 1e-9) ? q : 1e-9) - 1.0;
                        } else {
                            const double rho = std::sqrt(xs * xs + dz * dz);
                            rRaw = ((rho > 1e-9) ? rho : 1e-9) - archAPhase;
                        }
                    } else if (m_s == SurfaceConstraintMode::Plane) {
                        rRaw = zs - (bridgeH_ + ys * tanTilt);
                    } else if (m_s == SurfaceConstraintMode::Wall) {
                        rRaw = ys - wallY;
                    }

                    if (std::abs(rRaw) <= surfaceBandwidth) {
                        resNew(rowNew++) = 0.0;
                    } else {
                        const double sign = (rRaw > 0.0) ? 1.0 : -1.0;
                        resNew(rowNew++) = std::sqrt(wSurface) * (rRaw - sign * surfaceBandwidth);
                    }
                }
            }
            if (0.5 * resNew.squaredNorm() < costBefore) break;
            alpha *= 0.5;
        }

        x += alpha * delta;

        // 物理硬约束（默认前提，不对外暴露）：节点不可能位于地面以下。
        // 每步更新后将从机 Z 投影到 [0, +∞)，配合径向拱残差排除“地下镜像解”。
        for (int s = 0; s < nSlaves; ++s) {
            if (x(3 * s + 2) < 0.0) {
                x(3 * s + 2) = 0.0;
            }
        }
    }

    // 将最终状态向量写回从机坐标矩阵
    // 拱面从机额外做「曲面投影」消除天线相位中心偏移 L：
    //   圆弧：沿径向缩放到 R
    //   椭圆：沿椭圆法线方向牛顿迭代投影到标称椭圆上
    const double archA_proj   = bridgeA_;
    const double archB_proj   = (bridgeB_ > 1e-9) ? bridgeB_ : archA_proj;
    const bool   isEllipse_proj = std::abs(archB_proj - archA_proj) > 1e-6;
    const double zCenter_proj = bridgeH_ - archB_proj;
    const double tanTilt_proj = std::tan(tunnelTiltRad);
    for (int s = 0; s < nSlaves; ++s) {
        const int base = 3 * s;
        double xs = x(base + 0);
        double ys = x(base + 1);
        double zs = x(base + 2);

        if (perSlaveMode[s] == SurfaceConstraintMode::Arch) {
            const double zc = zCenter_proj + ys * tanTilt_proj;
            const double dz = zs - zc;

            if (!isEllipse_proj && archA_proj > 1e-9) {
                const double rho = std::sqrt(xs * xs + dz * dz);
                if (rho > 1e-6) {
                    const double scale = archA_proj / rho;
                    xs = xs * scale;
                    zs = zc + dz * scale;
                }
            } else if (isEllipse_proj && archA_proj > 1e-9 && archB_proj > 1e-9) {
                double theta = std::atan2(dz / archB_proj, xs / archA_proj);
                for (int it = 0; it < 10; ++it) {
                    const double cx = archA_proj * std::cos(theta);
                    const double cz = archB_proj * std::sin(theta);
                    const double tx = -archA_proj * std::sin(theta);
                    const double tz =  archB_proj * std::cos(theta);
                    const double tlen = std::sqrt(tx*tx + tz*tz);
                    if (tlen < 1e-12) break;
                    const double tang = ((xs - cx) * tx + (dz - cz) * tz) / (tlen * tlen);
                    theta += tang;
                }
                xs = archA_proj * std::cos(theta);
                zs = zc + archB_proj * std::sin(theta);
            }

            if (zs < 0.0) zs = 0.0;
        }

        slaveCoords(s, 0) = xs;
        slaveCoords(s, 1) = ys;
        slaveCoords(s, 2) = zs;
    }
}
