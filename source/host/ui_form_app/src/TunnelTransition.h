#pragma once
#include "TunnelRouteEditor.h"
#include <QComboBox>
#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>

namespace tunnel_route {

// -1 stops the batch, 0 ignores this prompt, 1 changes the staged route,
// 2 requests another measurement. The batch owns persistence and rollback.
inline int askTransition(QWidget* parent, Config& staged, const Samples& samples,
                         const QString& key, const Decision& d, bool canRetry=true)
{
    using settings::serial;
    const bool exit=d.exitReady;
    QDialog dialog(parent);
    editor::styleDialog(dialog);
    dialog.setWindowTitle(exit ? QStringLiteral("确认出弯") : QStringLiteral("复测后横向偏移仍超限"));
    auto* layout=new QVBoxLayout(&dialog);
    const auto side=d.side==Left ? QStringLiteral("左侧") :
                    d.side==Right ? QStringLiteral("右侧") : QStringLiteral("侧别未定");
    QString detail=QStringLiteral("基站 %1（%2）").arg(serial(key),side);
    if (d.hasDeviation && std::isfinite(d.deviation))
        detail+=QStringLiteral("  ·  相对本侧基准线向%1偏移 %2 m")
            .arg(d.deviation<0 ? QStringLiteral("左") : QStringLiteral("右"))
            .arg(std::abs(d.deviation),0,'f',2);
    layout->addWidget(new QLabel(detail));
    layout->addWidget(new QLabel(exit
        ? QStringLiteral("左右两侧的走向和间距已连续稳定，请核对新直段的第一站。")
        : d.trend ? QStringLiteral("同侧多站连续向同一方向偏移，请核对是否开始转弯。")
                  : QStringLiteral("单站偏差也可能来自测距误差，请核对现场是否转弯。")));
    auto* row=new QHBoxLayout;
    layout->addLayout(row);
    row->addWidget(new QLabel(exit ? QStringLiteral("新直段第一站") : QStringLiteral("弯段第一站")));
    auto* station=new QComboBox;
    station->setObjectName("transitionStation");
    row->addWidget(station,1);
    layout->addWidget(new QLabel(QStringLiteral("分段会保留已采集的测距数据。应用整批结果后才保存分段设置。")));
    auto* error=new QLabel;
    error->setWordWrap(true);
    error->setTextFormat(Qt::PlainText);
    layout->addWidget(error);

    // A manual section supersedes configured starts up to and including its boundary.
    const auto floor=serial(d.section.from), last=serial(key);
    int current=-1;
    QString latest;
    for (int i=0;i<staged.turns.size();++i) {
        const auto& t=staged.turns.at(i);
        const auto start=serial(settings::startKey(t));
        if (t.enabled && start>floor && start<=last && start>latest) {
            current=i;
            latest=start;
        }
    }
    auto propose=[&](const QString& selected,Config& copy) -> QString {
        if (exit) {
            copy.turns[current].exit=selected;
        } else {
            Turn added;
            added.start=selected;
            copy.turns.append(added);
        }
        return settings::validate(copy);
    };

    QString issue;
    QString lower=floor;
    if (current!=d.turn || (exit && current<0)) {
        issue=QStringLiteral("没有对应的弯段记录，请在分段设置中核对起始站。");
    } else if (current>=0) {
        const auto& t=staged.turns.at(current);
        if (exit && t.exit.isEmpty()) {
            lower=std::max({latest,serial(t.left),serial(t.right)});
        } else if (!exit && !t.exit.isEmpty() && serial(t.exit)<=last) {
            lower=serial(t.exit);
        } else {
            issue=QStringLiteral("当前站与已有弯段范围冲突，请核对分段设置。");
        }
    }
    if (issue.isEmpty() && (exit || d.suspect)) {
        QStringList candidates;
        for (auto it=samples.cbegin();it!=samples.cend();++it) {
            const auto id=serial(it.key());
            if (it->initial || !it->valid || !settings::isStationKey(it.key()) ||
                !std::isfinite(it->point.x()) || !std::isfinite(it->point.y()) ||
                id<=lower || id>last) continue;
            Config copy=staged;
            const auto reason=propose(it.key(),copy);
            if (reason.isEmpty()) candidates.append(it.key());
            else issue=reason;
        }
        std::stable_sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b){
            return serial(a)<serial(b);
        });
        for (const auto& id:candidates) station->addItem(id,id);
        const int suggested=station->findData(d.suggestedStart);
        station->setCurrentIndex(suggested>=0 ? suggested : station->findData(key));
    }
    if (!station->count()) error->setText(issue.isEmpty() ?
        QStringLiteral("当前分段没有可用的推进站，请核对站号和坐标。") : issue);
    else error->hide();

    auto* buttons=new QHBoxLayout;
    layout->addLayout(buttons);
    auto add=[&](const QString& name,const QString& text) {
        auto* button=new QPushButton(text);
        button->setObjectName(name);
        button->setAutoDefault(false);
        buttons->addWidget(button);
        return button;
    };
    auto* stop=add("transitionStop",QStringLiteral("停止推进"));
    auto* ignore=add("transitionIgnore",exit ? QStringLiteral("忽略本弯出口") : QStringLiteral("忽略本侧连续偏移"));
    auto* retry=add("transitionRetry",QStringLiteral("再复测"));
    retry->setEnabled(canRetry);
    auto* confirm=add("transitionConfirm",exit ? QStringLiteral("确认出弯") : QStringLiteral("确认入弯"));
    confirm->setEnabled(station->currentIndex()>=0);
    QObject::connect(station,&QComboBox::currentIndexChanged,confirm,[confirm](int index){
        confirm->setEnabled(index>=0);
    });
    QObject::connect(stop,&QPushButton::clicked,&dialog,&QDialog::reject);
    QObject::connect(ignore,&QPushButton::clicked,&dialog,[&]{dialog.done(3);});
    QObject::connect(retry,&QPushButton::clicked,&dialog,[&]{dialog.done(2);});
    QObject::connect(confirm,&QPushButton::clicked,&dialog,[&]{
        Config copy=staged;
        const auto reason=propose(station->currentData().toString(),copy);
        if (!reason.isEmpty()) {
            error->setText(reason);
            error->show();
            return;
        }
        staged=std::move(copy);
        dialog.accept();
    });
    const int result=dialog.exec();
    return result==3 ? 0 : result==2 ? 2 : result==QDialog::Accepted ? 1 : -1;
}

} // namespace tunnel_route
