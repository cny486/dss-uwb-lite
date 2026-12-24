#include "../src/TunnelRouteEditor.h"

#include <QApplication>
#include <QTemporaryDir>
#include <QTimer>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace tunnel_route;
const QString a="DSS-UWB-B-000713", b="DSS-UWB-B-000714", c="DSS-UWB-B-000718";

void check(bool ok,const char* message)
{
    if (ok) return;
    std::fprintf(stderr,"Failed: %s\n",message);
    std::exit(EXIT_FAILURE);
}

void settingsTest()
{
    QTemporaryDir dir;
    check(dir.isValid(),"temporary workspace");
    const QString path=dir.filePath("workspace.ini");
    QSettings ini(path,QSettings::IniFormat);
    ini.setValue("projectId","example");
    ini.sync();
    Config config=loadConfig(path);
    check(config.detect && config.pause && config.snap==0.5 && config.alert==1.0 &&
          config.turns.isEmpty(),"defaults");
    QString value,error;
    check(settings::resolveStation("713",{a,b},"",value,error) && value==a,"abbreviation");
    check(!settings::resolveStation("713",{a,"DSS-UWB-B-001713"},"",value,error),"ambiguous suffix");
    check(!settings::resolveStation("713",{},"",value,error),"unknown station");
    check(settings::resolveStation(a,{},a,value,error) && value==a,"offline saved station");
    Turn first;
    first.name="一号弯";
    first.left=b;
    first.right=a;
    first.exit=c;
    first.direction=-1;
    first.centre=QPointF(0,-3);
    first.angle=90;
    first.radius=2.15;
    Turn second;
    second.start=c;
    config.turns={second,first};
    config.detect=false;
    config.snap=0.4;
    config.alert=1.2;
    check(saveConfig(path,config),"save sorted turns");
    const auto loaded=loadConfig(path);
    check(loaded.turns.size()==2 && loaded.turns[0].start==a && loaded.turns[0].left==b &&
          loaded.turns[0].right==a && loaded.turns[0].name==first.name && loaded.turns[0].exit==c &&
          loaded.turns[0].centre==first.centre && loaded.turns[0].angle==90 &&
          loaded.turns[0].direction==-1 && loaded.turns[0].radius==first.radius &&
          !loaded.turns[1].centre && !loaded.turns[1].radius && !loaded.turns[1].angle &&
          loaded.snap==0.4 && loaded.alert==1.2 && !loaded.detect && loaded.pause,
          "round trip with an explicit zero and omitted fields");
    check(ini.value("projectId").toString()=="example","other workspace keys");
    check(settings::missingStations(loaded,{a,b})==QStringList{"000718"} &&
          settings::missingStations(loaded,{a,b,"000718"}).isEmpty(),"missing or renamed turn boundary");
    Config bad=loaded;
    bad.turns[1].start=b;
    check(!saveConfig(path,bad) && loadConfig(path).turns[1].start==c,"overlap does not overwrite");
    bad.turns[1].enabled=false;
    check(settings::validate(bad).isEmpty(),"disabled overlap");
    bad=loaded;bad.turns[0].exit.clear();
    check(settings::validate(bad).isEmpty(),"implicit exit");
    bad.turns[1].start=a;
    check(!settings::validate(bad).isEmpty(),"duplicate start");
    bad=loaded;bad.turns[0].left=a;
    check(!settings::validate(bad).isEmpty(),"same left and right");
    bad=loaded;bad.turns[0].exit=b;
    check(!settings::validate(bad).isEmpty(),"side station outside bend");
    bad=loaded;bad.turns[0].radius=0;
    check(!settings::validate(bad).isEmpty(),"zero radius");
    bad=loaded;bad.turns[0].angle=181;
    check(!settings::validate(bad).isEmpty(),"invalid turn angle");
    bad=loaded;bad.snap=bad.alert;
    check(!settings::validate(bad).isEmpty(),"threshold order");
    ini.setValue(settings::configKey,"{bad");
    ini.sync();
    check(loadConfig(path).turns.isEmpty(),"damaged configuration");
}

template<class T> T* find(const char* name)
{
    auto* dialog=QApplication::activeModalWidget();
    check(dialog,"modal editor");
    auto* widget=dialog->findChild<T*>(name);
    check(widget,name);
    return widget;
}

void accept()
{
    auto* dialog=QApplication::activeModalWidget();
    check(dialog,"active dialog");
    auto* buttons=dialog->findChild<QDialogButtonBox*>();
    check(buttons,"dialog buttons");
    buttons->button(QDialogButtonBox::Save)->click();
}

