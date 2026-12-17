#pragma once

// UwbView.h —— 交付物 2 (uwb_view) 对宿主软件暴露的唯一头文件。
//
// 设计约束（交接文档 §10）：
//  - 只用标准 C++ 类型（uwb::Vec3 / std::vector / std::string / uint32_t）与 QWidget，
//    绝不暴露 QVector3D / QString / Eigen 给对方，避免强加依赖。
//  - 内部实现（画图三件套 + IncrementalSolver + 历史）全部藏在 PImpl (struct Impl) 里。
//
// 使用方式：
//    auto* view = new UwbView(parentTabWidget);   // parent 必须非空
//    layout->addWidget(view->widget());           // 或直接 addWidget(view)
//    view->setConfig(cfg, stations, stationAddrs);
//    // 本地模式：喂原始测距，库内解算+画图（满 6 台增量出解，静默后全量收尾）
//    view->feedRange(a, b, meters);
//    // 云端模式：喂已算好的坐标，库只画图
//    view->feedCoordinates(coords);
//
// 线程安全：feed* / setConfig / finalizeFull 可从任意线程调用，内部切回 UI 线程执行
//（对方网络层通常在后台线程解析数据后调用本接口）。

#include "uwb/UwbSolveTypes.h"   // 纯标准 C++（拆头后无 Eigen）：Vec3 / ConstraintConfig / SolveResult

#include <QWidget>
#include <QJsonObject>
#include <QImage>
#include <QString>
#include <cstdint>
#include <string>
#include <vector>

class UwbView : public QWidget {
    Q_OBJECT

public:
    // parent 必须非空（沿用 UWB_app 踩坑经验：传空会全白）。
    explicit UwbView(QWidget* parent);
    ~UwbView() override;

    // 便捷访问：本身即 QWidget，可直接 addWidget(view)；此方法为语义清晰保留。
    QWidget* widget() { return this; }

    // 设约束配置 + 基站真值坐标 + 基站地址（转发给内部 IncrementalSolver）。
    // stations 与 stationAddrs 必须等长。会重置内部样本/常驻解/批次状态。
    // 注：库内已自带"约束配置面板"，可运行时切换约束模式（并持久化到 QSettings）。宿主若不想管约束，
    // 用下面的 setStations 只下发基站即可；setConfig 仍保留供一次性下发场景（如云端）。
    void setConfig(const uwb::ConstraintConfig& cfg,
                   const std::vector<uwb::Vec3>& stations,
                   const std::vector<uint32_t>& stationAddrs);

    // 只下发基站坐标 + 地址，约束模式/参数用库内面板当前值（含上次持久化恢复值）。
    // 宿主（如 1220）无需关心约束模式时用这个：基站从标定/布点数据来，约束由用户在面板上现场切。
    // stations 与 stationAddrs 必须等长。会按当前约束重置样本重新累积。
    void setStations(const std::vector<uwb::Vec3>& stations,
                     const std::vector<uint32_t>& stationAddrs);

    // 显示/隐藏库内自带的约束配置面板（默认显示）。宿主想自己做约束 UI 时可隐藏。
    void setConstraintPanelVisible(bool visible);

    // 本地模式：喂一条原始测距（对称）。库内累积→满 6 台从机增量解算→刷图。
    // 停止喂入约 2 秒后，库内会自动调用既有 finalizeFull() 全量收尾并刷新最终图；
    // 历史记录只保存这一轮的最终图，不保存中间的增量解算结果。
    void feedRange(uint32_t a, uint32_t b, double meters);


    // 云端模式：喂一组已算好的坐标（云端解算服务回传）。库只刷图，不解算。
    void feedCoordinates(const uwb::SolveResult& coords);

    // 设置当前现场会话的人工补录从机坐标。补录存在时，写入合并的会话 CSV。
    bool setSupplementaryCoordinates(const std::vector<uint32_t>& tagAddrs,
                                     const std::vector<uwb::Vec3>& coordinates,
                                     QString* errorText = nullptr);

    // 打开当前测距参与度检查：显示每台设备的有效边数、基站边数和实际入解算边数。
    // 本地测距可在尚未成功出图时调用；云端模式显示云端随 coords 回传的检查结果。
    void showRangeDiagnostics();

    // 设置当前会话的手动震源坐标。该点会随图表刷新保留，并用于拱形示意中的贴面距离，
    // 以及本轮最终历史 CSV 的震源字段（含设置时刻）。坐标系与 stations / feedCoordinates 一致。
    void setHammerPoint(const uwb::Vec3& point);
    void setHammerPointForUuid(const std::string& uuid, const uwb::Vec3& point);

    // 基站信息被重新确认后开启新的现场测量会话。清除旧测距、图形、锤击点和
    // 历史 src 记录；后续激发仍使用原 CSV 格式，但写入传入目录中的新 CSV。
    void beginNewMeasurementSession(const std::string& sessionDirectory);

    // 更新“锤击点”下拉框中的实时在线设备 UUID。传入项应为 6 位十六进制字符串；
    // 保留用户原样输入，不做大小写转换。
    void setOnlineDeviceUuids(const std::vector<std::string>& uuids);
    void setHammerCandidates(const std::vector<std::string>& uuids,
                             const std::vector<std::string>& identities);
    void setExcludedDeviceAddrs(const std::vector<uint32_t>& addrs);
    void setLocalizationStatus(const QString& summary, const QString& details);
    bool isHistoryDisplayed() const;
#ifdef DSS_UWB_ONLY
    void recordLocalRange(uint32_t a, uint32_t b);
    void showPositioningControls();
    void hidePositioningControls();
    void showLiveAdvancingStations();
    void archiveFusionMap();
    void setAdvancingStations(const QJsonArray& stations);
    void setRemeasurePreview(const QJsonArray& stations, bool active);
    QJsonArray displayedDevicePoints() const;
#endif

    // 导出当前 config（基站 + 约束），供宿主用自己的网络层组包发给云端解算服务。
    // 数据来源：基站 = 最近一次 setConfig/setStations 下发的坐标与地址；
    //           约束 = 库内约束面板当前值（含用户现场切换 + 上次持久化恢复）。
    // 本方法只导出内容，不做任何网络发送（库不碰网络）。宿主拿到后按
    // 《config下发接口说明》拼成 kind=config 的 payload（记得补 srcClient），
    // 通过 gateway 发给 uwb-cloud-01。
    // ready==false 表示基站尚未下发（stations 为空），此时不应发出。
    uwb::ConfigExport exportConfig() const;

    // 可选：全量收尾（对当前累积样本跑满迭代出图）。仅本地模式有意义。
    void finalizeFull();

    void setDevicePointMarks(const QString& selected, const QSet<QString>& verified);
    QJsonObject exportDisplayState() const;
    QImage exportDisplayImage() const;

signals:
    void displayStateChanged();
    void excitationRecorded(bool ended);
    void localizationFinalized();
    void devicePointClicked(const QString &uuid);

    // The view deliberately owns no device I/O.  The host performs a fresh real
    // ranging run, then returns the solved point through setHammerPoint().
    void hammerPointLocalizationRequested(const QString& uuid);
    void supplementaryCoordinatesRequested();
    void debugModeChanged(bool enabled);
    void historyDisplayChanged(bool historical);

private:
    struct Impl;
    Impl* d_;
};
