#include "TunnelEditor.h"
#include <QDir>
#include <QDebug>
#include <QTemporaryDir>
using namespace tunnel_forced;
#define CHECK(x) do{if(!(x)){qCritical()<<__LINE__<<#x;return 1;}}while(false)
int main(int argc,char** argv){
    QApplication app(argc,argv);app.setStyle("Fusion");app.setFont(QFont("Microsoft YaHei UI",10));
    Sites sites;Config c;c.enabled=true;c.width=6;c.start="100001";c.forward="100002";
    sites[c.start]={{0,0},true,true};sites[c.forward]={{5,0},true,true};
    for(int i=1;i<=7;++i){auto k=QString::number(200000+i);sites[k]={};c.sides[k]=i==7?FreeStation:i%2;c.segments[k]=1;}
    {
        Config saved=c;
        saved.start="000231";
        saved.turns={{"200004","200003",-90,1.8}};
        CHECK(!validate(saved,sites).isEmpty());
        for(bool direct:{false,true}){
            Editor dialog(saved,sites);
            auto* on=dialog.findChild<QPushButton*>("forcedOn");
            auto* off=dialog.findChild<QPushButton*>("forcedOff");
            auto* exit=dialog.findChild<QPushButton*>("exitForced");
            CHECK(on && off && exit && on->isChecked() && !off->isChecked());
            dialog.findChild<QDoubleSpinBox*>("segmentWidth")->setValue(2.1);
            QTemporaryDir tmp;
            const auto path=tmp.filePath("saved.ini");
            dialog.apply=[&](const Config& value){
                QSettings ini(path,QSettings::IniFormat);
                ini.setValue(storageKey,encode(value));
                return true;
            };
            if(direct) exit->click();
            else {
                off->click();off->click();
                CHECK(off->isChecked() && !on->isChecked() && !dialog.draft.enabled);
                dialog.findChild<QPushButton*>("applyForced")->click();
            }
            CHECK(dialog.result()==QDialog::Accepted);
            auto expected=saved;expected.enabled=false;
            CHECK(encode(load(path))==encode(expected));
            Editor again(load(path),sites);
            CHECK(again.findChild<QPushButton*>("forcedOff")->isChecked());
            again.findChild<QPushButton*>("forcedOn")->click();
            CHECK(again.draft.enabled);
            again.reject();
            CHECK(!load(path).enabled);
        }
    }
    for(int bend=0;bend<2;++bend){
        if(bend){c.turns={{"200004","200003",-90}};c.segments["200005"]=c.segments["200006"]=2;}
        Editor e(c,sites);e.resize(1140,690);e.show();app.processEvents();
        for(auto ch:QStringLiteral("强制隧道左右交点自由基站")) CHECK(e.fontMetrics().inFont(ch));
        CHECK(validate(e.draft,sites).isEmpty() && isFree(e.draft,"200007"));
        auto* table=e.findChild<QTableWidget*>("stations");CHECK(table && !table->cellWidget(6,1)->isEnabled());
        const auto panels=e.findChildren<QGroupBox*>("segmentPanel");
        CHECK(!e.findChild<QComboBox*>("segmentSelector") && panels.size()==1+bend);
        auto* view=e.findChild<QComboBox*>("stationView");
        CHECK(view && !table->isRowHidden(6));
        view->setCurrentIndex(4);CHECK(!table->isRowHidden(6) && table->isRowHidden(0));
        view->setCurrentIndex(0);
        if(bend){
            CHECK(panels[0]->isVisible() && panels[1]->isVisible() && panels[0]->geometry().bottom()<panels[1]->y());
            auto* width=panels[1]->findChild<QDoubleSpinBox*>("segmentWidth");
            width->setValue(1.5);CHECK(e.draft.turns.first().nextWidth==1.5 && e.draft.width==6);
            width->setValue(0);CHECK(e.draft.turns.first().nextWidth==0);
            view->setCurrentIndex(2);CHECK(!table->isRowHidden(5) && table->isRowHidden(4));
            view->setCurrentIndex(3);CHECK(table->isRowHidden(5) && !table->isRowHidden(4));
            view->setCurrentIndex(4);auto* role=static_cast<QComboBox*>(table->cellWidget(6,2));
            role->setCurrentIndex(1);CHECK(e.draft.segments["200007"]==2);
            role->setCurrentIndex(3);CHECK(isFree(e.draft,"200007"));view->setCurrentIndex(0);
        }
        CHECK(table->columnWidth(2)>table->fontMetrics().horizontalAdvance(QStringLiteral("自由基站"))+30);
        QTemporaryDir dir;CHECK(dir.isValid());auto path=dir.filePath("test.ini");
        QSettings(path,QSettings::IniFormat).setValue(storageKey,encode(e.draft));
        CHECK(isFree(load(path),"200007") && encode(load(path))==encode(e.draft));
        auto rightStart=e.draft;rightStart.sides[c.start]=rightStart.sides[c.forward]=1;
        Axis check;CHECK(axisFor(rightStart,sites,"200001",check).isEmpty() && check.contains({3,0}));
        if(argc>1)CHECK(e.grab().save(QDir(argv[1]).filePath(bend?"Tunnel-Turn.png":"Tunnel-Straight.png")));
        auto* counts=e.findChild<QLabel*>("stationCounts");
        auto* lastRole=static_cast<QComboBox*>(table->cellWidget(6,2));
        lastRole->setCurrentIndex(0);
        CHECK(counts && counts->text().contains("待指定 1") && counts->text().contains("跳过"));
        lastRole->setCurrentIndex(3);
        CHECK(!counts->text().contains("跳过"));
        if(bend){
            auto* seg=static_cast<QComboBox*>(table->cellWidget(0,1));seg->setCurrentIndex(1);
            CHECK(e.draft.segments["200001"]==2);
            sites["200004"]={{20,0},false,true};sites["200003"]={{26,-6},false,true};
            Axis axis;CHECK(axisFor(e.draft,sites,"200001",axis).isEmpty() && axis.segment==2 && axis.contains({26,10}));
            static_cast<QComboBox*>(table->cellWidget(0,2))->setCurrentIndex(3);
            CHECK(isFree(e.draft,"200001") && !seg->isEnabled());
        }
        e.findChild<QPushButton*>("addSegment")->click();
        app.processEvents();
        CHECK(e.findChildren<QGroupBox*>("segmentPanel").size()==bend+2 && !validate(e.draft,sites).isEmpty());
    }
}
