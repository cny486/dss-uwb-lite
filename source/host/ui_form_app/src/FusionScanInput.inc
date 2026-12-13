// Included by FusionScan.inc; keep the wider legacy project validator separate.
#include <QApplication>
#include <QAbstractSpinBox>
#include <QComboBox>
#include <QKeyEvent>
#include <QPointer>
#include <QTimer>
#include <QGridLayout>
#include <functional>

namespace {
const QRegularExpression& scannerPattern() {
    static const QRegularExpression pattern(QStringLiteral("\\ADSS-(?:[0-9]{4}-[0-9]{4}-P|UWB-[BD])-[0-9]{6}\\z"));
    return pattern;
}

class FusionScanFilter final : public QObject {
public:
    FusionScanFilter(QWidget* owner, QWidget* window, QLineEdit* input,
                     std::function<bool()> enabled, std::function<void(QString)> submit)
        : QObject(owner), window_(window), input_(input), enabled_(enabled), submit_(submit) {
        gap_.setSingleShot(true);
        connect(&gap_, &QTimer::timeout, this, [this] {
            if (!active()) { reset(); return; }
            if (complete()) finish();
            else if (target_.data()!=input_ && buffer_.startsWith("DSS-")) reset();
            else replay();
        });
        qApp->installEventFilter(this);
    }
    void reset() { gap_.stop(); buffer_.clear(); held_.clear(); target_.clear(); }
    bool active() const {
        if (QApplication::activeWindow()!=window_ || QApplication::activePopupWidget() ||
            QApplication::activeModalWidget() || !enabled_()) return false;
        auto* w=QApplication::focusWidget();
        if (!w || w==input_) return true;
        auto* combo=qobject_cast<QComboBox*>(w);
        return !qobject_cast<QLineEdit*>(w) && !qobject_cast<QAbstractSpinBox*>(w) &&
               !w->inherits("QTextEdit") && !w->inherits("QPlainTextEdit") && !(combo && combo->isEditable());
    }
private:
    struct Key { int code; Qt::KeyboardModifiers mods; QString text; };
    QWidget* window_;
    QLineEdit* input_;
    std::function<bool()> enabled_;
    std::function<void(QString)> submit_;
    QTimer gap_;
    QString buffer_;
    QList<Key> held_;
    QPointer<QWidget> target_;
    bool replaying_=false;
    bool complete() const { return scannerPattern().match(buffer_).hasMatch(); }
    void finish() {
        const auto label=buffer_;
        reset();
        if (QApplication::focusWidget()==input_) input_->clear();
        submit_(label);
    }
    void replay() {
        const auto keys=held_;
        const auto receiver=target_;
        reset();
        replaying_=true;
        for (const auto& k:keys) {
            if (!receiver || receiver!=QApplication::focusWidget()) break;
            QKeyEvent press(QEvent::KeyPress,k.code,k.mods,k.text);
            QApplication::sendEvent(receiver.data(),&press);
        }
        replaying_=false;
    }
    bool eventFilter(QObject* obj,QEvent* event) override {
        if (replaying_) return false;
        if ((event->type()==QEvent::WindowDeactivate && obj==window_) ||
            (event->type()==QEvent::FocusOut && obj==target_.data())) reset();
        if (event->type()!=QEvent::KeyPress || !active()) return false;
        auto* focus=QApplication::focusWidget();
        // Qt propagates ignored key presses to parents. Only inspect the original delivery.
        if (obj!=(focus ? focus : window_)) return false;
        if (focus==input_ && !input_->text().isEmpty()) { reset(); return false; }
        auto* key=static_cast<QKeyEvent*>(event);
        if (key->key()==Qt::Key_Shift || key->key()==Qt::Key_CapsLock) return false;
        if (key->key()==Qt::Key_Return || key->key()==Qt::Key_Enter) {
            if (complete()) { finish(); return true; }
            if (focus!=input_ && buffer_.startsWith("DSS-")) { reset(); return true; }
            replay(); return false;
        }
        if (key->modifiers() & (Qt::ControlModifier|Qt::AltModifier|Qt::MetaModifier) || key->text().size()!=1) {
            replay(); return false;
        }
        const QString next=buffer_+key->text().toUpper();
        const auto match=scannerPattern().match(next,0,QRegularExpression::PartialPreferCompleteMatch);
        if (!match.hasMatch() && !match.hasPartialMatch()) {
            if (focus!=input_ && buffer_.startsWith("DSS-")) {
                buffer_=QStringLiteral("DSS-!");
                held_.clear();
                gap_.start(150);
                return true;
            }
            replay(); return false;
        }
        target_=focus;
        held_.append(Key{key->key(),key->modifiers(),key->text()});
        buffer_=next;
        gap_.start(150); // allow HID readers without an Enter suffix
        return true;
    }
};
}

