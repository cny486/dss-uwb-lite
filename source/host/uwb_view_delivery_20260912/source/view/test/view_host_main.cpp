// view_host_main.cpp —— uwb_view 独立调试壳。
// 起 QApplication + QMainWindow，把 UwbView 塞进中央区，喂模拟数据验证两入口：
//   - 本地模式：setConfig 后逐条 feedRange 喂满 6 台从机 → 应自动出解并画出图；
//   - 云端模式：feedCoordinates 直接喂一组坐标 → 图刷新。
// 用两个按钮手动触发，便于目视确认。

#include "UwbView.h"

#include <QApplication>
#include <QMainWindow>
#include <QPushButton>
#include <QVBoxLayout>
#include <QWidget>

#include <cmath>
#include <cstdint>
#include <vector>

namespace {

double dist(const uwb::Vec3& a, const uwb::Vec3& b) {
    const double dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// 4 基站矩形 + 6 从机悬于 z=H 平面（与 P2 smoke 场景一致）。
const double kH = 5.0;
const std::vector<uwb::Vec3> kStations = {
    {0.0, 0.0, 0.0}, {8.0, 0.0, 0.0}, {0.0, 6.0, 0.0}, {8.0, 6.0, 0.0},
};
const std::vector<uint32_t> kStationAddrs = {1001, 1002, 1003, 1004};
const std::vector<uint32_t> kTagAddrs = {2001, 2002, 2003, 2004, 2005, 2006};
const std::vector<uwb::Vec3> kTagTruth = {
    {2.0, 1.0, kH}, {5.0, 2.0, kH}, {3.0, 4.0, kH},
    {6.0, 4.0, kH}, {1.5, 3.0, kH}, {4.5, 5.0, kH},
};

uwb::ConstraintConfig makeConfig() {
    uwb::ConstraintConfig cfg;
    cfg.mode = uwb::SurfaceMode::Plane;
    cfg.surfaceH = kH;
    cfg.surfaceSigma = 0.003;
    cfg.modeText = "\xe5\xb9\xb3\xe9\x9d\xa2";  // "平面"
    return cfg;
}

}  // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);

    QMainWindow win;
    win.setWindowTitle(QString::fromUtf8("uwb_view 调试壳"));
    win.resize(1000, 700);

    auto* central = new QWidget(&win);
    auto* view = new UwbView(central);   // parent 非空

    auto* btnLocal = new QPushButton(QString::fromUtf8("本地模式：喂测距(6台)"), central);
    auto* btnCloud = new QPushButton(QString::fromUtf8("云端模式：喂坐标"), central);

    // 本地模式：setConfig + 逐条 feedRange（每台连满 4 基站），喂满 6 台自动出解。
    QObject::connect(btnLocal, &QPushButton::clicked, [view]() {
        view->setConfig(makeConfig(), kStations, kStationAddrs);
        for (size_t t = 0; t < kTagTruth.size(); ++t) {
            for (size_t s = 0; s < kStations.size(); ++s) {
                view->feedRange(kStationAddrs[s], kTagAddrs[t],
                                dist(kStations[s], kTagTruth[t]));
            }
        }
        view->finalizeFull();   // 全量收尾，确保 6 台全画出
    });

    // 云端模式：直接构造一组坐标喂进去（模拟云端回传）。
    QObject::connect(btnCloud, &QPushButton::clicked, [view]() {
        uwb::SolveResult r;
        r.stations = kStations;
        r.tags = kTagTruth;
        r.tagAddrs = kTagAddrs;
        r.tagErrors.assign(kTagTruth.size(), 0.01);
        r.tagConnectionCounts.assign(kTagTruth.size(), 4);
        view->feedCoordinates(r);
    });

    auto* layout = new QVBoxLayout(central);
    layout->addWidget(btnLocal);
    layout->addWidget(btnCloud);
    layout->addWidget(view, /*stretch=*/1);
    win.setCentralWidget(central);
    win.show();

    return app.exec();
}
