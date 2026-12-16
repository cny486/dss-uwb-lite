// UwbView.cpp —— 交付物 2 的实现。
// 组合画图三件套（UwbScatterGraph / UwbPlanarGraph / ArchDemoDialog）+ P2 的 IncrementalSolver，
// 对外提供 feedRange（本地解算）/ feedCoordinates（云端只画图）两入口。
// PImpl：所有 Qt / Eigen / 内部类型都藏在此 .cpp，UwbView.h 对外只标准 C++ 类型。

#include "UwbView.h"
#ifdef DSS_UWB_ONLY
#include "CompactMapButton.h"
#include "PositioningButton.h"
#include <QScreen>
#endif

#include "UwbScatterGraph.h"
#include "UwbPlanarGraph.h"
#include "ArchDemoDialog.h"
#include "HistoryDialog.h"
#include "IHistoryProvider.h"
#include "ConstraintPanel.h"
#include "RangeDiagnosticsReport.h"

#include "uwb/IncrementalSolver.h"

#include <QMenu>
#include <QDateTime>
#include <QUuid>
#include <QCoreApplication>
#include <QComboBox>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLatin1Char>
#include <QMetaObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QSaveFile>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <set>
#include <tuple>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <QVector3D>
#include <QWidget>

#include <cstddef>
#include <cmath>
#include <algorithm>
#include <utility>
#include <limits>
#include <string>
#include <vector>

// 静态库交付关键：qrc 资源（error_sphere.obj）编进 .a 后，若无代码显式触发其初始化符号，
// 链接器会把资源注册对象当死代码丢弃 → 对方 exe 运行时找不到 :/assets/error_sphere.obj。
// 在库内主动初始化，宿主链接即生效，无需对方额外调用 Q_INIT_RESOURCE。
// 注意：Q_INIT_RESOURCE 展开出 extern 声明，必须放在【全局命名空间】——放进匿名 namespace 会把
// extern 也限定到匿名空间，链接时找不到真正的全局 qInitResources_resources 符号。
static void ensureResourcesInitialized() {
    static bool once = [] {
        Q_INIT_RESOURCE(resources);   // 参数为 qrc 基名：resources.qrc -> resources
        return true;
    }();
    (void)once;
}