AppWindow::ScanMatch AppWindow::matchScan(const QString& label) const {
    ScanMatch result;
    const auto serial=label.right(6);
    const auto address=serial.right(4);
    const auto expected=label.startsWith("DSS-UWB-") ? label : QString();
    auto conflict=[&]{result.conflict=true; result.issue=tr("编号、UUID 或短地址冲突，请核对设备");};
    auto accept=[&](const QString& key){
        if (key.right(4)!=address) return;
        if (key.right(6)!=serial || (!expected.isEmpty() && expected!=key) ||
            (!result.key.isEmpty() && result.key!=key)) conflict();
        else result.key=key;
    };
    for (const auto& key:projectMembers_) accept(key);
    for (auto it=tunnelDevices_.cbegin();it!=tunnelDevices_.cend();++it)
        if (it.key().right(6)==serial && (projectRoot_.isEmpty() || projectMembers_.contains(it.key()))) accept(it.key());
    for (auto it=pendingScans_.constBegin();it!=pendingScans_.constEnd();++it) {
        if (it.key().right(4)!=address) continue;
        const auto saved=it.value().toObject()["label"].toString();
        if (it.key()!=serial || (!expected.isEmpty() && saved.startsWith("DSS-UWB-") && saved!=expected)) conflict();
    }
    if (sock_ && sock_->state()==QAbstractSocket::ConnectedState) {
        for (const auto& ip:lastSensors_) {
            const auto suffix=normalizeUuid6(ip_uuid_suffix_.value(ip)).toUpper();
            if (suffix.right(4)!=address) continue;
            if (suffix!=serial || (!result.ip.isEmpty() && result.ip!=ip)) { conflict(); continue; }
            result.ip=ip;
            const auto key=ip_uuid_display_.value(ip);
            if (tunnelUuidUpdates_.contains(ip)) result.issue=tr("UUID 正在更新");
            else if (key.size()<=6 || key.right(6)!=serial) result.issue=tr("等待完整 UUID 回读");
            else if (tunnelRoleFromUuid(key)==TunnelRole::Unknown) result.issue=tr("设备 UUID 不符合 Lite 分工规则");
            else accept(key);
        }
    }
    const auto prior=pendingScans_.value(serial).toObject()["label"].toString();
    if (prior.startsWith("DSS-UWB-") && !result.key.isEmpty() && prior!=result.key) conflict();
    if (result.conflict || tunnelConflictingKeys_.contains(result.key) || tunnelDuplicateUuidKeys_.contains(result.key)) conflict();
    return result;
}

QString AppWindow::registerScan(const QString& label,const ScanMatch& match) {
    if (match.conflict) return match.issue;
    if (projectRoot_.isEmpty()) return tr("自由模式 · 请先新建或打开工程");
    if (projectMembers_.contains(match.key)) return tr("已登记 · %1").arg(match.key);
    if (label.size()==6) return tr("短码仅查询");
    if (!match.ip.isEmpty() && match.issue.isEmpty() && !match.key.isEmpty() && !projectBusy() && projectReady_) {
        if (!editMembers({match.key},true)) return tr("登记失败，请检查工程目录");
        return tr("已登记 %1 · 等待同步").arg(match.key);
    }
    const auto serial=label.right(6);
    auto next=pendingScans_;
    auto entry=next.value(serial).toObject();
    if (entry.isEmpty()) {
        entry["firstScan"]=QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        entry["label"]=label;
    } else if (label.startsWith("DSS-UWB-")) entry["label"]=label;
    entry["reason"]=!match.issue.isEmpty()?match.issue:match.ip.isEmpty()?tr("等待上线"):projectBusy()?tr("等待任务结束"):tr("等待工程同步");
    next.insert(serial,entry);
    if (next!=pendingScans_ && !saveScanRegistry(projectMembers_,next)) return tr("待匹配记录保存失败");
    updateProjectPanel();
    return tr("待匹配 · %1").arg(entry["reason"].toString());
}

void AppWindow::bindPendingScans() {
    if (pendingScans_.isEmpty() || projectRoot_.isEmpty() || !projectReady_ || projectBusy() ||
        !sock_ || sock_->state()!=QAbstractSocket::ConnectedState || QApplication::activeModalWidget()) return;
    QStringList ids;
    for (auto it=pendingScans_.constBegin();it!=pendingScans_.constEnd();++it) {
        const auto match=matchScan(it.value().toObject()["label"].toString());
        if (!match.ip.isEmpty() && match.issue.isEmpty() && !match.key.isEmpty()) ids<<match.key;
    }
    if (!ids.isEmpty()) scanSaveFailed_=!editMembers(ids,true);
}

QString AppWindow::locateScan(const QString& label,const ScanMatch& match) {
    if (!match.issue.isEmpty()) return match.issue;
    const auto key=match.key;
    if (pendingScans_.contains(label.right(6))) return tr("设备待匹配");
    if (!projectRoot_.isEmpty() && !projectMembers_.contains(key)) return tr("不在当前工程");
    const auto device=tunnelDevices_.constFind(key);
    const auto fix=tunnelFixes_.constFind(key);
    if (device==tunnelDevices_.cend() || (!device->confirmed && fix==tunnelFixes_.cend()))
        return key.isEmpty()?tr("当前地图未找到设备"):tr("尚无坐标");
    auto status=match.ip.isEmpty()?tr("离线"):tr("在线");
    if (!device->confirmed && device->role==TunnelRole::AdvancingAnchor) status+=tr(" · 待确认");
    if (device->role==TunnelRole::Robot && fix!=tunnelFixes_.cend() && QDateTime::currentMSecsSinceEpoch()-fix->updatedMs>15000) status+=tr(" · 位置过期");
    tunnelMapPage_->setProperty("fusionFlashUuid",key);
    tunnelTabs_->setCurrentWidget(tunnelMapPage_);
    renderTunnelMap(false);
    return tr("%1 · %2 · 已闪烁").arg(key,status);
}
