#include "../src/TunnelTransition.h"
#include <QApplication>
#include <QKeyEvent>
#include <QTimer>
#include <cstdio>
#include <cstdlib>

using namespace tunnel_route;

namespace {
void check(bool ok,const char* message) {
    if (ok) return;
    std::fprintf(stderr,"Failed: %s\n",message);
    std::exit(EXIT_FAILURE);
}
QString id(int n) { return QStringLiteral("DSS-UWB-B-%1").arg(n,6,10,QChar('0')); }

template<typename Action>
int run(Config& cfg,const Samples& samples,const Decision& d,Action action,bool canRetry=true) {
    QTimer::singleShot(0,[action]{
        auto* dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());
        check(dialog,"modal dialog");
        auto* station=dialog->findChild<QComboBox*>("transitionStation");
        check(station,"station field");
        action(dialog,station);
    });
    return askTransition(nullptr,cfg,samples,id(15),d,canRetry);
}
QPushButton* button(QDialog* dialog,const char* name) {
    auto* result=dialog->findChild<QPushButton*>(name);
    check(result,"missing button");
    return result;
}
void checkActions() {
    Samples samples;
    for (int n=1;n<=18;++n) samples[id(n)]={{double(n),2}};
    samples[id(10)].initial=true;
    samples[id(11)].valid=false;
    samples[id(12)].point.setY(std::numeric_limits<double>::infinity());
    samples["bad"]={{1,1}};
    Config cfg;
    Turn first;
    first.start=id(1);
    first.exit=id(9);
    cfg.turns.append(first);
    Decision d;
    d.suspect=d.hasDeviation=d.trend=true;
    d.side=Left;
    d.deviation=-1.27;
    d.suggestedStart=id(14);
    d.turn=0;
    const auto unchanged=[&]{
        check(cfg.turns.size()==1 && cfg.turns.first().exit==id(9),"cancel preserves staged route");
    };
    check(run(cfg,samples,d,[](QDialog* dialog,QComboBox* station){
        check(station->count()==3 && station->currentData()==id(14) &&
              station->itemData(0)==id(13) && station->itemData(2)==id(15),"candidate filtering and default");
        QString summary;
        for (auto* label:dialog->findChildren<QLabel*>()) summary+=label->text();
        check(summary.contains("000015") && summary.contains("左侧") &&
              summary.contains("向左") && summary.contains("1.27 m"),"signed deviation");
        dialog->close();
    })==-1,"window close stops batch");
    unchanged();
    check(run(cfg,samples,d,[](QDialog* dialog,QComboBox*){
        QKeyEvent escape(QEvent::KeyPress,Qt::Key_Escape,Qt::NoModifier);
        QApplication::sendEvent(dialog,&escape);
    })==-1,"escape stops batch");
    unchanged();
    for (const auto& entry:{std::pair{"transitionStop",-1},std::pair{"transitionIgnore",0},
                            std::pair{"transitionRetry",2}}) {
        check(run(cfg,samples,d,[entry](QDialog* dialog,QComboBox* station){
            station->setCurrentIndex(0);
            button(dialog,entry.first)->click();
        })==entry.second,"non-committing action");
        unchanged();
    }
    check(run(cfg,samples,d,[](QDialog* dialog,QComboBox*){
        check(!button(dialog,"transitionRetry")->isEnabled(),"repeat prompt cannot silently ignore a retry");
        button(dialog,"transitionIgnore")->click();
    },false)==0,"ignore after repeated ranging");
    unchanged();
    d.suggestedStart=id(11);
    check(run(cfg,samples,d,[](QDialog* dialog,QComboBox* station){
        check(station->currentData()==id(15),"invalid suggestion falls back to current station");
        station->setCurrentIndex(station->findData(id(13)));
        button(dialog,"transitionConfirm")->click();
    })==1,"enter bend");
    check(cfg.turns.size()==2 && cfg.turns.last().start==id(13),"selected prior station starts bend");

    d={};
    d.turn=1;
    d.exitReady=true;
    d.suggestedStart=id(13);
    cfg.turns[1].right=id(14);
    check(run(cfg,samples,d,[](QDialog* dialog,QComboBox* station){
        check(station->count()==1 && station->currentData()==id(15),"exit follows both side starters");
        button(dialog,"transitionConfirm")->click();
    })==1,"exit bend");
    check(cfg.turns.size()==2 && cfg.turns.last().exit==id(15) && cfg.turns.first().exit==id(9),
          "new straight starts on selected station");
    d.turn=-1;
    d.section.from=id(15);
    check(run(cfg,samples,d,[](QDialog* dialog,QComboBox* station){
        check(station->count()==0 && !button(dialog,"transitionConfirm")->isEnabled(),
              "manual bend without recorded turn cannot edit another turn");
        button(dialog,"transitionIgnore")->click();
    })==0,"manual bend can be ignored");
    cfg.snap=cfg.alert;
    d={};
    d.suspect=true;
    d.section.from=id(13);
    cfg.turns.removeLast();
    check(run(cfg,samples,d,[](QDialog* dialog,QComboBox* station){
        check(station->count()==0 && !button(dialog,"transitionConfirm")->isEnabled(),
              "invalid settings cannot be staged");
        dialog->close();
    })==-1,"invalid route");
    unchanged();
}
} // namespace

int main(int argc,char** argv) {
    qputenv("QT_QPA_PLATFORM","offscreen");
    QApplication app(argc,argv);
    checkActions();
    std::puts("Tunnel transition tests passed.");
    return EXIT_SUCCESS;
}