namespace {

// ---- 类型转换：uwb::Vec3 <-> QVector3D ----
QVector3D toQt(const uwb::Vec3& v) {
    return QVector3D(static_cast<float>(v.x),
                     static_cast<float>(v.y),
                     static_cast<float>(v.z));
}

std::vector<QVector3D> toQt(const std::vector<uwb::Vec3>& in) {
    std::vector<QVector3D> out;
    out.reserve(in.size());
    for (const auto& v : in) out.push_back(toQt(v));
    return out;
}

// SurfaceMode -> 协议字符串。与云端 proto::modeToString 一致（disabled|plane|arch|wall）。
// 供 exportConfig 填充 ConfigExport::modeText，宿主拼 config JSON 直接用。
std::string surfaceModeToString(uwb::SurfaceMode mode) {
    switch (mode) {
        case uwb::SurfaceMode::Disabled: return "disabled";
        case uwb::SurfaceMode::Plane:    return "plane";
        case uwb::SurfaceMode::Wall:     return "wall";
        case uwb::SurfaceMode::Arch:     return "arch";
    }
    return "arch";   // 未知回退 arch（与云端默认一致）
}

// ---- 约束配置持久化（沿用 1220 的 QSettings 体系；独立软件下同样可用）----
constexpr char kSettingsOrg[]  = "dss";
constexpr char kSettingsApp[]  = "split_ui";
constexpr char kCfgGroup[]     = "uwb_view/constraint";
constexpr int  kAutoFinalizeQuietMs = 2000;
constexpr int  kHistorySchemaVersion = 2;

QString applicationRootPath() {
    QDir executableDir(QCoreApplication::applicationDirPath());
    if (executableDir.dirName().compare(QStringLiteral("ui"), Qt::CaseInsensitive) == 0) {
        executableDir.cdUp();
    }
    return executableDir.absolutePath();
}

QString persistentHistoryFilePath() {
    // In the integrated UI this is <bin>/data/uwb_history. A standalone
    // UwbView keeps the same portable layout beside its own executable.
    const QString historyDir = QDir(applicationRootPath()).filePath(QStringLiteral("data/uwb_history"));
    QDir().mkpath(historyDir);
    return QDir(historyDir).filePath(QStringLiteral("uwb_view_history.json"));
}

QJsonObject vectorToJson(const uwb::Vec3& value) {
    return QJsonObject{{QStringLiteral("x"), value.x}, {QStringLiteral("y"), value.y}, {QStringLiteral("z"), value.z}};
}

bool vectorFromJson(const QJsonValue& value, uwb::Vec3* out) {
    if (!out || !value.isObject()) return false;
    const QJsonObject object = value.toObject();
    if (!object.contains(QStringLiteral("x")) || !object.contains(QStringLiteral("y")) || !object.contains(QStringLiteral("z"))) return false;
    out->x = object.value(QStringLiteral("x")).toDouble();
    out->y = object.value(QStringLiteral("y")).toDouble();
    out->z = object.value(QStringLiteral("z")).toDouble();
    return true;
}

QString formatHistoryTimestamp(const QDateTime& value) {
    return value.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

QDateTime dateTimeFromJson(const QJsonValue& value) {
    const QString text = value.toString();
    if (text.isEmpty()) return {};
    QDateTime parsed = QDateTime::fromString(text, Qt::ISODate);
    if (!parsed.isValid()) parsed = QDateTime::fromString(text, QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    return parsed;
}

void writeCsvTimeFields(QTextStream& out, const QDateTime& value) {
    if (!value.isValid()) {
        out << ",,,,";
        return;
    }
    out << ',' << value.toString(QStringLiteral("yyyy"))
        << ',' << value.toString(QStringLiteral("MM"))
        << ',' << value.toString(QStringLiteral("dd"))
        << ',' << value.toString(QStringLiteral("HH:mm:ss"))
        << ',' << value.toSecsSinceEpoch();
}

void saveConstraintToSettings(const uwb::ConstraintConfig& cfg) {
    QSettings s(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    s.beginGroup(QString::fromLatin1(kCfgGroup));
    s.setValue(QStringLiteral("mode"), static_cast<int>(cfg.mode));
    s.setValue(QStringLiteral("surfaceH"), cfg.surfaceH);
    s.setValue(QStringLiteral("surfaceA"), cfg.surfaceA);
    s.setValue(QStringLiteral("surfaceSigma"), cfg.surfaceSigma);
    s.setValue(QStringLiteral("surfaceBandwidth"), cfg.surfaceBandwidth);
    s.setValue(QStringLiteral("wallY"), cfg.wallY);
    s.setValue(QStringLiteral("wallProximity"), cfg.wallProximity);
    s.setValue(QStringLiteral("tunnelTiltDeg"), cfg.tunnelTiltDeg);
    s.endGroup();
}

// 返回是否读到过持久化配置（false 时用调用方默认）。
bool loadConstraintFromSettings(uwb::ConstraintConfig& cfg) {
    QSettings s(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    s.beginGroup(QString::fromLatin1(kCfgGroup));
    if (!s.contains(QStringLiteral("mode"))) { s.endGroup(); return false; }
    cfg.mode = static_cast<uwb::SurfaceMode>(s.value(QStringLiteral("mode")).toInt());
    cfg.surfaceH = s.value(QStringLiteral("surfaceH"), 0.0).toDouble();
    cfg.surfaceA = s.value(QStringLiteral("surfaceA"), 0.0).toDouble();
    cfg.surfaceSigma = s.value(QStringLiteral("surfaceSigma"), 0.003).toDouble();
    cfg.surfaceBandwidth = s.value(QStringLiteral("surfaceBandwidth"), 0.0).toDouble();
    cfg.wallY = s.value(QStringLiteral("wallY"), 0.0).toDouble();
    cfg.wallProximity = s.value(QStringLiteral("wallProximity"), 0.0).toDouble();
    cfg.tunnelTiltDeg = s.value(QStringLiteral("tunnelTiltDeg"), 0.0).toDouble();
    s.endGroup();
    return true;
}

}  // namespace

// ============================ Impl ============================

struct ExcitationEventLite {
    QString   uuid;
    uwb::Vec3 point;
    QDateTime time;       // 点击“记录本次激发”的开始时刻
    QDateTime endTime;    // 点击“结束本次激发”的结束时刻；CSV 导出后续单独接入
};

// 简化历史记录：只存画图/导出所需，不搬 MainWindow::HistoryRecord 的 rangeSamples/Eigen 重结构。
struct HistoryRecordLite {
    QString               timestamp;
    uwb::SolveResult      result;        // 坐标 + 误差 + 从机地址
    std::vector<uint32_t> stationAddrs;  // 基站地址（result 里没有），用于拼 orderedNodeAddrs 导出
    QDateTime             startTime;     // 本轮第一包有效测距到达的本地时间
    QDateTime             endTime;       // 静默收尾、最终坐标出图的本地时间
    uwb::Vec3             excitationPoint;
    QDateTime             excitationTime;
    QString               excitationUuid;
    bool                  hasExcitationPoint = false;
    // 同一轮最终坐标中，每次点击“记录本次激发”的事件。不同 UUID 的事件
    // 分别导出到各自 CSV；同一 UUID 的事件追加到同一 CSV 的后续时间列。
    std::vector<ExcitationEventLite> excitationEvents;
};

struct UwbView::Impl : public IHistoryProvider {
    // 画图
    UwbScatterGraph* scatter = nullptr;
    UwbPlanarGraph*  planar  = nullptr;
    QStackedWidget*  graphStack = nullptr;   // 0=3D 容器, 1=平面
    QPushButton*     btnToggle3D = nullptr;
    QPushButton*     btnArchDemo = nullptr;
    QPushButton*     btnHistory  = nullptr;
    QPushButton*     btnRangeCheck = nullptr;
    QPushButton*     btnSupplementary = nullptr;
    QPushButton*     btnRecordExcitation = nullptr;
    QPushButton*     btnEndExcitation = nullptr;
    QCheckBox*       debugCheck = nullptr;
    QComboBox*       hammerUuidBox = nullptr;
    QLabel*          localizationStatus = nullptr;
#ifdef DSS_UWB_ONLY
    QDialog*         positioningControls = nullptr;
    QPushButton*     positioningButton = nullptr;
#endif

    // 解算
    uwb::IncrementalSolver solver;
    std::set<uint32_t> excludedDeviceAddrs;
    std::vector<std::tuple<uint32_t, uint32_t, double>> rangeInputs;
    uwb::ConstraintConfig  config;
    std::vector<uwb::Vec3> stations;       // 记住基站坐标，供现场切约束时复用重新 setConfig
    std::vector<uint32_t>  stationAddrs;   // 记住基站地址，供历史导出拼 orderedNodeAddrs
    bool                   hasConfig = false;
    QTimer*                fullSolveTimer = nullptr; // 测距静默后自动全量收尾

    // 约束面板（库内自带，运行时切约束模式）
    ConstraintPanel* panel = nullptr;

    // 最近一次用于画图的结果（供拱形示意 / 历史）
    uwb::SolveResult latest;
    bool             hasLatest = false;
    bool             cloudCoordinatesActive = false;
    uwb::Vec3        hammerPoint;
    bool             hasHammerPoint = false;
    QDateTime        hammerPointSetTime;

    // 一轮本地测距由第一包有效测距开始，并在静默 2 秒后收尾。增量解只用于刷新图，
    // 不写入历史；只有收尾后的最终图会生成一条可导出的历史记录。
    QDateTime        rangeSessionStartTime;
    bool             rangeSessionActive = false;

    // 历史记录
    std::vector<HistoryRecordLite> history;
    std::vector<std::pair<uint32_t, uwb::Vec3>> supplementaryCoordinates;
    QStringList               onlineDeviceUuids;
    QStringList               hammerCandidateUuids;
    QString                   sessionCsvPath;
    QString                   currentHammerUuid;
    // 历史记录跨会话保留；CSV 只导出从此下标开始的当前基站会话记录。
    size_t                    sessionHistoryStartIndex = 0;
    // 当前锤击点专属块。普通解算记录不能承载激发，避免多次锤击混写。
    size_t                    activeHammerRecordIndex = std::numeric_limits<size_t>::max();

    bool hasActiveHammerRecord() const {
        return activeHammerRecordIndex >= sessionHistoryStartIndex
            && activeHammerRecordIndex < history.size()
            && history[activeHammerRecordIndex].hasExcitationPoint;
    }

    // owner（用于线程判定与作为对话框 parent）
    UwbView* self = nullptr;

    void refreshHammerPoint() {
        if (!hasHammerPoint) return;
        const QVector3D point = toQt(hammerPoint);
        const QString label = QStringLiteral("手动震源");
        if (scatter) scatter->setHammerPoint(point, label, true);
        if (planar) planar->setHammerPoint(point, label, true);
    }

    // 把一次解算结果刷进两张图（照抄 MainWindow::onComputeFinished 的刷图段，
    // 去掉 CSV 落盘 / QMessageBox / btnStart 等副作用）。
    QJsonObject liveDisplay{{"points",QJsonArray{}},{"hammerPoint",QJsonValue::Null},{"display",QJsonObject{}}};
    QString mapSessionId=QUuid::createUuid().toString(QUuid::WithoutBraces);
    bool historyDisplayed=false;
    QJsonArray historyPoints;
    qint64 lastSolveMs = 0;
    void publishHammer() {
        liveDisplay.insert("hammerPoint",hasHammerPoint ? QJsonValue(QJsonObject{{"x",hammerPoint.x},{"y",hammerPoint.y},{"z",hammerPoint.z},{"uuid6",currentHammerUuid}}) : QJsonValue(QJsonValue::Null));
        emit self->displayStateChanged();
    }
#ifdef DSS_UWB_ONLY
    QJsonArray advancingStations;
    QJsonArray remeasurePreview;
    bool remeasurePreviewActive = false;
    QMap<uint32_t,QSet<uint32_t>> localPeers;
#endif
    void refreshGraphs(const uwb::SolveResult& r,
                       const std::vector<uint32_t>* stationAddrsOverride = nullptr,
                       qint64 historyMs = 0) {
        uwb::SolveResult displayed = r;
        for (const auto& supplementary : supplementaryCoordinates) {
            if (stationAddrsOverride) break;
            const auto found = std::find(displayed.tagAddrs.begin(), displayed.tagAddrs.end(), supplementary.first);
            if (found != displayed.tagAddrs.end()) {
                const size_t index = static_cast<size_t>(std::distance(displayed.tagAddrs.begin(), found));
                if (index < displayed.tags.size()) displayed.tags[index] = supplementary.second;
                continue;
            }
            displayed.tags.push_back(supplementary.second);
            displayed.tagAddrs.push_back(supplementary.first);
            displayed.tagErrors.push_back(0.0);
            displayed.tagConnectionCounts.push_back(0);
        }
        std::vector<uint32_t> displayStationAddrs = stationAddrsOverride ? *stationAddrsOverride : stationAddrs;
        displayStationAddrs.resize(displayed.stations.size(), 0);
        // The live hammer replaces this device's earlier solved/manual point.
        // Filter only the display copy: solver inputs and history stay intact.
        if (!stationAddrsOverride && hasHammerPoint && !currentHammerUuid.isEmpty()) {
            HistoryRecordLite live;
            live.result = displayed;
            live.stationAddrs = displayStationAddrs;
            live.hasExcitationPoint = true;
            live.excitationUuid = currentHammerUuid;
            recordDisplayWithoutExcitation(live, &displayed, &displayStationAddrs);
        }
#ifdef DSS_UWB_ONLY
        QSet<QString> candidates, confirmed, optimized, robots, staleRobots;
        QHash<QString, QJsonObject> fixesByUuid;
        if (!stationAddrsOverride) {
            // Replace only the display copy, even for a batch with no fixes.
            if (remeasurePreviewActive) {
                displayed = {};
                displayStationAddrs.clear();
            }
            for (const auto& entry : remeasurePreviewActive ? remeasurePreview : advancingStations) {
                const auto fix = entry.toObject();
                const QString uuid = fix.value("uuid").toString();
                fixesByUuid.insert(uuid, fix);
                const auto addr = uuid.toUInt(nullptr, 16);
                const uwb::Vec3 position(fix.value("x").toDouble(), fix.value("y").toDouble(), fix.value("z").toDouble());
                auto station = std::find(displayStationAddrs.begin(), displayStationAddrs.end(), addr);
                if (station != displayStationAddrs.end()) {
                    const auto index = size_t(station - displayStationAddrs.begin());
                    displayed.stations.erase(displayed.stations.begin() + index);
                    displayStationAddrs.erase(station);
                }
                for (size_t i = displayed.tagAddrs.size(); i-- > 0;) {
                    if (displayed.tagAddrs[i] != addr) continue;
                    displayed.tagAddrs.erase(displayed.tagAddrs.begin() + i);
                    if (i < displayed.tags.size()) displayed.tags.erase(displayed.tags.begin() + i);
                    if (i < displayed.tagErrors.size()) displayed.tagErrors.erase(displayed.tagErrors.begin() + i);
                    if (i < displayed.tagConnectionCounts.size()) displayed.tagConnectionCounts.erase(displayed.tagConnectionCounts.begin() + i);
                }
                if (fix.value("robot").toBool()) {
                    displayed.tags.push_back(position);
                    displayed.tagAddrs.push_back(addr);
                    displayed.tagErrors.push_back(0.0);
                    displayed.tagConnectionCounts.push_back(0);
                    robots.insert(uuid);
                    if (fix.value("stale").toBool()) staleRobots.insert(uuid);
                    continue;
                }
                displayed.stations.push_back(position);
                displayStationAddrs.push_back(addr);
                if (fix.value("initial").toBool()) continue;
                (fix.value("confirmed").toBool() ? confirmed : candidates).insert(uuid);
                if (fix.value("optimized").toBool()) optimized.insert(uuid);
            }
        }
        // Hide only the live display copy. Keep station inputs and archived frames intact.
        if (!stationAddrsOverride && !remeasurePreviewActive) {
            const auto hidden = self->property("fusionHiddenAddresses").value<QSet<uint32_t>>();
            for (size_t i = displayStationAddrs.size(); i-- > 0;) {
                if (!hidden.contains(displayStationAddrs[i])) continue;
                displayStationAddrs.erase(displayStationAddrs.begin() + i);
                displayed.stations.erase(displayed.stations.begin() + i);
            }
            for (size_t i = displayed.tagAddrs.size(); i-- > 0;) {
                if (!hidden.contains(displayed.tagAddrs[i])) continue;
                displayed.tagAddrs.erase(displayed.tagAddrs.begin() + i);
                if (i < displayed.tags.size()) displayed.tags.erase(displayed.tags.begin() + i);
                if (i < displayed.tagErrors.size()) displayed.tagErrors.erase(displayed.tagErrors.begin() + i);
                if (i < displayed.tagConnectionCounts.size()) displayed.tagConnectionCounts.erase(displayed.tagConnectionCounts.begin() + i);
            }
        }
        planar->setAdvancingStyles(candidates, confirmed, optimized);
        scatter->setAdvancingStyles(candidates, confirmed, optimized);
#endif
        const std::vector<QVector3D> stations = toQt(displayed.stations);
        const std::vector<QVector3D> tags = toQt(displayed.tags);
        // 画图类的 nodeAddrs 约定是：先全部基站，再全部从机。
        // SolveResult 只保存从机地址，因此必须在 view 层补齐基站地址；
        // 直接传 r.tagAddrs 会把前 N 个从机地址错标到基站上，并使从机标签整体错位。
        std::vector<uint32_t> orderedNodeAddrs = displayStationAddrs;
        orderedNodeAddrs.insert(orderedNodeAddrs.end(), displayed.tagAddrs.begin(), displayed.tagAddrs.end());

#ifdef DSS_UWB_ONLY
        QVariantMap details;
        const auto states = self->property("fusionDeviceStates").toMap();
        for (size_t i = 0; i < orderedNodeAddrs.size() && i < stations.size() + tags.size(); ++i) {
            if (!orderedNodeAddrs[i]) continue;
            const auto uuid = QStringLiteral("%1").arg(orderedNodeAddrs[i],6,16,QLatin1Char('0')).toUpper();
            const auto& p = i < stations.size() ? stations[i] : tags[i - stations.size()];
            const auto state = stationAddrsOverride ? QStringLiteral("历史") : states.value(uuid, QStringLiteral("状态未知")).toString();
            details.insert(uuid, QStringLiteral("X %1  Y %2  Z %3 m · %4")
                .arg(p.x(),0,'f',2).arg(p.y(),0,'f',2).arg(p.z(),0,'f',2).arg(state));
        }
        if (scatter) scatter->setProperty("fusionDeviceDetails", details);
        if (planar) planar->setProperty("fusionDeviceDetails", details);
#endif
        if (scatter) {
            scatter->updateData(stations, tags, displayed.tagErrors, orderedNodeAddrs, displayed.tagConnectionCounts);
        }
        if (planar) {
            planar->updateData(stations, tags, displayed.tagErrors, orderedNodeAddrs, displayed.tagConnectionCounts);
        }
        refreshHammerPoint();
        if (!stationAddrsOverride) {
            const bool wasHistorical = historyDisplayed;
            historyDisplayed=false;
            if (wasHistorical) emit self->historyDisplayChanged(false);
        }
        QJsonArray points;
        auto point=[&](const uwb::Vec3 &p,uint32_t addr,const char *role,int index,double error,int count) {
            if(!addr || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))return;
            const QString uuid=QStringLiteral("%1").arg(addr,6,16,QLatin1Char('0')).toUpper();
            points.append(QJsonObject{{"key",uuid},{"uuid6",uuid},{"uuidFull",QString()},{"address",qint64(addr)},
                {"role",role},{"stationIndex",index},{"x",p.x},{"y",p.y},{"z",p.z},
                {"updatedMs",stationAddrsOverride ? historyMs : index < 0 ? lastSolveMs : 0},
                {"errorMeters",std::isfinite(error)?std::max(0.0,error):0.0},{"connectionCount",count},
                {"coordinateSource",std::any_of(supplementaryCoordinates.begin(),supplementaryCoordinates.end(),[addr](const auto &v){return v.first==addr;})?"supplementary":"solve"}});
        };
        for(size_t i=0;i<displayed.stations.size() && i<displayStationAddrs.size();++i) point(displayed.stations[i],displayStationAddrs[i],"station",int(i),0,-1);
        for(size_t i=0;i<displayed.tags.size() && i<displayed.tagAddrs.size();++i) point(displayed.tags[i],displayed.tagAddrs[i],"tag",-1,i<displayed.tagErrors.size()?displayed.tagErrors[i]:0,i<displayed.tagConnectionCounts.size()?displayed.tagConnectionCounts[i]:-1);
#ifdef DSS_UWB_ONLY
        for (int i = 0; i < points.size(); ++i) {
            auto p = points.at(i).toObject();
            const auto uuid = p.value("uuid6").toString();
            if (p.value("coordinateSource") == "supplementary" && !stationAddrsOverride)
                p.remove("updatedMs");
            const auto fix = fixesByUuid.value(uuid);
            if (!fix.isEmpty()) {
                p.insert("updatedMs", fix.value("updatedMs"));
                p.insert("uuidDisplay", fix.value("uuidDisplay"));
                p.insert("initial", fix.value("initial").toBool());
            }
            points[i] = p;
            if (robots.contains(uuid)) {
                p.insert("role", "robot");
                p.insert("stale", staleRobots.contains(uuid));
                points[i] = p;
                continue;
            }
            if (!candidates.contains(uuid) && !confirmed.contains(uuid)) continue;
            p.insert("coordinateSource", "advancing");
            p.insert("role", confirmed.contains(uuid) ? "station" : "candidate");
            points[i] = p;
        }
#endif
        if (!stationAddrsOverride) {
            liveDisplay.insert("points",points);
            auto display=liveDisplay.value("display").toObject();display.insert("uuidLabels",planar->isUuidLabelsEnabled());display.insert("errorCircles",planar->isErrorCirclesEnabled());liveDisplay.insert("display",display);
            publishHammer();
            latest = r;
            hasLatest = true;
        } else {
            historyPoints = points;
            historyDisplayed = true;
        }
    }

    void refreshSolution(const uwb::SolveResult& solution) {
        lastSolveMs = QDateTime::currentMSecsSinceEpoch();
        refreshGraphs(solution);
    }

    void showRangeDiagnostics() {
#ifdef DSS_UWB_ONLY
        if (!cloudCoordinatesActive || !localPeers.isEmpty() || !latest.rangeReport.stationCount) {
            QSet<uint32_t> references;
            for (auto addr : stationAddrs) references.insert(addr);
            for (const auto& item : advancingStations) {
                const auto point = item.toObject();
                if (point.value("confirmed").toBool())
                    references.insert(point.value("uuid").toString().toUInt(nullptr,16));
            }
            auto addresses = localPeers.keys();
            for (const auto& uuid : onlineDeviceUuids) {
                bool ok = false;
                const auto addr = uuid.toUInt(&ok,16);
                if (ok && !addresses.contains(addr)) addresses.append(addr);
            }
            std::sort(addresses.begin(),addresses.end());
            QDialog dialog(self);
            dialog.setWindowTitle(QStringLiteral("本地测距检查"));
            auto* layout = new QVBoxLayout(&dialog);
            layout->addWidget(new QLabel(QStringLiteral("本次会话收到的有效设备对，每对只计一次。"),&dialog));
            auto* table = new QTableWidget(addresses.size(),3,&dialog);
            table->setHorizontalHeaderLabels({QStringLiteral("设备 UUID"),QStringLiteral("有效测距边"),QStringLiteral("其中参考站边")});
            table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
            table->setEditTriggers(QAbstractItemView::NoEditTriggers);
            for (int i=0;i<addresses.size();++i) {
                const auto addr=addresses[i];
                const auto peers=localPeers.value(addr);
                table->setItem(i,0,new QTableWidgetItem(QStringLiteral("%1").arg(addr,6,16,QLatin1Char('0')).toUpper()));
                table->setItem(i,1,new QTableWidgetItem(QString::number(peers.size())));
                table->setItem(i,2,new QTableWidgetItem(QString::number(std::count_if(peers.begin(),peers.end(),
                    [&](auto peer){ return references.contains(peer); }))));
            }
            layout->addWidget(table);
            dialog.resize(520,420);
            dialog.exec();
            return;
        }
#endif
        const auto selected = selectRangeDiagnosticsReport(solver.rangeParticipationReport(),
            cloudCoordinatesActive, hasLatest, latest.rangeReport);
        if (!selected) {
            QMessageBox::information(self, QStringLiteral("测距参与度检查"),
                hasLatest
                    ? QStringLiteral("未收到云端测距参与度报告，暂时无法核对有效边数。\n"
                                     "当前坐标不包含参与度统计；这不代表测距失败。")
                    : QStringLiteral("尚未收到测距参与度统计，暂时无法核对有效边数。"));
            return;
        }
        uwb::RangeParticipationReport report = *selected;

        // 现场在线列表能补出“完全没有收到有效测距”的设备；这类设备不会出现在
        // IncrementalSolver 的动态地址表中，但仍应在检查窗口中显示为 0 条。
        for (const QString& text : onlineDeviceUuids) {
            bool ok = false;
            const uint32_t addr = text.toUInt(&ok, 16);
            if (!ok || addr == 0 || std::find(stationAddrs.begin(), stationAddrs.end(), addr) != stationAddrs.end()) {
                continue;
            }
            const auto it = std::find_if(report.devices.begin(), report.devices.end(),
                                         [addr](const auto& item) { return item.addr == addr; });
            if (it != report.devices.end()) {
                continue;
            }
            uwb::RangeParticipation item;
            item.addr = addr;
            item.requiredAnchorRangeCount = report.requiredAnchorRangeCount;
            item.meetsRequirement = false;
            item.includedInSolve = false;
            report.devices.push_back(item);
        }

        QString summaryText = QString::fromStdString(report.summary);
        const int listedEligibleCount = static_cast<int>(std::count_if(
            report.devices.begin(), report.devices.end(),
            [](const auto& item) { return item.meetsRequirement; }));
        const int listedMissingCount = static_cast<int>(report.devices.size()) - listedEligibleCount;
        if (listedMissingCount > 0) {
            summaryText += QStringLiteral("\n当前检查列表中还有 %1 台设备未达到单台门槛。")
                .arg(listedMissingCount);
        } else if (!report.devices.empty() && report.minimumTagCountSatisfied) {
            summaryText += QStringLiteral("\n当前检查列表中的设备均达到完整出图门槛。");
        }

        QDialog dialog(self);
        dialog.setWindowTitle(QStringLiteral("测距参与度检查"));
        dialog.resize(760, 520);
        auto* layout = new QVBoxLayout(&dialog);
        auto* summaryLabel = new QLabel(summaryText, &dialog);
        summaryLabel->setWordWrap(true);
        layout->addWidget(summaryLabel);

        auto* table = new QTableWidget(&dialog);
        table->setColumnCount(6);
        table->setHorizontalHeaderLabels({QStringLiteral("设备 UUID"),
                                          QStringLiteral("有效测距边"),
                                          QStringLiteral("有效基站边"),
                                          QStringLiteral("实际入解算"),
                                          QStringLiteral("最低基站边"),
                                          QStringLiteral("状态")});
        table->setRowCount(static_cast<int>(report.devices.size()));
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setSelectionMode(QAbstractItemView::NoSelection);
        table->verticalHeader()->setVisible(false);
        table->horizontalHeader()->setStretchLastSection(true);
        table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
        table->horizontalHeader()->setSectionResizeMode(5, QHeaderView::Stretch);

        for (int row = 0; row < static_cast<int>(report.devices.size()); ++row) {
            const auto& item = report.devices[static_cast<size_t>(row)];
            const QString addr = QStringLiteral("%1").arg(item.addr, 6, 16, QLatin1Char('0')).toUpper();
            table->setItem(row, 0, new QTableWidgetItem(addr));
            table->setItem(row, 1, new QTableWidgetItem(QString::number(item.effectiveRangeCount)));
            table->setItem(row, 2, new QTableWidgetItem(QString::number(item.effectiveAnchorRangeCount)));
            table->setItem(row, 3, new QTableWidgetItem(QString::number(item.solveRangeCount)));
            table->setItem(row, 4, new QTableWidgetItem(QString::number(item.requiredAnchorRangeCount)));

            QString status;
            if (item.includedInSolve) {
                status = QStringLiteral("已参与解算");
            } else if (!item.meetsRequirement) {
                const int missing = std::max(0, item.requiredAnchorRangeCount - item.effectiveAnchorRangeCount);
                status = missing > 0
                    ? QStringLiteral("未达到要求（还缺 %1 条基站边）").arg(missing)
                    : QStringLiteral("未达到要求");
            } else {
                status = QStringLiteral("已达单台要求，等待全局门槛");
            }
            auto* statusItem = new QTableWidgetItem(status);
            if (!item.includedInSolve) {
                statusItem->setForeground(QColor(190, 40, 35));
            } else {
                statusItem->setForeground(QColor(25, 125, 70));
            }
            table->setItem(row, 5, statusItem);
        }
        layout->addWidget(table, 1);

        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        layout->addWidget(buttons);
        dialog.exec();
    }

    bool recordDisplayWithoutExcitation(const HistoryRecordLite& rec,
                                        uwb::SolveResult* resultOut,
                                        std::vector<uint32_t>* stationAddrsOut) const {
        if (!resultOut || !stationAddrsOut) return false;
        *resultOut = rec.result;
        *stationAddrsOut = rec.stationAddrs;
        if (!rec.hasExcitationPoint || rec.excitationUuid.size() != 6) return true;

        bool ok = false;
        const uint32_t excitationAddr = rec.excitationUuid.toUInt(&ok, 16);
        if (!ok) return true;

        for (size_t i = 0; i < stationAddrsOut->size() && i < resultOut->stations.size(); ++i) {
            if ((*stationAddrsOut)[i] != excitationAddr) continue;
            stationAddrsOut->erase(stationAddrsOut->begin() + static_cast<std::ptrdiff_t>(i));
            resultOut->stations.erase(resultOut->stations.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
        for (size_t i = 0; i < resultOut->tagAddrs.size() && i < resultOut->tags.size(); ++i) {
            if (resultOut->tagAddrs[i] != excitationAddr) continue;
            resultOut->tagAddrs.erase(resultOut->tagAddrs.begin() + static_cast<std::ptrdiff_t>(i));
            resultOut->tags.erase(resultOut->tags.begin() + static_cast<std::ptrdiff_t>(i));
            if (i < resultOut->tagErrors.size()) resultOut->tagErrors.erase(resultOut->tagErrors.begin() + static_cast<std::ptrdiff_t>(i));
            if (i < resultOut->tagConnectionCounts.size()) resultOut->tagConnectionCounts.erase(resultOut->tagConnectionCounts.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
        return true;
    }

    bool applyHammerUuid(const QString& typedUuid, QString* error) {
        static const QRegularExpression uuidPattern(QStringLiteral("^[0-9A-Fa-f]{6}$"));
        if (!uuidPattern.match(typedUuid).hasMatch()) {
            if (error) *error = QStringLiteral("请输入 6 位十六进制 UUID，例如 000303。");
            return false;
        }
        if (history.empty()) {
            if (error) *error = QStringLiteral("当前还没有最终出图记录，无法设置锤击点。");
            return false;
        }

        bool ok = false;
        const uint32_t targetAddr = typedUuid.toUInt(&ok, 16);
        if (!ok) {
            if (error) *error = QStringLiteral("锤击点 UUID 无效。");
            return false;
        }

        HistoryRecordLite& rec = history.back();
        uwb::Vec3 point;
        bool found = false;
        for (size_t i = 0; i < rec.stationAddrs.size() && i < rec.result.stations.size(); ++i) {
            if (rec.stationAddrs[i] == targetAddr) {
                point = rec.result.stations[i];
                found = true;
                break;
            }
        }
        if (!found) {
            for (size_t i = 0; i < rec.result.tagAddrs.size() && i < rec.result.tags.size(); ++i) {
                if (rec.result.tagAddrs[i] == targetAddr) {
                    point = rec.result.tags[i];
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            if (error) *error = QStringLiteral("该设备尚未成功出图，请重新选择。");
            return false;
        }

        rec.excitationPoint = point;
        rec.excitationUuid = typedUuid;  // 按用户输入原样保存，不做大小写转换。
        rec.excitationTime = QDateTime::currentDateTime();
        rec.hasExcitationPoint = true;
        hammerPoint = point;
        hammerPointSetTime = rec.excitationTime;
        hasHammerPoint = true;
        persistHistory();

        uwb::SolveResult displayResult;
        std::vector<uint32_t> displayStationAddrs;
        recordDisplayWithoutExcitation(rec, &displayResult, &displayStationAddrs);
        refreshGraphs(displayResult, &displayStationAddrs, rec.endTime.toMSecsSinceEpoch());
        return true;
    }

    // 现场切约束：使旧坐标失效，保留当前会话测距，按新约束重新全量解算。
    void applyConstraint(const uwb::ConstraintConfig& cfg) {
        if (fullSolveTimer) fullSolveTimer->stop();
        config = cfg;
        saveConstraintToSettings(cfg);              // 持久化，下次启动沿用
        if (!stations.empty() && stations.size() == stationAddrs.size()) {
            solver.reconfigureConstraint(cfg);
            hasConfig = true;
            hasLatest = false;
            if (scatter) scatter->updateData({}, {}, {}, {}, {});
            if (planar) planar->updateData({}, {}, {}, {}, {});

            // 已有足够测距时立即用新模式出一张全量图；数据不足则等待后续输入。
            const uwb::SolveResult r = solver.finalizeFull();
            if (!r.tags.empty() || !r.stations.empty()) {
                refreshSolution(r);
            }
        }
        // 尚无基站时只记配置，等宿主 setStations/setConfig 下发基站后自然生效。
    }

    // 存一条最终历史。调用方须确保这已经是一轮测距最后出图的坐标。
    void archiveFinal(const uwb::SolveResult& r, const QDateTime& startTime) {
        HistoryRecordLite rec;
        rec.endTime = QDateTime::currentDateTime();
        rec.startTime = startTime.isValid() ? startTime : rec.endTime;
        rec.timestamp = formatHistoryTimestamp(rec.endTime);
        rec.result = r;
        rec.stationAddrs = stationAddrs;
        history.push_back(std::move(rec));
        persistHistory();
        // A completed plot is already a useful positioning record. Save it
        // before an excitation point or manual coordinate is added.
        writeSessionCsv(ensureSessionCsvPath());
    }

    QJsonObject historyRecordToJson(const HistoryRecordLite& rec) const {
        QJsonArray stationsJson, tagsJson, stationAddrsJson, tagAddrsJson, errorsJson, connectionsJson;
        QJsonArray excitationEventsJson;
        QJsonArray rangeDevicesJson;
        for (const auto& value : rec.result.stations) stationsJson.append(vectorToJson(value));
        for (const auto& value : rec.result.tags) tagsJson.append(vectorToJson(value));
        for (uint32_t value : rec.stationAddrs) stationAddrsJson.append(static_cast<qint64>(value));
        for (uint32_t value : rec.result.tagAddrs) tagAddrsJson.append(static_cast<qint64>(value));
        for (double value : rec.result.tagErrors) errorsJson.append(value);
        for (int value : rec.result.tagConnectionCounts) connectionsJson.append(value);
        for (const auto& event : rec.excitationEvents) {
            excitationEventsJson.append(QJsonObject{
                {QStringLiteral("uuid"), event.uuid},
                {QStringLiteral("point"), vectorToJson(event.point)},
                {QStringLiteral("time"), event.time.toString(Qt::ISODate)},
                {QStringLiteral("end_time"), event.endTime.toString(Qt::ISODate)}
            });
        }
        for (const auto& value : rec.result.rangeReport.devices) {
            rangeDevicesJson.append(QJsonObject{
                {QStringLiteral("addr"), static_cast<qint64>(value.addr)},
                {QStringLiteral("effective_range_count"), value.effectiveRangeCount},
                {QStringLiteral("effective_anchor_range_count"), value.effectiveAnchorRangeCount},
                {QStringLiteral("solve_range_count"), value.solveRangeCount},
                {QStringLiteral("solve_anchor_range_count"), value.solveAnchorRangeCount},
                {QStringLiteral("required_anchor_range_count"), value.requiredAnchorRangeCount},
                {QStringLiteral("meets_requirement"), value.meetsRequirement},
                {QStringLiteral("included_in_solve"), value.includedInSolve}
            });
        }
        const QJsonObject rangeReportJson{
            {QStringLiteral("station_count"), rec.result.rangeReport.stationCount},
            {QStringLiteral("minimum_tag_count"), rec.result.rangeReport.minimumTagCount},
            {QStringLiteral("required_anchor_range_count"), rec.result.rangeReport.requiredAnchorRangeCount},
            {QStringLiteral("observed_tag_count"), rec.result.rangeReport.observedTagCount},
            {QStringLiteral("eligible_tag_count"), rec.result.rangeReport.eligibleTagCount},
            {QStringLiteral("minimum_tag_count_satisfied"), rec.result.rangeReport.minimumTagCountSatisfied},
            {QStringLiteral("summary"), QString::fromStdString(rec.result.rangeReport.summary)},
            {QStringLiteral("devices"), rangeDevicesJson}
        };
        return QJsonObject{
            {QStringLiteral("timestamp"), rec.timestamp},
            {QStringLiteral("start_time"), rec.startTime.toString(Qt::ISODate)},
            {QStringLiteral("end_time"), rec.endTime.toString(Qt::ISODate)},
            {QStringLiteral("has_excitation_point"), rec.hasExcitationPoint},
            {QStringLiteral("excitation_point"), vectorToJson(rec.excitationPoint)},
            {QStringLiteral("excitation_time"), rec.excitationTime.toString(Qt::ISODate)},
            {QStringLiteral("excitation_uuid"), rec.excitationUuid},
            {QStringLiteral("excitation_events"), excitationEventsJson},
            {QStringLiteral("stations"), stationsJson}, {QStringLiteral("tags"), tagsJson},
            {QStringLiteral("station_addrs"), stationAddrsJson}, {QStringLiteral("tag_addrs"), tagAddrsJson},
            {QStringLiteral("tag_errors"), errorsJson}, {QStringLiteral("tag_connections"), connectionsJson},
            {QStringLiteral("range_check"), rangeReportJson},
            {QStringLiteral("auto_grouping"), rec.result.autoGroupingEnabled},
            {QStringLiteral("wall_slave_count"), rec.result.wallSlaveCount},
            {QStringLiteral("arch_slave_count"), rec.result.archSlaveCount},
            {QStringLiteral("diagnostic_log"), QString::fromStdString(rec.result.log)}
        };
    }

    bool historyRecordFromJson(const QJsonObject& object, HistoryRecordLite* out) const {
        if (!out) return false;
        HistoryRecordLite rec;
        rec.timestamp = object.value(QStringLiteral("timestamp")).toString();
        if (rec.timestamp.isEmpty()) return false;
        rec.startTime = dateTimeFromJson(object.value(QStringLiteral("start_time")));
        rec.endTime = dateTimeFromJson(object.value(QStringLiteral("end_time")));
        if (!rec.endTime.isValid()) rec.endTime = dateTimeFromJson(rec.timestamp);
        if (!rec.startTime.isValid()) rec.startTime = rec.endTime;
        rec.hasExcitationPoint = object.value(QStringLiteral("has_excitation_point")).toBool(false);
        if (rec.hasExcitationPoint && !vectorFromJson(object.value(QStringLiteral("excitation_point")), &rec.excitationPoint)) {
            rec.hasExcitationPoint = false;
        }
        rec.excitationTime = dateTimeFromJson(object.value(QStringLiteral("excitation_time")));
        rec.excitationUuid = object.value(QStringLiteral("excitation_uuid")).toString();
        for (const QJsonValue& value : object.value(QStringLiteral("excitation_events")).toArray()) {
            const QJsonObject item = value.toObject();
            ExcitationEventLite event;
            event.uuid = item.value(QStringLiteral("uuid")).toString().trimmed();
            event.time = dateTimeFromJson(item.value(QStringLiteral("time")));
            event.endTime = dateTimeFromJson(item.value(QStringLiteral("end_time")));
            if (event.uuid.size() != 6 || !vectorFromJson(item.value(QStringLiteral("point")), &event.point)) {
                continue;
            }
            rec.excitationEvents.push_back(std::move(event));
        }
        // 兼容 schema=1/旧 schema=2 文件：旧记录只有一组 excitation_* 字段，
        // 恢复成一条事件，后续再次激发即可继续追加。
        if (rec.excitationEvents.empty() && rec.hasExcitationPoint && rec.excitationUuid.size() == 6) {
            rec.excitationEvents.push_back(ExcitationEventLite{
                rec.excitationUuid, rec.excitationPoint, rec.excitationTime
            });
        }
        if (!rec.excitationEvents.empty()) {
            const ExcitationEventLite& lastEvent = rec.excitationEvents.back();
            rec.excitationUuid = lastEvent.uuid;
            rec.excitationPoint = lastEvent.point;
            rec.excitationTime = lastEvent.time;
            rec.hasExcitationPoint = true;
        }
        for (const QJsonValue& value : object.value(QStringLiteral("stations")).toArray()) { uwb::Vec3 item; if (!vectorFromJson(value, &item)) return false; rec.result.stations.push_back(item); }
        for (const QJsonValue& value : object.value(QStringLiteral("tags")).toArray()) { uwb::Vec3 item; if (!vectorFromJson(value, &item)) return false; rec.result.tags.push_back(item); }
        for (const QJsonValue& value : object.value(QStringLiteral("station_addrs")).toArray()) rec.stationAddrs.push_back(static_cast<uint32_t>(value.toInteger()));
        for (const QJsonValue& value : object.value(QStringLiteral("tag_addrs")).toArray()) rec.result.tagAddrs.push_back(static_cast<uint32_t>(value.toInteger()));
        for (const QJsonValue& value : object.value(QStringLiteral("tag_errors")).toArray()) rec.result.tagErrors.push_back(value.toDouble());
        for (const QJsonValue& value : object.value(QStringLiteral("tag_connections")).toArray()) rec.result.tagConnectionCounts.push_back(value.toInt());
        const QJsonObject rangeReport = object.value(QStringLiteral("range_check")).toObject();
        rec.result.rangeReport.stationCount = rangeReport.value(QStringLiteral("station_count")).toInt();
        rec.result.rangeReport.minimumTagCount = rangeReport.value(QStringLiteral("minimum_tag_count")).toInt(2);
        rec.result.rangeReport.requiredAnchorRangeCount = rangeReport.value(QStringLiteral("required_anchor_range_count")).toInt();
        rec.result.rangeReport.observedTagCount = rangeReport.value(QStringLiteral("observed_tag_count")).toInt();
        rec.result.rangeReport.eligibleTagCount = rangeReport.value(QStringLiteral("eligible_tag_count")).toInt();
        rec.result.rangeReport.minimumTagCountSatisfied = rangeReport.value(QStringLiteral("minimum_tag_count_satisfied")).toBool(false);
        rec.result.rangeReport.summary = rangeReport.value(QStringLiteral("summary")).toString().toStdString();
        for (const QJsonValue& value : rangeReport.value(QStringLiteral("devices")).toArray()) {
            const QJsonObject item = value.toObject();
            uwb::RangeParticipation device;
            device.addr = static_cast<uint32_t>(item.value(QStringLiteral("addr")).toInteger());
            device.effectiveRangeCount = item.value(QStringLiteral("effective_range_count")).toInt();
            device.effectiveAnchorRangeCount = item.value(QStringLiteral("effective_anchor_range_count")).toInt();
            device.solveRangeCount = item.value(QStringLiteral("solve_range_count")).toInt();
            device.solveAnchorRangeCount = item.value(QStringLiteral("solve_anchor_range_count")).toInt();
            device.requiredAnchorRangeCount = item.value(QStringLiteral("required_anchor_range_count")).toInt();
            device.meetsRequirement = item.value(QStringLiteral("meets_requirement")).toBool(false);
            device.includedInSolve = item.value(QStringLiteral("included_in_solve")).toBool(false);
            rec.result.rangeReport.devices.push_back(device);
        }
        rec.result.autoGroupingEnabled = object.value(QStringLiteral("auto_grouping")).toBool();
        rec.result.wallSlaveCount = object.value(QStringLiteral("wall_slave_count")).toInt();
        rec.result.archSlaveCount = object.value(QStringLiteral("arch_slave_count")).toInt();
        rec.result.log = object.value(QStringLiteral("diagnostic_log")).toString().toStdString();
        *out = std::move(rec);
        return true;
    }

    void persistHistory() const {
        QJsonArray records;
        for (const auto& rec : history) records.append(historyRecordToJson(rec));
        QSaveFile file(persistentHistoryFilePath());
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) return;
        file.write(QJsonDocument(QJsonObject{{QStringLiteral("schema"), kHistorySchemaVersion}, {QStringLiteral("records"), records}}).toJson(QJsonDocument::Indented));
        file.commit();
    }

    void restoreHistory() {
        QFile file(persistentHistoryFilePath());
        if (!file.exists() || !file.open(QIODevice::ReadOnly | QIODevice::Text)) return;
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) return;
        const QJsonObject root = document.object();
        const int schema = root.value(QStringLiteral("schema")).toInt();
        if (schema != 1 && schema != kHistorySchemaVersion) return;
        std::vector<HistoryRecordLite> restored;
        for (const QJsonValue& value : root.value(QStringLiteral("records")).toArray()) {
            HistoryRecordLite rec;
            if (historyRecordFromJson(value.toObject(), &rec)) restored.push_back(std::move(rec));
        }
        history = std::move(restored);
    }

    // ---- IHistoryProvider 实现 ----
    std::vector<HistorySummary> historySummaries() const override {
        std::vector<HistorySummary> out;
        out.reserve(history.size());
        for (const auto& rec : history) {
            HistorySummary s;
            s.timestamp    = rec.timestamp;
            s.stationCount = static_cast<int>(rec.result.stations.size());
            s.tagCount     = static_cast<int>(rec.result.tags.size());
            out.push_back(s);
        }
        return out;
    }

    void viewHistoryRecord(int index) override {
        if (index < 0 || index >= static_cast<int>(history.size())) return;
        const HistoryRecordLite& rec = history[static_cast<size_t>(index)];
        uwb::SolveResult displayResult;
        std::vector<uint32_t> displayStationAddrs;
        recordDisplayWithoutExcitation(rec, &displayResult, &displayStationAddrs);
        const auto liveHammer=hammerPoint;const auto liveTime=hammerPointSetTime;const bool liveHasHammer=hasHammerPoint;
        hammerPoint = rec.excitationPoint;
        hammerPointSetTime = rec.excitationTime;
        hasHammerPoint = rec.hasExcitationPoint;
        refreshGraphs(displayResult, &displayStationAddrs, rec.endTime.toMSecsSinceEpoch());
        emit self->historyDisplayChanged(true);
        hammerPoint=liveHammer;hammerPointSetTime=liveTime;hasHammerPoint=liveHasHammer;
    }

    void deleteHistoryRecord(int index) override {
        if (index < 0 || index >= static_cast<int>(history.size())) return;
        history.erase(history.begin() + index);
        persistHistory();
    }

    bool exportRecordForSource(const HistoryRecordLite& rec,
                               const QString& sourceUuid,
                               const QString& filePath) const {
        // orderedNodeAddrs = 基站地址 + 从机地址（与 MainWindow 导出布局一致）。
        std::vector<uint32_t> orderedAddrs = rec.stationAddrs;
        orderedAddrs.insert(orderedAddrs.end(), rec.result.tagAddrs.begin(), rec.result.tagAddrs.end());

        const QString selectedUuid = sourceUuid.trimmed();
        std::vector<ExcitationEventLite> sourceEvents;
        for (const auto& event : rec.excitationEvents) {
            if (event.uuid.compare(selectedUuid, Qt::CaseInsensitive) == 0) {
                sourceEvents.push_back(event);
            }
        }

        const bool hasLegacyPoint = rec.hasExcitationPoint
            && (selectedUuid.isEmpty() || rec.excitationUuid.compare(selectedUuid, Qt::CaseInsensitive) == 0);
        const bool hasSourcePoint = !sourceEvents.empty() || hasLegacyPoint;
        const uwb::Vec3 sourcePoint = !sourceEvents.empty()
            ? sourceEvents.back().point : rec.excitationPoint;

        QStringList headers{
            QStringLiteral("source"), QStringLiteral("X"), QStringLiteral("Y"), QStringLiteral("dis"),
            QStringLiteral("uuid"), QStringLiteral("start_year"), QStringLiteral("start_month"),
            QStringLiteral("start_day"), QStringLiteral("start_time"), QStringLiteral("start_unix_s"),
            QStringLiteral("end_year"), QStringLiteral("end_month"), QStringLiteral("end_day"),
            QStringLiteral("end_time"), QStringLiteral("end_unix_s"), QStringLiteral("excitation_X"),
            QStringLiteral("excitation_Y"), QStringLiteral("excitation_year"),
            QStringLiteral("excitation_month"), QStringLiteral("excitation_day"),
            QStringLiteral("excitation_time"), QStringLiteral("excitation_unix_s")
        };
        for (size_t i = 1; i < sourceEvents.size(); ++i) {
            const QString suffix = QStringLiteral("excitation_%1_").arg(static_cast<int>(i + 1));
            headers << suffix + QStringLiteral("year")
                    << suffix + QStringLiteral("month")
                    << suffix + QStringLiteral("day")
                    << suffix + QStringLiteral("time")
                    << suffix + QStringLiteral("unix_s");
        }

        QSaveFile file(filePath);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
        QTextStream out(&file);
        out << headers.join(QLatin1Char(',')) << '\n';

        const auto appendTimeFields = [](QStringList& row, const QDateTime& value) {
            if (!value.isValid()) {
                row << QString() << QString() << QString() << QString() << QString();
                return;
            }
            row << value.toString(QStringLiteral("yyyy"))
                << value.toString(QStringLiteral("MM"))
                << value.toString(QStringLiteral("dd"))
                << value.toString(QStringLiteral("HH:mm:ss"))
                << QString::number(value.toSecsSinceEpoch());
        };
        const auto appendEmptyFields = [](QStringList& row, int count) {
            for (int i = 0; i < count; ++i) row << QString();
        };
        const auto excitationColumnCount = static_cast<int>(7 + (sourceEvents.size() > 0 ? sourceEvents.size() - 1 : 0) * 5);

        QStringList srcRow{
            QStringLiteral("src"),
            hasSourcePoint ? QString::number(sourcePoint.x, 'f', 6) : QString(),
            hasSourcePoint ? QString::number(sourcePoint.y, 'f', 6) : QString(),
            QString(),
            selectedUuid
        };
        appendTimeFields(srcRow, rec.startTime);
        appendTimeFields(srcRow, rec.endTime);
        if (!sourceEvents.empty()) {
            srcRow << QString::number(sourceEvents.front().point.x, 'f', 6)
                   << QString::number(sourceEvents.front().point.y, 'f', 6);
            appendTimeFields(srcRow, sourceEvents.front().time);
            for (size_t i = 1; i < sourceEvents.size(); ++i) {
                appendTimeFields(srcRow, sourceEvents[i].time);
            }
        } else if (hasLegacyPoint) {
            srcRow << QString::number(rec.excitationPoint.x, 'f', 6)
                   << QString::number(rec.excitationPoint.y, 'f', 6);
            appendTimeFields(srcRow, rec.excitationTime);
        } else {
            appendEmptyFields(srcRow, excitationColumnCount);
        }
        out << srcRow.join(QLatin1Char(',')) << '\n';

        bool uuidOk = false;
        const uint32_t excitationAddr = selectedUuid.toUInt(&uuidOk, 16);
        const bool hasExcitationUuid = uuidOk && selectedUuid.size() == 6;
        const auto isExcitation = [hasExcitationUuid, excitationAddr](uint32_t addr) {
            return hasExcitationUuid && addr == excitationAddr;
        };
        const size_t stationCount = rec.result.stations.size();
        const auto writeNode = [&out, &rec, &appendTimeFields, &appendEmptyFields, excitationColumnCount,
                                hasSourcePoint, sourcePoint](uint32_t addr, const uwb::Vec3& p) {
            const QString source = QStringLiteral("%1").arg(addr, 6, 16, QLatin1Char('0')).toUpper();
            QStringList row{
                source,
                QString::number(p.x, 'f', 6),
                QString::number(p.y, 'f', 6)
            };
            if (hasSourcePoint) {
                const double dx = p.x - sourcePoint.x;
                const double dy = p.y - sourcePoint.y;
                row << QString::number(std::sqrt(dx * dx + dy * dy), 'f', 6);
            } else {
                row << QString();
            }
            row << source;
            appendTimeFields(row, rec.startTime);
            appendTimeFields(row, rec.endTime);
            appendEmptyFields(row, excitationColumnCount);
            out << row.join(QLatin1Char(',')) << '\n';
        };

        for (size_t i = 0; i < stationCount && i < orderedAddrs.size(); ++i) {
            if (isExcitation(orderedAddrs[i])) continue;
            writeNode(orderedAddrs[i], rec.result.stations[i]);
        }
        for (size_t i = 0; i < rec.result.tags.size(); ++i) {
            const size_t addrIndex = stationCount + i;
            if (addrIndex >= orderedAddrs.size()) break;
            if (isExcitation(orderedAddrs[addrIndex])) continue;
            writeNode(orderedAddrs[addrIndex], rec.result.tags[i]);
        }
        out.flush();
        return file.commit();
    }

    QString automaticSourceCsvPath(const HistoryRecordLite& rec, const QString& sourceUuid) const {
        const QDateTime stamp = rec.endTime.isValid() ? rec.endTime : QDateTime::currentDateTime();
        const QString stampText = stamp.toString(QStringLiteral("yyyyMMdd_HHmmss"));
        return QDir(applicationRootPath()).filePath(
            QStringLiteral("history_%1_%2.csv").arg(stampText, sourceUuid));
    }

    void recordCurrentExcitation() {
        static const QRegularExpression uuidPattern(QStringLiteral("^[0-9A-Fa-f]{6}$"));
        if (!hasActiveHammerRecord()) {
            QMessageBox::warning(self, QString::fromUtf8("记录激发"), QString::fromUtf8("请先选择并成功定位锤击点。")); return;
        }
        HistoryRecordLite& rec = history[activeHammerRecordIndex];
        const QString uuid = rec.excitationUuid.trimmed();
        if (!rec.hasExcitationPoint || !uuidPattern.match(uuid).hasMatch()) {
            QMessageBox::warning(self, QString::fromUtf8("记录激发"),
                                 QString::fromUtf8("请先选择一个已经成功出图的锤击点 UUID。"));
            return;
        }

        const uwb::Vec3 previousPoint = rec.excitationPoint;
        const QDateTime previousTime = rec.excitationTime;
        const QDateTime previousHammerPointSetTime = hammerPointSetTime;
        const QString previousUuid = rec.excitationUuid;
        const bool previousHasPoint = rec.hasExcitationPoint;
        const ExcitationEventLite event{uuid, rec.excitationPoint, QDateTime::currentDateTime()};
        rec.excitationEvents.push_back(event);
        rec.excitationUuid = uuid;
        rec.excitationTime = event.time;
        rec.hasExcitationPoint = true;
        hammerPointSetTime = event.time;

        const QString csvPath = ensureSessionCsvPath();
        if (!writeSessionCsv(csvPath)) {
            rec.excitationEvents.pop_back();
            rec.excitationPoint = previousPoint;
            rec.excitationTime = previousTime;
            rec.excitationUuid = previousUuid;
            rec.hasExcitationPoint = previousHasPoint;
            hammerPointSetTime = previousHammerPointSetTime;
            QMessageBox::warning(self, QString::fromUtf8("记录激发"),
                                 QString::fromUtf8("CSV 文件写入失败：%1").arg(csvPath));
            return;
        }
        persistHistory();
        if (btnEndExcitation) btnEndExcitation->setEnabled(true);
        emit self->excitationRecorded(false);
        QMessageBox::information(self, QString::fromUtf8("记录激发"),
                                 QString::fromUtf8("本次激发已记录到：\n%1").arg(csvPath));
    }

    void endCurrentExcitation() {
        if (!hasActiveHammerRecord()) {
            QMessageBox::warning(self, QString::fromUtf8("结束本次激发"),
                                 QString::fromUtf8("当前还没有可结束的激发记录。"));
            return;
        }
        HistoryRecordLite& rec = history[activeHammerRecordIndex];
        if (rec.excitationEvents.empty() || rec.excitationEvents.back().endTime.isValid()) {
            QMessageBox::warning(self, QString::fromUtf8("结束本次激发"),
                                 QString::fromUtf8("请先记录本次激发。"));
            return;
        }
        ExcitationEventLite& event = rec.excitationEvents.back();
        event.endTime = QDateTime::currentDateTime();
        const QString csvPath = ensureSessionCsvPath();
        if (!writeSessionCsv(csvPath)) {
            event.endTime = {};
            QMessageBox::warning(self, QString::fromUtf8("结束本次激发"),
                                 QString::fromUtf8("CSV 文件写入失败：%1").arg(csvPath));
            return;
        }
        persistHistory();
        if (btnEndExcitation) btnEndExcitation->setEnabled(false);
        emit self->excitationRecorded(true);
        QMessageBox::information(self, QString::fromUtf8("结束本次激发"),
                                 QString::fromUtf8("本次激发结束时间已记录：%1\nCSV 导出字段将在下一步格式更新时写入。")
                                   .arg(event.endTime.toString(QStringLiteral("HH:mm:ss"))));
    }

    bool writeSessionCsv(const QString& filePath) const {
        const bool includeTimezone = !supplementaryCoordinates.empty();
        const int columnCount = includeTimezone ? 25 : 24;
        QSaveFile file(filePath);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
        QTextStream out(&file);
        out.setEncoding(QStringConverter::Utf8);
        out << "version,1";
        for (int i = 0; i < columnCount - 2; ++i) out << ',';
        out << '\n';
        QStringList headers{QStringLiteral("source"),QStringLiteral("X"),QStringLiteral("Y"),QStringLiteral("dis"),QStringLiteral("uuid"),QStringLiteral("start_year"),QStringLiteral("start_month"),QStringLiteral("start_day"),QStringLiteral("start_time"),QStringLiteral("start_unix_s"),QStringLiteral("end_year"),QStringLiteral("end_month"),QStringLiteral("end_day"),QStringLiteral("end_time"),QStringLiteral("end_unix_s"),QStringLiteral("excitation_X"),QStringLiteral("excitation_Y"),QStringLiteral("excitation_year"),QStringLiteral("excitation_month"),QStringLiteral("excitation_day"),QStringLiteral("excitation_time"),QStringLiteral("excitation_unix_s"),QStringLiteral("excitation_endtime"),QStringLiteral("excitation_end_unix_s")};
        if (includeTimezone) headers << QStringLiteral("timezone");
        out << headers.join(',') << '\n';
        const auto fillTime = [](QStringList& row, int col, const QDateTime& t) { if (!t.isValid()) return; row[col]=t.toString("yyyy"); row[col+1]=t.toString("MM"); row[col+2]=t.toString("dd"); row[col+3]=t.toString("HH:mm:ss"); row[col+4]=QString::number(t.toSecsSinceEpoch()); };
        const auto fillTimezone = [includeTimezone](QStringList& row) {
            if (!includeTimezone || row.size() < 25) return;
            const int offsetSeconds = QDateTime::currentDateTime().offsetFromUtc();
            const int offsetMinutes = offsetSeconds / 60;
            const QChar sign = offsetMinutes < 0 ? QLatin1Char('-') : QLatin1Char('+');
            const int absoluteMinutes = std::abs(offsetMinutes);
            row[24] = QStringLiteral("UTC%1%2:%3")
                .arg(sign)
                .arg(absoluteMinutes / 60, 2, 10, QLatin1Char('0'))
                .arg(absoluteMinutes % 60, 2, 10, QLatin1Char('0'));
        };
        const auto appendPointRow = [&out, columnCount, &fillTime, &fillTimezone](const QString& source,
                                                                                   const QString& uuid,
                                                                                   const uwb::Vec3& point,
                                                                                   const QDateTime& startTime,
                                                                                   const QDateTime& endTime) {
            QStringList row;
            row.fill(QString(), columnCount);
            row[0] = source;
            row[1] = QString::number(point.x, 'f', 6);
            row[2] = QString::number(point.y, 'f', 6);
            row[4] = uuid;
            fillTime(row, 5, startTime);
            fillTime(row, 10, endTime);
            fillTimezone(row);
            out << row.join(',') << '\n';
        };

        // 出图后先保存普通定位结果；补录时在新 CSV 中加入人工坐标。
        {
            const HistoryRecordLite* latestPosition = nullptr;
            for (size_t block = sessionHistoryStartIndex; block < history.size(); ++block) {
                if (!history[block].hasExcitationPoint) latestPosition = &history[block];
            }
            QSet<uint32_t> writtenAddrs;
            QSet<uint32_t> supplementaryAddrs;
            for (const auto& supplementary : supplementaryCoordinates) {
                supplementaryAddrs.insert(supplementary.first);
            }
            if (latestPosition) {
                for (size_t i = 0; i < latestPosition->stationAddrs.size()
                                    && i < latestPosition->result.stations.size(); ++i) {
                    const uint32_t addr = latestPosition->stationAddrs[i];
                    if (writtenAddrs.contains(addr) || supplementaryAddrs.contains(addr)) continue;
                    writtenAddrs.insert(addr);
                    appendPointRow(QStringLiteral("%1").arg(addr, 6, 16, QLatin1Char('0')).toUpper(),
                                   QStringLiteral("%1").arg(addr, 6, 16, QLatin1Char('0')).toUpper(),
                                   latestPosition->result.stations[i], latestPosition->startTime,
                                   latestPosition->endTime);
                }
                for (size_t i = 0; i < latestPosition->result.tagAddrs.size()
                                    && i < latestPosition->result.tags.size(); ++i) {
                    const uint32_t addr = latestPosition->result.tagAddrs[i];
                    if (writtenAddrs.contains(addr) || supplementaryAddrs.contains(addr)) continue;
                    writtenAddrs.insert(addr);
                    appendPointRow(QStringLiteral("%1").arg(addr, 6, 16, QLatin1Char('0')).toUpper(),
                                   QStringLiteral("%1").arg(addr, 6, 16, QLatin1Char('0')).toUpper(),
                                   latestPosition->result.tags[i], latestPosition->startTime,
                                   latestPosition->endTime);
                }
            }
            for (const auto& supplementary : supplementaryCoordinates) {
                const QString uuid = QStringLiteral("%1").arg(supplementary.first, 6, 16, QLatin1Char('0')).toUpper();
                appendPointRow(uuid, uuid, supplementary.second, {}, {});
            }
        }

        int sourceNumber = 0;
        for (size_t block = sessionHistoryStartIndex; block < history.size(); ++block) {
            const HistoryRecordLite& rec = history[block];
            if (!rec.hasExcitationPoint) continue;
            ++sourceNumber;
            std::vector<std::pair<uint32_t, uwb::Vec3>> nodes;
            QSet<uint32_t> nodeAddrs;
            for (size_t i=0; i<rec.stationAddrs.size() && i<rec.result.stations.size(); ++i) {
                nodes.push_back({rec.stationAddrs[i],rec.result.stations[i]});
                nodeAddrs.insert(rec.stationAddrs[i]);
            }
            for (size_t i=0; i<rec.result.tagAddrs.size() && i<rec.result.tags.size(); ++i) {
                nodes.push_back({rec.result.tagAddrs[i],rec.result.tags[i]});
                nodeAddrs.insert(rec.result.tagAddrs[i]);
            }
            if (includeTimezone) {
                for (const auto& supplementary : supplementaryCoordinates) {
                    const auto existing = std::find_if(nodes.begin(), nodes.end(), [&supplementary](const auto& node) {
                        return node.first == supplementary.first;
                    });
                    if (existing != nodes.end()) existing->second = supplementary.second;
                    else nodes.push_back(supplementary);
                }
            }
            const size_t rows = std::max<size_t>(1, std::max(nodes.size()+1, rec.excitationEvents.size()));
            for (size_t i=0; i<rows; ++i) {
                QStringList row; row.fill(QString(), columnCount);
                const uwb::Vec3 src = rec.excitationPoint;
                if (i == 0) { row[0]=QStringLiteral("src%1").arg(sourceNumber); row[1]=QString::number(src.x,'f',6); row[2]=QString::number(src.y,'f',6); row[4]=rec.excitationUuid; }
                else if (i-1 < nodes.size()) { const auto& node=nodes[i-1]; row[0]=QStringLiteral("%1").arg(node.first,6,16,QLatin1Char('0')).toUpper(); row[1]=QString::number(node.second.x,'f',6); row[2]=QString::number(node.second.y,'f',6); row[3]=QString::number(std::hypot(node.second.x-src.x,node.second.y-src.y),'f',6); row[4]=row[0]; }
                fillTime(row,5,rec.startTime); fillTime(row,10,rec.endTime);
                if (i < rec.excitationEvents.size()) { const auto& e=rec.excitationEvents[i]; row[15]=QString::number(e.point.x,'f',6); row[16]=QString::number(e.point.y,'f',6); fillTime(row,17,e.time); if (e.endTime.isValid()) { row[22]=e.endTime.toString("HH:mm:ss"); row[23]=QString::number(e.endTime.toSecsSinceEpoch()); } }
                fillTimezone(row);
                out << row.join(',') << '\n';
            }
        }
        return file.commit();
    }

    QString ensureSessionCsvPath() {
        if (sessionCsvPath.isEmpty()) sessionCsvPath = QDir(applicationRootPath()).filePath(QStringLiteral("history_%1.csv").arg(QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss")));
        return sessionCsvPath;
    }

    bool exportHistoryRecord(int index, const QString& filePath) override {
        Q_UNUSED(index);
        return writeSessionCsv(filePath);
    }

    void clearAllHistoryRecords() override {
        history.clear();
        sessionHistoryStartIndex = 0;
        QFile::remove(persistentHistoryFilePath());
    }

    void openHistory() {
        auto* dlg = new HistoryDialog(this, self);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        dlg->show();
    }

    // 拱形示意（照抄 MainWindow.cpp:220-241 的构造思路）：
    // 有解且约束为 Arch 时用真实数据渲染，否则默认示意。
    void openArchDemo() {
        ArchDemoParams params;
        if (hasLatest && config.mode == uwb::SurfaceMode::Arch) {
            params.H = config.surfaceH;
            params.A = config.surfaceA;
            params.B = config.surfaceB;
            params.wallY = config.wallY;
            params.stations = toQt(latest.stations);
            params.tags     = toQt(latest.tags);
            params.hasRealData = true;
            if (hasHammerPoint) {
                params.hammerPoint = toQt(hammerPoint);
                params.hasHammer = true;
            }
            auto* dlg = new ArchDemoDialog(params, self);
            dlg->setAttribute(Qt::WA_DeleteOnClose);
            dlg->show();
        } else {
            auto* dlg = new ArchDemoDialog(self);
            dlg->setAttribute(Qt::WA_DeleteOnClose);
            dlg->show();
        }
    }
};

// ============================ UwbView ============================

UwbView::UwbView(QWidget* parent) : QWidget(parent), d_(new Impl) {
    ensureResourcesInitialized();   // 保证静态库内 qrc 资源被链接进宿主 exe
    d_->self = this;
    d_->restoreHistory();
    d_->fullSolveTimer = new QTimer(this);
    d_->fullSolveTimer->setSingleShot(true);
    d_->fullSolveTimer->setInterval(kAutoFinalizeQuietMs);
    connect(d_->fullSolveTimer, &QTimer::timeout, this, [this]() { finalizeFull(); });

    // ---- 画图三件套装配 ----
    d_->scatter = new UwbScatterGraph(this);
    QWidget* scatterContainer = d_->scatter->getGraphContainer(this);
    auto* planarPage = new QWidget(this);
    auto* planarLayout = new QVBoxLayout(planarPage);
    planarLayout->setContentsMargins(0, 0, 0, 0);
    planarLayout->setSpacing(4);
    d_->planar  = new UwbPlanarGraph(planarPage);
    connect(d_->planar, &UwbPlanarGraph::devicePointClicked,
            this, &UwbView::devicePointClicked);
    connect(d_->scatter, &UwbScatterGraph::devicePointClicked,
            this, &UwbView::devicePointClicked);
    auto* chkLabMode = new QCheckBox(QString::fromUtf8("实验室模式"), planarPage);
    chkLabMode->setObjectName("fusionLab");
    planarLayout->addWidget(d_->planar, /*stretch=*/1);
#ifndef DSS_UWB_ONLY
    auto* planarFooter = new QHBoxLayout();
    planarFooter->addWidget(chkLabMode);
    planarFooter->addStretch();
    planarLayout->addLayout(planarFooter);
#endif
    connect(chkLabMode, &QCheckBox::toggled, d_->planar, &UwbPlanarGraph::setLabMode);
    connect(chkLabMode, &QCheckBox::toggled, this,[this](bool on){auto display=d_->liveDisplay.value("display").toObject();display.insert("labMode",on);d_->liveDisplay.insert("display",display);emit displayStateChanged();});

    d_->graphStack = new QStackedWidget(this);
    d_->graphStack->setObjectName("fusionGraphs");
    d_->graphStack->addWidget(scatterContainer);   // index 0
    d_->graphStack->addWidget(planarPage);         // index 1
#ifdef DSS_UWB_ONLY
    d_->graphStack->setCurrentWidget(planarPage);
#endif

    // ---- 控制条 ----
    d_->btnToggle3D = new QPushButton(QString::fromUtf8("切换 3D / 平面"), this);
    d_->btnHistory  = new QPushButton(QString::fromUtf8("历史记录"), this);
    connect(d_->btnHistory,  &QPushButton::clicked, this, [this]() { d_->openHistory(); });
    connect(d_->btnToggle3D, &QPushButton::clicked, this, [this]() {
        d_->graphStack->setCurrentIndex(d_->graphStack->currentIndex() == 0 ? 1 : 0);
    });
    auto* controls = new QHBoxLayout();
    controls->addWidget(d_->btnToggle3D);
#ifdef DSS_UWB_ONLY
    controls->addWidget(d_->btnHistory);
    auto* more = new QPushButton(QStringLiteral("更多"), this);
    more->setObjectName("fusionMore");
    auto* menu = new QMenu(more);
    menu->addAction(QStringLiteral("测距检查"), this, [this] { d_->showRangeDiagnostics(); });
    auto* debug = menu->addAction(QStringLiteral("Debug 模式"));
    debug->setObjectName("positionDebug");
    debug->setCheckable(true);
    connect(debug, &QAction::toggled, this, &UwbView::debugModeChanged);
    more->setMenu(menu);
    for (auto* button : {d_->btnToggle3D, d_->btnHistory, more}) {
        styleCompactMapButton(button);
    }
    controls->addWidget(more);
    controls->addWidget(chkLabMode);
    connect(d_->graphStack, &QStackedWidget::currentChanged, chkLabMode,
            [chkLabMode](int index) { chkLabMode->setVisible(index == 1); });
    controls->addStretch();

#else
    d_->btnArchDemo = new QPushButton(QString::fromUtf8("拱形示意"), this);
    d_->btnRangeCheck = new QPushButton(QString::fromUtf8("测距检查"), this);
    d_->btnSupplementary = new QPushButton(QString::fromUtf8("手动补录坐标"), this);
    d_->btnRecordExcitation = new QPushButton(QString::fromUtf8("记录本次激发"), this);
    d_->btnEndExcitation = new QPushButton(QString::fromUtf8("结束本次激发"), this);
    d_->btnEndExcitation->setEnabled(false);
    d_->debugCheck = new QCheckBox(QString::fromUtf8("Debug 模式"), this);
    d_->debugCheck->setToolTip(QString::fromUtf8("开启后输出锤击点测距、回包和激发状态详细日志"));
    connect(d_->debugCheck, &QCheckBox::toggled, this, [this](bool on) { emit debugModeChanged(on); });
    auto* hammerLabel = new QLabel(QString::fromUtf8("锤击点"), this);
    d_->hammerUuidBox = new QComboBox(this);
    d_->hammerUuidBox->setObjectName(QStringLiteral("hammerUuidBox"));
    d_->hammerUuidBox->setEditable(true);
    d_->hammerUuidBox->setMinimumWidth(190);
    d_->hammerUuidBox->setInsertPolicy(QComboBox::NoInsert);
    d_->hammerUuidBox->setPlaceholderText(QString::fromUtf8("选择或输入 UUID"));
    d_->hammerUuidBox->setToolTip(QString::fromUtf8("从在线设备选择，或输入 6 位十六进制 UUID；匹配最终坐标后立即设为 SRC。"));
    connect(d_->btnArchDemo, &QPushButton::clicked, this, [this]() { d_->openArchDemo(); });
    connect(d_->btnRangeCheck, &QPushButton::clicked, this, [this]() { d_->showRangeDiagnostics(); });
    connect(d_->btnSupplementary, &QPushButton::clicked, this, [this]() { emit supplementaryCoordinatesRequested(); });
    connect(d_->btnRecordExcitation, &QPushButton::clicked, this, [this]() { d_->recordCurrentExcitation(); });
    connect(d_->btnEndExcitation, &QPushButton::clicked, this, [this]() { d_->endCurrentExcitation(); });
    const auto applyHammerFromInput = [this](const QString& text) {
        const QString uuid = text.trimmed();
        static const QRegularExpression uuidPattern(QStringLiteral("^[0-9A-Fa-f]{6}$"));
        if (!uuidPattern.match(uuid).hasMatch()) return;
        emit hammerPointLocalizationRequested(uuid.toUpper());
    };
    connect(d_->hammerUuidBox, &QComboBox::activated, this, [this, applyHammerFromInput](int) {
        applyHammerFromInput(d_->hammerUuidBox->currentData().toString());
    });
    if (d_->hammerUuidBox->lineEdit()) {
        connect(d_->hammerUuidBox->lineEdit(), &QLineEdit::textEdited, this, applyHammerFromInput);
    }

    controls->addWidget(d_->btnArchDemo);
    controls->addWidget(d_->btnHistory);
    controls->addWidget(d_->btnRangeCheck);
    controls->addWidget(d_->btnSupplementary);
    controls->addSpacing(12);
    controls->addWidget(hammerLabel);
    controls->addWidget(d_->hammerUuidBox);
    controls->addWidget(d_->btnRecordExcitation);
    controls->addWidget(d_->btnEndExcitation);
    controls->addStretch();
    controls->addWidget(d_->debugCheck);
#endif
    d_->localizationStatus = new QLabel(this);
    d_->localizationStatus->setObjectName(QStringLiteral("uwbLocalizationStatus"));
    d_->localizationStatus->setVisible(false);
#ifndef DSS_UWB_ONLY
    controls->addWidget(d_->localizationStatus);
#endif

    // ---- 约束配置面板（库内自带，运行时切约束模式）----
    d_->panel = new ConstraintPanel(this);
    // 从 QSettings 恢复上次约束；没有则用面板默认（拱形）。同步进 d_->config。
    uwb::ConstraintConfig restored;
    if (loadConstraintFromSettings(restored)) {
        d_->panel->setConfig(restored);
    }
    d_->config = d_->panel->currentConfig();
    connect(d_->panel, &ConstraintPanel::configChanged, this,
            [this](const uwb::ConstraintConfig& cfg) { d_->applyConstraint(cfg); });

    auto* root = new QVBoxLayout(this);
#ifdef DSS_UWB_ONLY
    root->setContentsMargins(0, 0, 0, 0);
    d_->positioningControls = new QDialog(this);
    d_->positioningControls->setWindowTitle(QStringLiteral("定位操作"));
    auto* dialogLayout = new QVBoxLayout(d_->positioningControls);
    dialogLayout->setContentsMargins(0, 0, 0, 0);
    auto* scroll = new QScrollArea(d_->positioningControls);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    dialogLayout->addWidget(scroll);
    auto* content = new QWidget;
    scroll->setWidget(content);
    auto* operations = new QVBoxLayout(content);
    operations->addWidget(d_->panel);
    operations->addLayout(controls);
    auto* advancing = new QVBoxLayout;
    advancing->setObjectName(QStringLiteral("advancingStationControls"));
    operations->addLayout(advancing);
    operations->addWidget(d_->localizationStatus, 0, Qt::AlignRight);
    operations->addStretch();
    d_->positioningControls->resize(600, 450);
    d_->positioningButton = new PositioningButton(this);
    connect(d_->positioningButton, &QPushButton::clicked, this, &UwbView::showPositioningControls);
    connect(d_->graphStack, &QStackedWidget::currentChanged, d_->positioningButton, &QWidget::raise);
#else
    root->addWidget(d_->panel);
    root->addLayout(controls);
#endif
    root->addWidget(d_->graphStack, /*stretch=*/1);
}

UwbView::~UwbView() {
    delete d_;
}

#ifdef DSS_UWB_ONLY
void UwbView::showPositioningControls() {
    d_->positioningControls->showNormal();
    auto* button = d_->positioningButton;
    const QRect anchor(button->mapToGlobal(QPoint()), button->size());
    auto* screen = QGuiApplication::screenAt(anchor.center());
    const QRect area = (screen ? screen : button->screen())->availableGeometry();
    const QSize frame = d_->positioningControls->frameGeometry().size();
    const int below = anchor.bottom() + 5;
    const int y = below + frame.height() <= area.bottom() + 1 ? below : anchor.top() - 4 - frame.height();
    d_->positioningControls->move(
        qBound(area.left(), anchor.left(), std::max(area.left(), area.right()+1-frame.width())),
        qBound(area.top(), y, std::max(area.top(), area.bottom()+1-frame.height())));
    d_->positioningControls->raise();
    d_->positioningControls->activateWindow();
}

void UwbView::hidePositioningControls() {
    d_->positioningControls->hide();
}
#endif

void UwbView::setConfig(const uwb::ConstraintConfig& cfg,
                        const std::vector<uwb::Vec3>& stations,
                        const std::vector<uint32_t>& stationAddrs) {
    // 切回 UI 线程执行（对方可能在后台线程调）。
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, cfg, stations, stationAddrs]() {
            setConfig(cfg, stations, stationAddrs);
        }, Qt::QueuedConnection);
        return;
    }
    d_->fullSolveTimer->stop();
    d_->rangeSessionActive = false;
    d_->rangeSessionStartTime = {};
    d_->config = cfg;
    d_->stations = stations;
    d_->stationAddrs = stationAddrs;
    d_->solver.setConfig(cfg, stations, stationAddrs);
    d_->rangeInputs.clear();
    d_->hasConfig = true;
    auto current=d_->hasLatest?d_->latest:uwb::SolveResult{};current.stations=stations;d_->refreshGraphs(current);
    if (d_->panel) d_->panel->setConfig(cfg);   // 面板同步显示宿主下发的约束
}

void UwbView::setStations(const std::vector<uwb::Vec3>& stations,
                          const std::vector<uint32_t>& stationAddrs) {
    // 切回 UI 线程执行（宿主可能在后台线程调）。
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, stations, stationAddrs]() {
            setStations(stations, stationAddrs);
        }, Qt::QueuedConnection);
        return;
    }
    d_->fullSolveTimer->stop();
    d_->rangeSessionActive = false;
    d_->rangeSessionStartTime = {};
    // 只更新基站，约束用面板当前值（含 QSettings 恢复值）。宿主无需关心约束模式。
    d_->stations = stations;
    d_->stationAddrs = stationAddrs;
    d_->config = d_->panel ? d_->panel->currentConfig() : d_->config;
    d_->solver.setConfig(d_->config, stations, stationAddrs);
    d_->rangeInputs.clear();
    d_->hasConfig = true;
    auto current=d_->hasLatest?d_->latest:uwb::SolveResult{};current.stations=stations;d_->refreshGraphs(current);
}

void UwbView::setConstraintPanelVisible(bool visible) {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, visible]() {
            setConstraintPanelVisible(visible);
        }, Qt::QueuedConnection);
        return;
    }
    if (d_->panel) d_->panel->setVisible(visible);
}

