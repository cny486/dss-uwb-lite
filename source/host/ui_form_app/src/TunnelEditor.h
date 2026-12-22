#pragma once
#include "TunnelPreview.h"
#include <QtWidgets/QApplication>
#include <QDialog>
#include <QHeaderView>
#include <QBoxLayout>
#include <QDoubleSpinBox>
#include <QTableWidget>
#include <QCheckBox>
#include <QComboBox>
#include <QLabel>
#include <QPushButton>
#include <QMessageBox>
#include <QScreen>
#include <QSignalBlocker>
#include <functional>

namespace tunnel_forced {
class Editor final:public QDialog {
    Sites sites;
    QComboBox *start,*forward,*wall;
    QDoubleSpinBox *widthBox;
    QCheckBox* enabled;
    QTableWidget *stations,*turns;
    QStringList targets;
    Preview* preview;
    bool updating=true;
    QComboBox* picker(QStringList items,QString current={}) {
        auto* box=new QComboBox;box->addItem(tr("未选"),QString());
        for(auto id:items) box->addItem(id,id);
        if(!current.isEmpty()&&!items.contains(current)) box->addItem(tr("失效：")+current,current);
        box->setCurrentIndex(std::max(0,box->findData(current)));watch(box);return box;
    }
    void watch(QComboBox* b){connect(b,qOverload<int>(&QComboBox::currentIndexChanged),this,[this]{updateDraft();});}
    void addTurn(QString left={},QString rightId={},double degrees=90,double nextWidth=0) {
        const int i=turns->rowCount();turns->insertRow(i);
        auto* link=new QTableWidgetItem(QString("%1 ↔ %2").arg(i+1).arg(i+2));link->setTextAlignment(Qt::AlignCenter);turns->setItem(i,0,link);
        turns->setCellWidget(i,1,picker(targets,left));turns->setCellWidget(i,2,picker(targets,rightId));
        auto* dir=new QComboBox;dir->addItems({tr("左转"),tr("右转")});dir->setCurrentIndex(degrees>0);watch(dir);turns->setCellWidget(i,3,dir);
        auto* angle=new QDoubleSpinBox;angle->setDecimals(1);angle->setRange(0,179.9);angle->setValue(std::abs(degrees));angle->setSuffix("°");turns->setCellWidget(i,4,angle);
        connect(angle,qOverload<double>(&QDoubleSpinBox::valueChanged),this,[this]{updateDraft();});
        auto* w=new QDoubleSpinBox;w->setDecimals(3);w->setRange(0,500);w->setSpecialValueText(tr("同前"));w->setValue(nextWidth);turns->setCellWidget(i,5,w);
        connect(w,qOverload<double>(&QDoubleSpinBox::valueChanged),this,[this]{updateDraft();});
        turns->scrollToBottom();updateDraft();
    }
    static QComboBox* combo(QTableWidget* table,int i,int col){return static_cast<QComboBox*>(table->cellWidget(i,col));}
    void updateDraft(){
        if(updating)return;
        updating=true;
        Config c; c.enabled=enabled->isChecked();c.start=start->currentData().toString();c.forward=forward->currentData().toString();c.width=widthBox->value();
        c.sides[c.start]=c.sides[c.forward]=wall->currentIndex();
        for(int i=0;i<turns->rowCount();++i){
            auto l=combo(turns,i,1)->currentData().toString(),r=combo(turns,i,2)->currentData().toString();
            if(!l.isEmpty()){c.sides[l]=0;c.segments[l]=i+1;}
            if(!r.isEmpty()){c.sides[r]=1;c.segments[r]=i+1;}
            const double a=static_cast<QDoubleSpinBox*>(turns->cellWidget(i,4))->value();
            if(l.isEmpty() || (!r.isEmpty() && sites.value(r).confirmed && !sites.value(l).confirmed)) std::swap(l,r);
            c.turns.append(Corner{l,r,combo(turns,i,3)->currentIndex()?a:-a,static_cast<QDoubleSpinBox*>(turns->cellWidget(i,5))->value()});
        }
        for(int i=0;i<targets.size();++i){
            const auto id=targets[i];auto* side=combo(stations,i,2);auto* seg=combo(stations,i,1);
            QSignalBlocker b(side),g(seg);
            const bool corner=c.segments.contains(id);
            if(side->isEnabled() && corner) side->setProperty("prior",side->currentIndex());
            if(!side->isEnabled()&&!corner)side->setCurrentIndex(side->property("prior").toInt());
            if(corner)side->setCurrentIndex(c.sides[id]+1);
            side->setEnabled(!corner);
            if(seg->isEnabled())seg->setProperty("prior",seg->currentIndex());
            const int old=seg->property("prior").toInt();seg->clear();
            if(corner){const int s=c.segments[id];seg->addItem(tr("交点 %1 ↔ %2").arg(s).arg(s+1));seg->setEnabled(false);continue;}
            const int role=side->currentIndex()-1;c.sides[id]=role;
            if(role==FreeStation || role<0){seg->addItem("—");seg->setEnabled(false);continue;}
            seg->setEnabled(true);
            for(int j=0;j<=turns->rowCount();++j)seg->addItem(tr("第 %1 段").arg(j+1));
            seg->setCurrentIndex(std::clamp(old,0,turns->rowCount()));c.segments[id]=seg->currentIndex()+1;
        }
        draft=c;preview->model=c;preview->error=validate(c,sites);preview->update();updating=false;
    }
public:
    Config draft;
    std::function<bool(const Config&)> apply;
    Editor(const Config& c,const Sites& data,QWidget* parent=nullptr):QDialog(parent),sites(data){
        setWindowTitle(tr("强制隧道 · 推进基站"));setObjectName("forcedEditor");
        setStyleSheet("QDialog#forcedEditor{background:white;color:#173550;} #forcedEditor QLabel,#forcedEditor QCheckBox{color:#173550;background:transparent;} #forcedEditor QHeaderView::section{background:#eaf1f7;color:#344e68;border:0;padding:5px;} #forcedEditor QTableWidget{background:white;border:1px solid #dce5ee;color:#173550;gridline-color:#e3eaf1;} #forcedEditor QComboBox,#forcedEditor QDoubleSpinBox{background:white;color:#173550;border:1px solid #cfdeeb;padding:3px;} #forcedEditor QComboBox:disabled{background:#eef4f8;color:#57748b;} #forcedEditor QPushButton{padding:6px 12px;background:#edf3fa;color:#1d4562;border-radius:4px;} #forcedEditor QPushButton#applyForced{background:#126c67;color:white;font-weight:bold;} #forcedEditor QPushButton:hover{background:#d3e7f7;}");
        auto* root=new QVBoxLayout(this);root->setContentsMargins(16,14,16,14);root->setSpacing(10);
        auto* head=new QHBoxLayout;root->addLayout(head);
        enabled=new QCheckBox(tr("启用强制隧道"));enabled->setChecked(c.enabled);enabled->setStyleSheet("font-size:17px;font-weight:bold;");head->addWidget(enabled);
        head->addWidget(new QLabel(tr("暂停原辅助约束，不修改已确认坐标")));head->addStretch();
        auto* body=new QHBoxLayout;root->addLayout(body,1);body->setSpacing(14);
        auto* left=new QVBoxLayout;body->addLayout(left,11);preview=new Preview;body->addWidget(preview,12);
        QStringList anchors;
        for(auto i=sites.begin();i!=sites.end();++i)if(i->valid){if(!i->initial)targets<<i.key();else if(i->confirmed)anchors<<i.key();}
        auto* controls=new QGridLayout;left->addLayout(controls);
        wall=new QComboBox;wall->addItems({tr("左侧"),tr("右侧")});wall->setCurrentIndex(c.sides.value(c.start)==1);watch(wall);
        start=picker(anchors,c.start);forward=picker(anchors,c.forward);
        widthBox=new QDoubleSpinBox;widthBox->setDecimals(3);widthBox->setRange(0,500);widthBox->setSuffix(" m");widthBox->setValue(c.width);
        QStringList titles{tr("定向侧"),tr("起点 UUID"),tr("同侧前方站"),tr("有效宽度")};
        for(int j=0;j<4;++j)controls->addWidget(new QLabel(titles[j]),0,j);
        controls->addWidget(wall,1,0);controls->addWidget(start,1,1);controls->addWidget(forward,1,2);controls->addWidget(widthBox,1,3);
        auto* bar=new QHBoxLayout;left->addLayout(bar);bar->addWidget(new QLabel(tr("<b>相邻段交点</b>")));bar->addStretch();
        auto* plus=new QPushButton(tr("＋ 添加转弯"));auto* minus=new QPushButton(tr("删除末行"));bar->addWidget(plus);bar->addWidget(minus);
        auto table=[](QStringList names){auto* t=new QTableWidget(0,names.size());t->setHorizontalHeaderLabels(names);t->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);t->verticalHeader()->hide();t->verticalHeader()->setDefaultSectionSize(34);t->setEditTriggers(QAbstractItemView::NoEditTriggers);return t;};
        turns=table({tr("连接段"),tr("左交点"),tr("右交点"),tr("转向"),tr("角度"),tr("下段宽 m")});turns->setObjectName("corners");turns->setMinimumHeight(76);left->addWidget(turns,1);
        turns->horizontalHeader()->setMinimumSectionSize(84);
        for(const auto& t:c.turns){const bool r=c.sides.value(t.first)==1;addTurn(r?t.second:t.first,r?t.first:t.second,t.degrees,t.nextWidth);}
        left->addWidget(new QLabel(tr("<b>推进基站</b>　交点自动分配 · 自由站不限位置")));
        stations=table({tr("基站 UUID"),tr("所属段"),tr("位置 / 角色")});stations->setObjectName("stations");stations->setRowCount(targets.size());left->addWidget(stations,3);
        for(int i=0;i<targets.size();++i){
            const auto id=targets[i];auto* item=new QTableWidgetItem(id);item->setTextAlignment(Qt::AlignCenter);stations->setItem(i,0,item);
            auto* seg=new QComboBox;seg->setEnabled(false);seg->setProperty("prior",segmentOf(c,id)-1);watch(seg);stations->setCellWidget(i,1,seg);
            auto* side=new QComboBox;side->addItems({tr("待指定"),tr("左侧"),tr("右侧"),tr("自由基站")});side->setCurrentIndex(c.sides.value(id,-1)+1);watch(side);stations->setCellWidget(i,2,side);
        }
        connect(plus,&QPushButton::clicked,this,[this]{addTurn();});connect(minus,&QPushButton::clicked,this,[this]{if(turns->rowCount()){turns->removeRow(turns->rowCount()-1);updateDraft();}});
        connect(enabled,&QCheckBox::toggled,this,[this]{updateDraft();});connect(widthBox,qOverload<double>(&QDoubleSpinBox::valueChanged),this,[this]{updateDraft();});
        auto* footer=new QHBoxLayout;root->addLayout(footer);auto* note=new QLabel(tr("沿推进方向区分左右 · 每个转弯至少选一侧交点"));note->setWordWrap(true);footer->addWidget(note,1);
        auto* cancel=new QPushButton(tr("取消"));auto* save=new QPushButton(tr("检查并应用"));save->setObjectName("applyForced");footer->addWidget(cancel);footer->addWidget(save);
        connect(cancel,&QPushButton::clicked,this,&QDialog::reject);connect(save,&QPushButton::clicked,this,[this]{updateDraft();if(draft.enabled&&!preview->error.isEmpty()){QMessageBox::warning(this,windowTitle(),preview->error);return;}if(apply && apply(draft))accept();});
        for(auto b:findChildren<QPushButton*>())b->setAutoDefault(false);
        updating=false;updateDraft();resize(QSize(1140,690).boundedTo(screen()->availableGeometry().size()-QSize(26,60)));
    }
};
}
