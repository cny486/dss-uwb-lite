#pragma once

#include <QVector3D>
#include <algorithm>
#include <cmath>
#include <limits>

// ── 贴面（沿曲面爬行）距离计算 ────────────────────────────────────
//
// 坐标约定（与 uwb_solver.py / SimulationResult 一致）：
//   x  横向（拱跨方向）
//   y  沿隧道长度方向
//   z  高度
//
// 拱面：X-Z 平面内一段圆弧沿 Y 拉伸得到的圆柱面。
//   圆心 (0, zc)，半径 R，zc = H - R。
//   拱面上一点参数化：x = R·sinφ, z = zc + R·cosφ（φ=0 在拱顶）。
//   圆柱面可展开为平面，弧长坐标 s = R·φ，展开后贴面距离 =
//     sqrt( (R·Δφ)² + (Δy)² )
//
// 墙面：Y = wallY 的竖直平面（隧道尽头），点在其上自由取 (x, z)。
//
// 天线径向偏移的自动消除：
//   硬件天线相位中心沿拱面法线（径向）方向偏离真实贴面点一个固定量 L。
//   对圆柱面，沿径向移动只改变到圆心的半径，不改变角度 φ：
//     φ = atan2((R±L)·sinφ, (R±L)·cosφ) = φ  ← R±L 约掉
//   因此只要用 atan2 求角度、再乘标称半径 R 得弧长，L 天然被吸收，
//   无需知道 L 的大小或天线朝内/朝外。y 分量也不受影响（径向法线在 X-Z 平面内）。
//   墙面节点天线垂直墙面（沿 Y），不影响贴面坐标 (x, z)，同样自动消除。

namespace surfdist {

enum class Face {
    Arch,   // 拱面
    Wall,   // 墙面（Y = wallY 平面）
};

// 拱面几何参数
struct ArchGeom {
    double R = 0.0;      // 圆弧半径（= ConstraintConfig.surfaceA）
    double H = 0.0;      // 拱顶高度（= ConstraintConfig.surfaceH）
    double wallY = 0.0;  // 墙面在 Y 轴上的位置

    double zc() const { return H - R; }  // 圆心高度
};

// 拱面上一点的角度 φ（弧度）。φ=0 在拱顶，左右两侧异号。
// 径向天线偏移在此步自动消除。
inline double archPhi(const QVector3D &p, const ArchGeom &g) {
    return std::atan2(static_cast<double>(p.x()),
                      static_cast<double>(p.z()) - g.zc());
}

// 两个拱面点沿拱面爬行的最短距离（圆柱面展开）。
inline double archToArch(const QVector3D &a, const QVector3D &b, const ArchGeom &g) {
    const double dPhi = archPhi(a, g) - archPhi(b, g);
    const double ds   = g.R * dPhi;                                  // 沿圆弧横向展开
    const double dy   = static_cast<double>(a.y()) - static_cast<double>(b.y());
    return std::hypot(ds, dy);
}

inline QVector3D archBoundaryPoint(double phi, const ArchGeom &g) {
    return QVector3D(static_cast<float>(g.R * std::sin(phi)),
                     static_cast<float>(g.wallY),
                     static_cast<float>(g.zc() + g.R * std::cos(phi)));
}

inline double wallToWall(const QVector3D &a, const QVector3D &b) {
    return std::hypot(static_cast<double>(a.x()) - static_cast<double>(b.x()),
                      static_cast<double>(a.z()) - static_cast<double>(b.z()));
}

inline double wallToArchDistanceAt(const QVector3D &wallPoint,
                                   const QVector3D &archPoint,
                                   double seamPhi, const ArchGeom &g) {
    const QVector3D seam = archBoundaryPoint(seamPhi, g);
    const double wallLeg = wallToWall(wallPoint, seam);
    const double archLeg = std::hypot(g.R * (seamPhi - archPhi(archPoint, g)),
                                      static_cast<double>(archPoint.y()) - g.wallY);
    return wallLeg + archLeg;
}

// 墙面与拱面的交线是一条半圆。搜索交线上的最短转折点，供距离与路径绘制共用。
inline double wallArchSeamPhi(const QVector3D &wallPoint,
                              const QVector3D &archPoint, const ArchGeom &g) {
    if (!(g.R > 0.0)) return std::numeric_limits<double>::quiet_NaN();
    constexpr double kHalfPi = 1.57079632679489661923;
    constexpr int kSamples = 96;
    const double step = (2.0 * kHalfPi) / static_cast<double>(kSamples);
    int bestIndex = 0;
    double bestValue = std::numeric_limits<double>::infinity();
    for (int i = 0; i <= kSamples; ++i) {
        const double phi = -kHalfPi + step * static_cast<double>(i);
        const double value = wallToArchDistanceAt(wallPoint, archPoint, phi, g);
        if (value < bestValue) {
            bestValue = value;
            bestIndex = i;
        }
    }

    double lo = std::max(-kHalfPi, -kHalfPi + step * static_cast<double>(bestIndex - 1));
    double hi = std::min(kHalfPi, -kHalfPi + step * static_cast<double>(bestIndex + 1));
    for (int i = 0; i < 48; ++i) {
        const double left = lo + (hi - lo) / 3.0;
        const double right = hi - (hi - lo) / 3.0;
        if (wallToArchDistanceAt(wallPoint, archPoint, left, g)
            <= wallToArchDistanceAt(wallPoint, archPoint, right, g)) {
            hi = right;
        } else {
            lo = left;
        }
    }
    return (lo + hi) * 0.5;
}

inline double wallToArch(const QVector3D &wallPoint, const QVector3D &archPoint,
                         const ArchGeom &g) {
    const double seamPhi = wallArchSeamPhi(wallPoint, archPoint, g);
    return std::isnan(seamPhi)
        ? std::numeric_limits<double>::quiet_NaN()
        : wallToArchDistanceAt(wallPoint, archPoint, seamPhi, g);
}

// 贴面距离总入口：按两点面归属分派。
// 支持拱-拱、墙-墙和拱-墙。
// 无法计算时返回 NaN，调用方据此跳过标注。
inline double surfaceDistance(const QVector3D &src, const QVector3D &sensor,
                              Face fSrc, Face fSensor, const ArchGeom &g) {
    if (fSrc == Face::Arch && fSensor == Face::Arch) {
        return archToArch(src, sensor, g);
    }
    if (fSrc == Face::Wall && fSensor == Face::Wall) {
        return wallToWall(src, sensor);
    }
    if (fSrc == Face::Wall && fSensor == Face::Arch) {
        return wallToArch(src, sensor, g);
    }
    if (fSrc == Face::Arch && fSensor == Face::Wall) {
        return wallToArch(sensor, src, g);
    }
    return std::numeric_limits<double>::quiet_NaN();
}

}  // namespace surfdist