void UwbView::feedRange(uint32_t a, uint32_t b, double meters) {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, a, b, meters]() {
            feedRange(a, b, meters);
        }, Qt::QueuedConnection);
        return;
    }
    if (!d_->hasConfig) return;   // 未配置基站，忽略（对方应先 setConfig）
    if (!std::isfinite(meters) || meters <= 0.0) return;  // 无效测距不进入本轮起止时间
    if (a == 0 || b == 0 || a == b) return;
    d_->rangeInputs.emplace_back(a, b, meters);
    if (d_->rangeInputs.size() > 20000) d_->rangeInputs.erase(d_->rangeInputs.begin());
    if (d_->excludedDeviceAddrs.count(a) || d_->excludedDeviceAddrs.count(b)) return;
    d_->cloudCoordinatesActive = false;
    if (!d_->rangeSessionActive) {
        d_->rangeSessionStartTime = QDateTime::currentDateTime();
        d_->rangeSessionActive = true;
    }
    if (d_->solver.feedRange(a, b, meters)) {
        d_->refreshSolution(d_->solver.latest());
    }
    d_->fullSolveTimer->start();  // 每条有效输入都顺延收尾，避免在一轮中途提前全量解算
}

void UwbView::feedCoordinates(const uwb::SolveResult& coords) {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, coords]() {
            feedCoordinates(coords);
        }, Qt::QueuedConnection);
        return;
    }
    d_->fullSolveTimer->stop();   // 云端坐标模式不应被本地延时收尾覆盖
    d_->cloudCoordinatesActive = true;
    d_->refreshSolution(coords);
    // 云端每次下发的是已经完成的一组坐标，收到即作为最终出图保存。
    d_->archiveFinal(coords, QDateTime::currentDateTime());
}