void editorTest()
{
    Config draft;
    QTimer::singleShot(0,[]{
        QTimer::singleShot(0,[]{
            find<QComboBox>("turnLeft")->setEditText("713");
            find<QComboBox>("turnExit")->setEditText("718");
            find<QLineEdit>("turnX")->setText("0");
            accept();
            check(!find<QLabel>("routeError")->text().isEmpty(),"missing Y");
            find<QLineEdit>("turnY")->setText("-1");
            accept();
        });
        find<QPushButton>("routeAdd")->click();
        check(find<QTableWidget>("routeTurns")->rowCount()==1,"added");
        find<QPushButton>("routeToggle")->click();
        find<QCheckBox>("routePause")->setChecked(false);
        accept();
    });
    check(editConfig(nullptr,{a,b,c},draft) && draft.turns.size()==1 &&
          draft.turns[0].start==a && draft.turns[0].centre==QPointF(0,-1) &&
          !draft.turns[0].enabled && !draft.pause,"save editor");
    QTimer::singleShot(0,[]{
        QTimer::singleShot(0,[]{
            find<QLineEdit>("turnName")->setText("offline");
            accept();
        });
        find<QPushButton>("routeEdit")->click();
        accept();
    });
    check(editConfig(nullptr,{},draft) && draft.turns[0].name=="offline","offline edit");
    QTimer::singleShot(0,[]{
        find<QPushButton>("routeRemove")->click();
        check(find<QTableWidget>("routeTurns")->rowCount()==0,"delete row");
        QApplication::activeModalWidget()->close();
    });
    check(!editConfig(nullptr,{},draft) && draft.turns.size()==1,"cancel discards deletion");
    QTimer::singleShot(0,[]{
        QTimer::singleShot(0,[]{
            find<QComboBox>("turnStart")->setEditText("710");
            accept();
        });
        find<QPushButton>("routeAdd")->click();
        check(find<QTableWidget>("routeTurns")->currentRow()==0,"selected row follows sorted insertion");
        accept();
    });
    check(editConfig(nullptr,{"DSS-UWB-B-000710"},draft) &&
          draft.turns.size()==2 && draft.turns[0].start.endsWith("710"),"sorted insertion");
}
}

int main(int argc,char** argv)
{
    qputenv("QT_QPA_PLATFORM","offscreen");
    QApplication app(argc,argv);
    QTimer::singleShot(10000,[]{check(false,"editor timeout");});
    settingsTest();
    QVector<WidthStep> steps;
    QTimer::singleShot(0,[]{
        auto* add=find<QPushButton>("addWidthStep");
        auto* rows=find<QTableWidget>("widthSteps");
        add->click();
        static_cast<QComboBox*>(rows->cellWidget(0,0))->setEditText("718");
        static_cast<QDoubleSpinBox*>(rows->cellWidget(0,1))->setValue(3.2);
        add->click();
        auto* start=static_cast<QComboBox*>(rows->cellWidget(1,0));
        start->setEditText("718");
        accept();
        check(!find<QLabel>("routeError")->text().isEmpty(),"duplicate start rejected");
        start->setEditText("714");
        auto* width=static_cast<QDoubleSpinBox*>(rows->cellWidget(1,1));
        width->setValue(0.1);
        accept();
        check(!find<QLabel>("routeError")->text().isEmpty(),"invalid band rejected");
        width->setValue(2.3);
        accept();
    });
    check(editor::editWidths(nullptr,{a,b,c},1.5,0.2,steps),"edit width steps");
    QTemporaryDir tmp;
    auto path=tmp.filePath("steps.ini");
    Config staged;
    staged.widthEnabled=true;
    staged.width=1.5;staged.tolerance=0.2;staged.widths=steps;
    check(saveConfig(path,staged),"save width steps");
    const auto read=loadConfig(path);
    check(read.widthFor(a).width==1.5 && read.widthFor(b).width==2.3 &&
          read.widthFor("000717").width==2.3 && read.widthFor(c).width==3.2,"sorted steps persist");
    QTimer::singleShot(0,[]{
        auto* rows=find<QTableWidget>("widthSteps");
        static_cast<QPushButton*>(rows->cellWidget(0,3))->click();
        QApplication::activeModalWidget()->close();
    });
    check(!editor::editWidths(nullptr,{},1.5,0.2,steps) && steps.size()==2,"cancel preserves steps");
    editorTest();
    std::puts("Tunnel route settings and editor tests passed.");
    return 0;
}
