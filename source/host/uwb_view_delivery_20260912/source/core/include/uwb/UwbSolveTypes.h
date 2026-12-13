#pragma once

// UwbSolveTypes.h —— uwb_solver_core 对外的 POD 输出/配置类型（纯标准 C++，无 Eigen）。
//
// 设计约束（见交接文档 §10）：
//  - 对"宿主软件"最终暴露的边界是 view 层的 UwbView.h，那里只用标准 C++ 类型，不含 Eigen。
//  - 本文件因此保持零 Eigen 依赖，可被 UwbView.h 安全 include。
//  - 含 Eigen 的解算输入 SolveInput 已拆到 UwbSolveInput.h（core 内部/云端用，view 不 include）。
//  - 坐标一律用轻量的 Vec3（不使用 QVector3D / Eigen::Vector3d 对外），
//    与协议约定文档 §7 的 x/y/z(double, 单位米) 一一对应。

#include <cstdint>
#include <string>
#include <vector>

namespace uwb {

// 轻量三维坐标（米）。对外一律用它，避免把 Eigen/Qt 类型泄漏到接口。
struct Vec3 {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;

    Vec3() = default;
    Vec3(double x_, double y_, double z_) : x(x_), y(y_), z(z_) {}
};

// 表面约束模式。数值与 UwbStaticNetworkManager::SurfaceConstraintMode 对齐，
// 避免对外暴露内部枚举；runSolve 内部做一次显式映射。
enum class SurfaceMode {
    Disabled = 0,
    Plane    = 1,
    Arch     = 2,
    Wall     = 3
};

// 约束配置，对应原软件 MainWindow::ConstraintConfig（去 Qt 版）。
// 字段语义见 UwbStaticNetworkManager::optimizeSlavesOnBridge 的形参注释。
struct ConstraintConfig {
    SurfaceMode mode = SurfaceMode::Arch;

    double surfaceH = 0.0;          // 拱顶/平面基准高度 H
    double surfaceA = 0.0;          // 拱面圆弧半径 R（Arch 模式），原 bridgeA
    double surfaceB = 0.0;          // 预留（原 bridgeB，径向拱残差已不直接使用）
    double surfaceSigma = 0.003;    // 表面方程先验标准差（越小越贴合曲面）
    double surfaceBandwidth = 0.0;  // 带宽死区：|残差|<=此值不计入

    // C 方案自动分组（拱+墙）
    double wallY = 0.0;             // 墙面在 Y 轴上的位置
    double wallProximity = 0.0;     // <=0 禁用自动分组；否则 |y_init-wallY|<该值归 Wall 组
    double tunnelTiltDeg = 0.0;     // 隧道沿 Y 上坡倾角（度）

    std::string modeText;           // 日志展示用的模式文字（如"拱形"/"平面"）
};

// 注：解算输入 SolveInput（含 Eigen::MatrixXd 距离矩阵）已移至 uwb/UwbSolveInput.h。

// config 导出结构（UwbView::exportConfig 的返回值）。
// 纯标准 C++，字段与《config下发接口说明》/ 云端 proto::parseConfig 一一对应，
// 供宿主拼成 kind=config 的 payload 发给云端。stations 与 stationAddrs 等长、同序。
struct ConfigExport {
    ConstraintConfig      constraint;               // 约束（含 mode/surfaceH/surfaceA/... ）
    std::string           modeText;                 // 约束模式的协议字符串："disabled"|"plane"|"arch"|"wall"
                                                    // （= constraint.mode 的字符串形式，宿主拼 JSON 直接用，无需自行映射）
    std::vector<Vec3>     stations;                 // 基站坐标（米）
    std::vector<uint32_t> stationAddrs;             // 基站地址（24 位十进制），与 stations 同序
    int                   optimizeIterations = 100; // 优化迭代次数
    int                   minTags = 2;              // 出解所需最少标签数
    bool                  ready = false;            // 基站已下发（stations 非空且与 addrs 等长）才为 true
};

// 一轮测距进入解算前的参与度检查。计数针对“每对地址聚合后的有效测距边”，
// 不是原始报文条数；同一对设备的多条样本最终只形成一条矩阵边。
struct RangeParticipation {
    uint32_t addr = 0;
    int effectiveRangeCount = 0;       // 与任意节点的有效测距边数
    int effectiveAnchorRangeCount = 0; // 与已知基站的有效测距边数
    int solveRangeCount = 0;           // 实际进入本次解算矩阵的边数
    int solveAnchorRangeCount = 0;      // 实际进入本次解算矩阵的基站边数
    int requiredAnchorRangeCount = 0;  // 当前基站数量对应的最低基站边数
    bool meetsRequirement = false;     // 是否达到单台从机的基站边门槛
    bool includedInSolve = false;      // 是否实际进入本次解算
};

struct RangeParticipationReport {
    int stationCount = 0;
    int minimumTagCount = 2;
    int requiredAnchorRangeCount = 0;
    int observedTagCount = 0;          // 至少有一条有效边的从机数
    int eligibleTagCount = 0;          // 达到基站边门槛的从机数
    bool minimumTagCountSatisfied = false;
    std::vector<RangeParticipation> devices;
    std::string summary;
};

// 解算结果，对应 MainWindow::SimulationResult（QVector3D -> Vec3，QString -> std::string）。
struct SolveResult {
    std::vector<Vec3>     stations;             // 基站坐标（回填输入真值）
    std::vector<Vec3>     tags;                 // 从机解算坐标
    std::vector<uint32_t> tagAddrs;             // 从机地址，与 tags 一一对应
    std::vector<double>   tagErrors;            // 每台从机的关联测距残差 MAE（米）
    std::vector<int>      tagConnectionCounts;  // 每台从机的有效测距边数
    RangeParticipationReport rangeReport;       // 本次解算使用的测距参与度检查

    bool autoGroupingEnabled = false;           // 是否启用了 C 方案自动分组
    int  wallSlaveCount = 0;                    // 归入墙面组的从机数
    int  archSlaveCount = 0;                    // 归入拱面组的从机数

    std::string log;                            // 与原 logText 等价的诊断日志
};

}  // namespace uwb