bool UwbView::setSupplementaryCoordinates(const std::vector<uint32_t>& tagAddrs,
                                          const std::vector<uwb::Vec3>& coordinates,
                                          QString* errorText) {
    if (errorText) errorText->clear();
    if (QThread::currentThread() != this->thread()) {
        bool result = false;
        QString localError;
        const bool invoked = QMetaObject::invokeMethod(this, [this, &tagAddrs, &coordinates, &result, &localError]() {
            result = setSupplementaryCoordinates(tagAddrs, coordinates, &localError);
        }, Qt::BlockingQueuedConnection);
        if (!invoked && errorText) *errorText = QStringLiteral("无法切换到 UWB 界面线程保存补录点。");
        else if (!result && errorText) *errorText = localError;
        return invoked && result;
    }
    const auto previousCoordinates = d_->supplementaryCoordinates;
    const QString previousCsvPath = d_->sessionCsvPath;
    d_->supplementaryCoordinates.clear();
    d_->mapSessionId=QUuid::createUuid().toString(QUuid::WithoutBraces);
    d_->liveDisplay.insert("points",QJsonArray{});
    d_->publishHammer();
    const size_t count = std::min(tagAddrs.size(), coordinates.size());
    d_->supplementaryCoordinates.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (tagAddrs[i] == 0) continue;
        d_->supplementaryCoordinates.emplace_back(tagAddrs[i], coordinates[i]);
    }
    if (!d_->supplementaryCoordinates.empty()) {
        if (d_->sessionCsvPath.trimmed().isEmpty()) {
            d_->supplementaryCoordinates = previousCoordinates;
            if (errorText) *errorText = QStringLiteral("当前 UWB 会话尚未设置 CSV 路径，无法保存补录点。");
            return false;
        }
        const QFileInfo historyFile(d_->sessionCsvPath);
        const QString sessionDirectory = historyFile.absolutePath();
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz"));
        QString mergedCsvPath = QDir(sessionDirectory).filePath(
            QStringLiteral("history_%1_supplementary.csv").arg(stamp));
        for (int suffix = 1; QFileInfo::exists(mergedCsvPath); ++suffix) {
            mergedCsvPath = QDir(sessionDirectory).filePath(
                QStringLiteral("history_%1_supplementary_%2.csv").arg(stamp).arg(suffix));
        }
        if (!d_->writeSessionCsv(mergedCsvPath)) {
            d_->supplementaryCoordinates = previousCoordinates;
            d_->sessionCsvPath = previousCsvPath;
            if (errorText) *errorText = QStringLiteral("无法写入合并后的补录与定位记录：%1").arg(mergedCsvPath);
            return false;
        }
        d_->sessionCsvPath = mergedCsvPath;
    }
    if (d_->hasLatest) {
        d_->refreshGraphs(d_->latest);
    } else if (!d_->stations.empty()) {
        uwb::SolveResult partial;
        partial.stations = d_->stations;
        d_->refreshGraphs(partial);
    }
    return true;
}

