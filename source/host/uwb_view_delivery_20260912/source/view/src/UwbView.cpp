// UwbView.cpp —— 交付物 2 的实现。
// 组合画图三件套（UwbScatterGraph / UwbPlanarGraph / ArchDemoDialog）+ P2 的 IncrementalSolver，
// 对外提供 feedRange（本地解算）/ feedCoordinates（云端只画图）两入口。
// PImpl：所有 Qt / Eigen / 内部类型都藏在此 .cpp，UwbView.h 对外只标准 C++ 类型。

#include "UwbView.h"

#include "UwbScatterGraph.h"
#include "UwbPlanarGraph.h"
#include "ArchDemoDialog.h"
#include "HistoryDialog.h"
#include "IHistoryProvider.h"
#include "ConstraintPanel.h"

#include "uwb/IncrementalSolver.h"

#include <QDateTime>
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
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <QVector3D>
#include <QWidget>

#include <cstddef>
#include <cmath>
#include <algorithm>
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
    QPushButton*     btnRecordExcitation = nullptr;
    QPushButton*     btnEndExcitation = nullptr;
    QCheckBox*       debugCheck = nullptr;
    QComboBox*       hammerUuidBox = nullptr;

    // 解算
    uwb::IncrementalSolver solver;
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
    uwb::Vec3        hammerPoint;
    bool             hasHammerPoint = false;
    QDateTime        hammerPointSetTime;

    // 一轮本地测距由第一包有效测距开始，并在静默 2 秒后收尾。增量解只用于刷新图，
    // 不写入历史；只有收尾后的最终图会生成一条可导出的历史记录。
    QDateTime        rangeSessionStartTime;
    bool             rangeSessionActive = false;

    // 历史记录
    std::vector<HistoryRecordLite> history;
    QStringList               onlineDeviceUuids;
    QString                   sessionCsvPath;
    QString                   currentHammerUuid;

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
    void refreshGraphs(const uwb::SolveResult& r,
                       const std::vector<uint32_t>* stationAddrsOverride = nullptr) {
        const std::vector<QVector3D> stations = toQt(r.stations);
        const std::vector<QVector3D> tags     = toQt(r.tags);
        // 画图类的 nodeAddrs 约定是：先全部基站，再全部从机。
        // SolveResult 只保存从机地址，因此必须在 view 层补齐基站地址；
        // 直接传 r.tagAddrs 会把前 N 个从机地址错标到基站上，并使从机标签整体错位。
        std::vector<uint32_t> orderedNodeAddrs = stationAddrsOverride ? *stationAddrsOverride : stationAddrs;
        orderedNodeAddrs.insert(orderedNodeAddrs.end(), r.tagAddrs.begin(), r.tagAddrs.end());

        if (scatter) {
            scatter->updateData(stations, tags, r.tagErrors, orderedNodeAddrs, r.tagConnectionCounts);
        }
        if (planar) {
            planar->updateData(stations, tags, r.tagErrors, orderedNodeAddrs, r.tagConnectionCounts);
        }
        refreshHammerPoint();
        latest = r;
        hasLatest = true;
    }

    void showRangeDiagnostics() {
        uwb::RangeParticipationReport report = solver.rangeParticipationReport();
        // 若当前实例只接收云端坐标、没有本地原始测距，回退到云端随坐标回传的报告。
        if (report.devices.empty() && hasLatest && !latest.rangeReport.devices.empty()) {
            report = latest.rangeReport;
        }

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
        refreshGraphs(displayResult, &displayStationAddrs);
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
                refreshGraphs(r);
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
        rec.excitationPoint = hammerPoint;
        rec.hasExcitationPoint = hasHammerPoint;
        rec.excitationTime = hammerPointSetTime;
        history.push_back(std::move(rec));
        persistHistory();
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
        hammerPoint = rec.excitationPoint;
        hammerPointSetTime = rec.excitationTime;
        hasHammerPoint = rec.hasExcitationPoint;
        refreshGraphs(displayResult, &displayStationAddrs);   // 重看该轮坐标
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
        if (history.empty() && currentHammerUuid.isEmpty()) {
            QMessageBox::warning(self, QString::fromUtf8("记录激发"), QString::fromUtf8("请先选择并成功定位锤击点。")); return;
        }
        if (history.empty()) { HistoryRecordLite seed; seed.timestamp=formatHistoryTimestamp(QDateTime::currentDateTime()); seed.startTime=QDateTime::currentDateTime(); seed.endTime=seed.startTime; seed.excitationPoint=hammerPoint; seed.excitationUuid=currentHammerUuid; seed.hasExcitationPoint=true; history.push_back(seed); }

        HistoryRecordLite& rec = history.back();
        const QString uuid = currentHammerUuid.isEmpty() ? rec.excitationUuid.trimmed() : currentHammerUuid;
        if (!currentHammerUuid.isEmpty()) { rec.excitationUuid=uuid; rec.excitationPoint=hammerPoint; rec.hasExcitationPoint=true; }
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
        QMessageBox::information(self, QString::fromUtf8("记录激发"),
                                 QString::fromUtf8("本次激发已记录到：\n%1").arg(csvPath));
    }

    void endCurrentExcitation() {
        if (history.empty()) {
            QMessageBox::warning(self, QString::fromUtf8("结束本次激发"),
                                 QString::fromUtf8("当前还没有可结束的激发记录。"));
            return;
        }
        HistoryRecordLite& rec = history.back();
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
        QMessageBox::information(self, QString::fromUtf8("结束本次激发"),
                                 QString::fromUtf8("本次激发结束时间已记录：%1\nCSV 导出字段将在下一步格式更新时写入。")
                                   .arg(event.endTime.toString(QStringLiteral("HH:mm:ss"))));
    }

    bool writeSessionCsv(const QString& filePath) const {
        QSaveFile file(filePath);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
        QTextStream out(&file);
        out << "version,1";
        for (int i = 0; i < 22; ++i) out << ',';
        out << '\n';
        const QStringList headers{QStringLiteral("source"),QStringLiteral("X"),QStringLiteral("Y"),QStringLiteral("dis"),QStringLiteral("uuid"),QStringLiteral("start_year"),QStringLiteral("start_month"),QStringLiteral("start_day"),QStringLiteral("start_time"),QStringLiteral("start_unix_s"),QStringLiteral("end_year"),QStringLiteral("end_month"),QStringLiteral("end_day"),QStringLiteral("end_time"),QStringLiteral("end_unix_s"),QStringLiteral("excitation_X"),QStringLiteral("excitation_Y"),QStringLiteral("excitation_year"),QStringLiteral("excitation_month"),QStringLiteral("excitation_day"),QStringLiteral("excitation_time"),QStringLiteral("excitation_unix_s"),QStringLiteral("excitation_endtime"),QStringLiteral("excitation_end_unix_s")};
        out << headers.join(',') << '\n';
        const auto fillTime = [](QStringList& row, int col, const QDateTime& t) { if (!t.isValid()) return; row[col]=t.toString("yyyy"); row[col+1]=t.toString("MM"); row[col+2]=t.toString("dd"); row[col+3]=t.toString("HH:mm:ss"); row[col+4]=QString::number(t.toSecsSinceEpoch()); };
        for (size_t block = 0; block < history.size(); ++block) {
            const HistoryRecordLite& rec = history[block];
            std::vector<std::pair<uint32_t, uwb::Vec3>> nodes;
            for (size_t i=0; i<rec.stationAddrs.size() && i<rec.result.stations.size(); ++i) nodes.push_back({rec.stationAddrs[i],rec.result.stations[i]});
            for (size_t i=0; i<rec.result.tagAddrs.size() && i<rec.result.tags.size(); ++i) nodes.push_back({rec.result.tagAddrs[i],rec.result.tags[i]});
            const size_t rows = std::max<size_t>(1, std::max(nodes.size()+1, rec.excitationEvents.size()));
            for (size_t i=0; i<rows; ++i) {
                QStringList row; row.fill(QString(), 24);
                const uwb::Vec3 src = rec.excitationPoint;
                if (i == 0) { row[0]=QStringLiteral("src%1").arg(static_cast<int>(block+1)); row[1]=QString::number(src.x,'f',6); row[2]=QString::number(src.y,'f',6); row[4]=rec.excitationUuid; }
                else if (i-1 < nodes.size()) { const auto& node=nodes[i-1]; row[0]=QStringLiteral("%1").arg(node.first,6,16,QLatin1Char('0')).toUpper(); row[1]=QString::number(node.second.x,'f',6); row[2]=QString::number(node.second.y,'f',6); row[3]=QString::number(std::hypot(node.second.x-src.x,node.second.y-src.y),'f',6); row[4]=row[0]; }
                fillTime(row,5,rec.startTime); fillTime(row,10,rec.endTime);
                if (i < rec.excitationEvents.size()) { const auto& e=rec.excitationEvents[i]; row[15]=QString::number(e.point.x,'f',6); row[16]=QString::number(e.point.y,'f',6); fillTime(row,17,e.time); if (e.endTime.isValid()) { row[22]=e.endTime.toString("HH:mm:ss"); row[23]=QString::number(e.endTime.toSecsSinceEpoch()); } }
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
    d_->planar  = new UwbPlanarGraph(this);

    d_->graphStack = new QStackedWidget(this);
    d_->graphStack->addWidget(scatterContainer);   // index 0
    d_->graphStack->addWidget(d_->planar);         // index 1
    d_->graphStack->setCurrentIndex(0);

    // ---- 控制条 ----
    d_->btnToggle3D = new QPushButton(QString::fromUtf8("切换 3D / 平面"), this);
    d_->btnArchDemo = new QPushButton(QString::fromUtf8("拱形示意"), this);
    d_->btnHistory  = new QPushButton(QString::fromUtf8("历史记录"), this);
    d_->btnRangeCheck = new QPushButton(QString::fromUtf8("测距检查"), this);
    d_->btnRecordExcitation = new QPushButton(QString::fromUtf8("记录本次激发"), this);
    d_->btnEndExcitation = new QPushButton(QString::fromUtf8("结束本次激发"), this);
    d_->btnEndExcitation->setEnabled(false);
    d_->debugCheck = new QCheckBox(QString::fromUtf8("Debug 模式"), this);
    d_->debugCheck->setToolTip(QString::fromUtf8("开启后输出锤击点测距、回包和激发状态详细日志"));
    connect(d_->debugCheck, &QCheckBox::toggled, this, [this](bool on) { emit debugModeChanged(on); });
    auto* hammerLabel = new QLabel(QString::fromUtf8("锤击点"), this);
    d_->hammerUuidBox = new QComboBox(this);
    d_->hammerUuidBox->setEditable(true);
    d_->hammerUuidBox->setMinimumWidth(190);
    d_->hammerUuidBox->setInsertPolicy(QComboBox::NoInsert);
    d_->hammerUuidBox->setPlaceholderText(QString::fromUtf8("选择或输入 UUID"));
    d_->hammerUuidBox->setToolTip(QString::fromUtf8("从在线设备选择，或输入 6 位十六进制 UUID；匹配最终坐标后立即设为 SRC。"));
    connect(d_->btnToggle3D, &QPushButton::clicked, this, [this]() {
        d_->graphStack->setCurrentIndex(d_->graphStack->currentIndex() == 0 ? 1 : 0);
    });
    connect(d_->btnArchDemo, &QPushButton::clicked, this, [this]() { d_->openArchDemo(); });
    connect(d_->btnHistory,  &QPushButton::clicked, this, [this]() { d_->openHistory(); });
    connect(d_->btnRangeCheck, &QPushButton::clicked, this, [this]() { d_->showRangeDiagnostics(); });
    connect(d_->btnRecordExcitation, &QPushButton::clicked, this, [this]() { d_->recordCurrentExcitation(); });
    connect(d_->btnEndExcitation, &QPushButton::clicked, this, [this]() { d_->endCurrentExcitation(); });
    const auto applyHammerFromInput = [this](const QString& text) {
        const QString uuid = text.trimmed();
        static const QRegularExpression uuidPattern(QStringLiteral("^[0-9A-Fa-f]{6}$"));
        if (!uuidPattern.match(uuid).hasMatch()) return;
        emit hammerPointLocalizationRequested(uuid.toUpper());
    };
    connect(d_->hammerUuidBox, &QComboBox::activated, this, [this, applyHammerFromInput](int) {
        applyHammerFromInput(d_->hammerUuidBox->currentText());
    });
    if (d_->hammerUuidBox->lineEdit()) {
        connect(d_->hammerUuidBox->lineEdit(), &QLineEdit::textEdited, this, applyHammerFromInput);
    }

    auto* controls = new QHBoxLayout();
    controls->addWidget(d_->btnToggle3D);
    controls->addWidget(d_->btnArchDemo);
    controls->addWidget(d_->btnHistory);
    controls->addWidget(d_->btnRangeCheck);
    controls->addSpacing(12);
    controls->addWidget(hammerLabel);
    controls->addWidget(d_->hammerUuidBox);
    controls->addWidget(d_->btnRecordExcitation);
    controls->addWidget(d_->btnEndExcitation);
    controls->addWidget(d_->debugCheck);
    controls->addStretch();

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
    root->addWidget(d_->panel);
    root->addLayout(controls);
    root->addWidget(d_->graphStack, /*stretch=*/1);
}

UwbView::~UwbView() {
    delete d_;
}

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
    d_->hasConfig = true;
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
    d_->hasConfig = true;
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
    if (!d_->rangeSessionActive) {
        d_->rangeSessionStartTime = QDateTime::currentDateTime();
        d_->rangeSessionActive = true;
    }
    if (d_->solver.feedRange(a, b, meters)) {
        d_->refreshGraphs(d_->solver.latest());   // 满 6 台出新解，刷图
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
    d_->refreshGraphs(coords);   // 云端已算好，直接画
    // 云端每次下发的是已经完成的一组坐标，收到即作为最终出图保存。
    d_->archiveFinal(coords, QDateTime::currentDateTime());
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
}

void UwbView::setHammerPointForUuid(const std::string& uuid, const uwb::Vec3& point) {
    d_->currentHammerUuid = QString::fromStdString(uuid).trimmed().toUpper();
    setHammerPoint(point);
}

void UwbView::setOnlineDeviceUuids(const std::vector<std::string>& uuids) {
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, uuids]() { setOnlineDeviceUuids(uuids); }, Qt::QueuedConnection);
        return;
    }
    if (!d_->hammerUuidBox) return;

    static const QRegularExpression uuidPattern(QStringLiteral("^[0-9A-Fa-f]{6}$"));
    QStringList normalized;
    for (const std::string& raw : uuids) {
        const QString value = QString::fromStdString(raw).trimmed();
        if (!uuidPattern.match(value).hasMatch() || normalized.contains(value, Qt::CaseSensitive)) continue;
        normalized.push_back(value);
    }
    if (normalized == d_->onlineDeviceUuids) return;

    const QString currentText = d_->hammerUuidBox->currentText();
    const QSignalBlocker blocker(d_->hammerUuidBox);
    d_->onlineDeviceUuids = normalized;
    d_->hammerUuidBox->clear();
    d_->hammerUuidBox->addItems(normalized);
    d_->hammerUuidBox->setEditText(currentText);
}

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
        d_->refreshGraphs(r);
        if (hadActiveSession) d_->archiveFinal(r, sessionStart);
    }
}
