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
    for(int bend=0;bend<2;++bend){
        if(bend){c.turns={{"200004","200003",-90}};c.segments["200005"]=c.segments["200006"]=2;}
        Editor e(c,sites);e.resize(1140,690);e.show();app.processEvents();
        for(auto ch:QStringLiteral("强制隧道左右交点自由基站")) CHECK(e.fontMetrics().inFont(ch));
        CHECK(validate(e.draft,sites).isEmpty() && isFree(e.draft,"200007"));
        auto* table=e.findChild<QTableWidget*>("stations");CHECK(table && !table->cellWidget(6,1)->isEnabled());
        CHECK(table->columnWidth(2)>table->fontMetrics().horizontalAdvance(QStringLiteral("自由基站"))+30);
        QTemporaryDir dir;CHECK(dir.isValid());auto path=dir.filePath("test.ini");
        QSettings(path,QSettings::IniFormat).setValue(storageKey,encode(e.draft));
        CHECK(isFree(load(path),"200007") && encode(load(path))==encode(e.draft));
        auto rightStart=e.draft;rightStart.sides[c.start]=rightStart.sides[c.forward]=1;
        Axis check;CHECK(axisFor(rightStart,sites,"200001",check).isEmpty() && check.contains({3,0}));
        if(argc>1)CHECK(e.grab().save(QDir(argv[1]).filePath(bend?"Tunnel-Turn.png":"Tunnel-Straight.png")));
        if(bend){
            auto* seg=static_cast<QComboBox*>(table->cellWidget(0,1));seg->setCurrentIndex(1);
            CHECK(e.draft.segments["200001"]==2);
            sites["200004"]={{20,0},false,true};sites["200003"]={{26,-6},false,true};
            Axis axis;CHECK(axisFor(e.draft,sites,"200001",axis).isEmpty() && axis.segment==2 && axis.contains({26,10}));
            static_cast<QComboBox*>(table->cellWidget(0,2))->setCurrentIndex(3);
            CHECK(isFree(e.draft,"200001") && !seg->isEnabled());
        }
    }
}