void UwbView::showRangeDiagnostics() {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this]() { showRangeDiagnostics(); }, Qt::QueuedConnection);
        return;
    }
    d_->showRangeDiagnostics();
}

void UwbView::setHammerPoint(const uwb::Vec3& point) {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, point]() {
            setHammerPoint(point);
        }, Qt::QueuedConnection);
        return;
    }
    d_->hammerPoint = point;
    d_->hasHammerPoint = true;
    d_->hammerPointSetTime = QDateTime::currentDateTime();
    d_->refreshHammerPoint();
    d_->publishHammer();
}

void UwbView::setHammerPointForUuid(const std::string& uuid, const uwb::Vec3& point) {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, uuid, point]() { setHammerPointForUuid(uuid, point); }, Qt::QueuedConnection);
        return;
    }
    d_->currentHammerUuid = QString::fromStdString(uuid).trimmed().toUpper();
    setHammerPoint(point);
    if (d_->hasLatest) d_->refreshGraphs(d_->latest);

    // 每次定位成功新建一个锤击专属块；同一 history CSV 可含 src1、src2……，
    // 但每个块只保存这一锤击点的激发，不能与上一次混写。
    HistoryRecordLite rec;
    if (!d_->history.empty()) {
        const HistoryRecordLite& latestRecord = d_->history.back();
        rec.result = latestRecord.result;
        rec.stationAddrs = latestRecord.stationAddrs;
        rec.startTime = latestRecord.startTime;
        rec.endTime = latestRecord.endTime;
    } else {
        rec.result = d_->latest;
        rec.stationAddrs = d_->stationAddrs;
        rec.startTime = QDateTime::currentDateTime();
        rec.endTime = rec.startTime;
    }
    rec.timestamp = formatHistoryTimestamp(QDateTime::currentDateTime());
    rec.excitationPoint = point;
    rec.excitationUuid = d_->currentHammerUuid;
    rec.hasExcitationPoint = true;
    d_->history.push_back(std::move(rec));
    d_->activeHammerRecordIndex = d_->history.size() - 1;
    d_->persistHistory();
    d_->writeSessionCsv(d_->ensureSessionCsvPath());
}

void UwbView::beginNewMeasurementSession(const std::string& sessionDirectory) {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, sessionDirectory]() {
            beginNewMeasurementSession(sessionDirectory);
        }, Qt::QueuedConnection);
        return;
    }

    const QString directory = QString::fromStdString(sessionDirectory).trimmed();
    if (!directory.isEmpty()) QDir().mkpath(directory);

    if (d_->fullSolveTimer) d_->fullSolveTimer->stop();
    d_->rangeSessionActive = false;
    d_->rangeSessionStartTime = {};
    if (d_->hasConfig) d_->solver.setConfig(d_->config, d_->stations, d_->stationAddrs);
#ifdef DSS_UWB_ONLY
    d_->localPeers.clear();
#endif
    d_->rangeInputs.clear();
    d_->latest = {};
    d_->lastSolveMs = 0;
    d_->hasLatest = false;
    d_->hammerPoint = {};
    d_->hasHammerPoint = false;
    d_->hammerPointSetTime = {};
    d_->currentHammerUuid.clear();
    d_->supplementaryCoordinates.clear();
    d_->mapSessionId=QUuid::createUuid().toString(QUuid::WithoutBraces);
    d_->liveDisplay.insert("points",QJsonArray{});
    d_->publishHammer();
    d_->sessionHistoryStartIndex = d_->history.size();
    d_->activeHammerRecordIndex = std::numeric_limits<size_t>::max();
    d_->sessionCsvPath.clear();
    if (d_->btnEndExcitation) d_->btnEndExcitation->setEnabled(false);
    if (d_->scatter) d_->scatter->updateData({}, {}, {}, {}, {});
    if (d_->planar) d_->planar->updateData({}, {}, {}, {}, {});
    d_->refreshHammerPoint();

    const QString root = directory.isEmpty() ? applicationRootPath() : directory;
    d_->sessionCsvPath = QDir(root).filePath(
        QStringLiteral("history_%1.csv").arg(QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss_zzz")));
}

void UwbView::setOnlineDeviceUuids(const std::vector<std::string>& uuids) {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, uuids]() { setOnlineDeviceUuids(uuids); }, Qt::QueuedConnection);
        return;
    }
    static const QRegularExpression uuidPattern(QStringLiteral("^[0-9A-Fa-f]{6}$"));
    QStringList normalized;
    for (const std::string& raw : uuids) {
        const QString value = QString::fromStdString(raw).trimmed();
        if (!uuidPattern.match(value).hasMatch() || normalized.contains(value, Qt::CaseSensitive)) continue;
        normalized.push_back(value);
    }
    d_->onlineDeviceUuids = normalized;
}

void UwbView::setHammerCandidates(const std::vector<std::string>& uuids,
                                  const std::vector<std::string>& identities) {
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(this, [this, uuids, identities]() { setHammerCandidates(uuids, identities); }, Qt::QueuedConnection);
        return;
    }
    if (!d_->hammerUuidBox) return;
    QStringList next;
    QStringList newIdentities;
    for (size_t i = 0; i < uuids.size(); ++i) {
        const QString uuid = QString::fromStdString(uuids[i]).trimmed().toUpper();
        if (!QRegularExpression(QStringLiteral("^[0-9A-F]{6}$")).match(uuid).hasMatch() || next.contains(uuid)) continue;
        next << uuid;
        newIdentities << (i < identities.size() ? QString::fromStdString(identities[i]) : QString());
    }
    QStringList oldIdentities;
    for (int i = 1; i < d_->hammerUuidBox->count(); ++i)
        oldIdentities << d_->hammerUuidBox->itemData(i, Qt::UserRole + 1).toString();
    const QString typedNow = d_->hammerUuidBox->currentText().trimmed().toUpper();
    const bool invalidManual = d_->hammerUuidBox->currentData().toString().isEmpty()
        && QRegularExpression(QStringLiteral("^[0-9A-F]{6}$")).match(typedNow).hasMatch()
        && !d_->onlineDeviceUuids.contains(typedNow);
    if (next == d_->hammerCandidateUuids && newIdentities == oldIdentities && !invalidManual) return;
    const QString selected = d_->hammerUuidBox->currentData().toString();
    const QString selectedIdentity = d_->hammerUuidBox->currentData(Qt::UserRole + 1).toString();
    const QString typed = d_->hammerUuidBox->currentText().trimmed().toUpper();
    const bool keepManual = selected.isEmpty() && d_->onlineDeviceUuids.contains(typed);
    const QSignalBlocker blocker(d_->hammerUuidBox);
    d_->hammerUuidBox->clear();
    d_->hammerUuidBox->addItem(QString::fromUtf8("请选择锤击点 UUID"), QString());
    for (int i = 0; i < next.size(); ++i) {
        d_->hammerUuidBox->addItem(next[i], next[i]);
        d_->hammerUuidBox->setItemData(i + 1, i < newIdentities.size() ? newIdentities[i] : QString(), Qt::UserRole + 1);
        d_->hammerUuidBox->setItemData(i + 1, i < newIdentities.size() ? newIdentities[i] : QString(), Qt::ToolTipRole);
    }
    const int index = d_->hammerUuidBox->findData(selected);
    if (!selected.isEmpty() && index > 0 && d_->hammerUuidBox->itemData(index, Qt::UserRole + 1).toString().compare(selectedIdentity, Qt::CaseInsensitive) == 0)
        d_->hammerUuidBox->setCurrentIndex(index);
    else if (keepManual) d_->hammerUuidBox->setEditText(typed);
    else d_->hammerUuidBox->setCurrentIndex(0);
    d_->hammerCandidateUuids = next;
}

void UwbView::setExcludedDeviceAddrs(const std::vector<uint32_t>& addrs) {
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(this, [this, addrs]() { setExcludedDeviceAddrs(addrs); }, Qt::QueuedConnection);
        return;
    }
    const std::set<uint32_t> next(addrs.begin(), addrs.end());
    if (next == d_->excludedDeviceAddrs) return;
    d_->excludedDeviceAddrs = next;
    if (!d_->hasConfig || d_->rangeInputs.empty() || d_->cloudCoordinatesActive) return;
    d_->fullSolveTimer->stop();
    d_->solver.setConfig(d_->config, d_->stations, d_->stationAddrs);
    for (const auto& item : d_->rangeInputs) {
        const auto [a, b, meters] = item;
        if (!next.count(a) && !next.count(b)) d_->solver.feedRange(a, b, meters);
    }
    uwb::SolveResult rebuilt = d_->solver.finalizeFull();
    if (rebuilt.stations.empty()) rebuilt.stations = d_->stations;
    d_->refreshSolution(rebuilt);
}

void UwbView::setLocalizationStatus(const QString& summary, const QString& details) {
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(this, [this, summary, details]() { setLocalizationStatus(summary, details); }, Qt::QueuedConnection);
        return;
    }
    if (!d_->localizationStatus) return;
    d_->localizationStatus->setText(summary);
    d_->localizationStatus->setToolTip(details);
    d_->localizationStatus->setVisible(!summary.isEmpty());
}

#ifdef DSS_UWB_ONLY
void UwbView::recordLocalRange(uint32_t a,uint32_t b) {
    if (a && b && a != b) {
        d_->localPeers[a].insert(b);
        d_->localPeers[b].insert(a);
    }
}

QJsonArray UwbView::displayedDevicePoints() const {
    return d_->historyDisplayed ? d_->historyPoints : d_->liveDisplay.value("points").toArray();
}

void UwbView::setAdvancingStations(const QJsonArray& stations) {
    if (d_->advancingStations == stations) return;
    d_->advancingStations = stations;
    if (!d_->historyDisplayed) showLiveAdvancingStations();
}

void UwbView::setRemeasurePreview(const QJsonArray& stations, bool active) {
    if (d_->remeasurePreviewActive == active && d_->remeasurePreview == stations) return;
    d_->remeasurePreviewActive = active;
    d_->remeasurePreview = stations;
    if (!d_->historyDisplayed) showLiveAdvancingStations();
}

void UwbView::archiveFusionMap() {
    uwb::SolveResult frame;
    frame.stations=d_->stations;
    for(const auto item:d_->advancingStations){
        const auto point=item.toObject();
        if(point["confirmed"].toBool()&&!point["robot"].toBool())continue;
        frame.tags.emplace_back(point["x"].toDouble(),point["y"].toDouble(),point["z"].toDouble());
        frame.tagAddrs.push_back(point["uuid"].toString().toUInt(nullptr,16));
        frame.tagErrors.push_back(0);frame.tagConnectionCounts.push_back(0);
    }
    if(!frame.stations.empty()||!frame.tags.empty())d_->archiveFinal(frame,QDateTime::currentDateTime());
}

void UwbView::showLiveAdvancingStations() {
    auto current = d_->hasLatest ? d_->latest : uwb::SolveResult{};
    if (current.stations.empty()) current.stations = d_->stations;
    d_->refreshGraphs(current);
}
#endif

bool UwbView::isHistoryDisplayed() const { return d_->historyDisplayed; }

uwb::ConfigExport UwbView::exportConfig() const {
    // 约束取面板当前值（用户现场切换后的最新值）；无面板时回退到已存 config。
    // 基站取最近一次 setConfig/setStations 下发的坐标与地址。
    // 只读组装，不发送（库不碰网络）。宿主拿去拼 kind=config 的 payload 发云端。
    uwb::ConfigExport out;
    out.constraint    = d_->panel ? d_->panel->currentConfig() : d_->config;
    out.modeText      = surfaceModeToString(out.constraint.mode);
    out.stations      = d_->stations;
    out.stationAddrs  = d_->stationAddrs;
    out.ready         = !d_->stations.empty() && d_->stations.size() == d_->stationAddrs.size();
    return out;
}

void UwbView::finalizeFull() {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this]() { finalizeFull(); }, Qt::QueuedConnection);
        return;
    }
    d_->fullSolveTimer->stop();
    if (!d_->hasConfig) return;
    const QDateTime sessionStart = d_->rangeSessionStartTime;
    const bool hadActiveSession = d_->rangeSessionActive;
    d_->rangeSessionActive = false;
    d_->rangeSessionStartTime = {};
    uwb::SolveResult r = d_->solver.finalizeFull();
    if (!r.tags.empty() || !r.stations.empty()) {
        d_->refreshSolution(r);
        if (hadActiveSession) d_->archiveFinal(r, sessionStart);
    }
    if (hadActiveSession) emit localizationFinalized();
}

void UwbView::setDevicePointMarks(const QString& selected, const QSet<QString>& verified) {
    d_->planar->setPointMarks(selected, verified);
    d_->scatter->setPointMarks(selected, verified);
}

QJsonObject UwbView::exportDisplayState() const {
    auto state=d_->liveDisplay;state.insert("sessionId",d_->mapSessionId);return state;
}

QImage UwbView::exportDisplayImage() const {
    // A live planar canvas grab is synchronous even when its paint was pending.
    // Never capture a historical replay, and let the host render the business model instead.
    if(d_->historyDisplayed || !d_->planar || d_->planar->width()<200 || d_->planar->height()<150 || d_->planar->width()>4096 || d_->planar->height()>4096)return {};
    QImage image(d_->planar->size(),QImage::Format_ARGB32);image.fill(Qt::white);d_->planar->render(&image);return image;
}
