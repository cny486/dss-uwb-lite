#pragma once
#include "TunnelPreview.h"
#include <QtWidgets/QApplication>
#include <QDialog>
#include <QHeaderView>
#include <QBoxLayout>
#include <QDoubleSpinBox>
#include <QTableWidget>
#include <QButtonGroup>
#include <QComboBox>
#include <QLabel>
#include <QPushButton>
#include <QMessageBox>
#include <QScreen>
#include <QSignalBlocker>
#include <QScrollArea>
#include <QGroupBox>
#include <QTimer>
#include <functional>

namespace tunnel_forced {
class Editor final:public QDialog {
    Sites sites;
    QComboBox *start,*forward,*wall;
    QDoubleSpinBox *widthBox;
    QPushButton* enabled;
    QTableWidget *stations;
    QComboBox *view;
    QVBoxLayout* stack;
    QScrollArea* scroll;
    QLabel *counts;
    QPushButton* removeLast;
    struct Segment {
        QGroupBox* panel;
        QGridLayout* fields;
        QDoubleSpinBox* width;
        QLabel* summary;
        QComboBox *left=nullptr,*right=nullptr,*dir=nullptr;
        QDoubleSpinBox* angle=nullptr;
    };
    QVector<Segment> sections;
    Segment& addSection(double width) {
        const int index=sections.size();
        auto* box=new QGroupBox(tr("第 %1 段").arg(index+1));
        box->setObjectName("segmentPanel");
        box->setStyleSheet("QGroupBox{font-weight:bold;color:#125b68;border:1px solid #bed5e3;border-radius:6px;margin-top:10px;padding-top:8px;} QGroupBox::title{subcontrol-origin:margin;left:10px;padding:0 5px;}");
        auto* grid=new QGridLayout(box);
        auto* w=new QDoubleSpinBox;
        w->setObjectName("segmentWidth");
        w->setDecimals(3);w->setRange(0,500);w->setSuffix(" m");w->setValue(width);
        grid->addWidget(new QLabel(tr("段宽")),0,0);grid->addWidget(w,0,1);
        if(index)grid->addWidget(new QLabel(tr("填 0 沿用前段宽度")),0,2,1,2);
        auto* summary=new QLabel;
        summary->setWordWrap(true);
        grid->addWidget(summary,4,0,1,4);
        stack->addWidget(box);
        connect(w,qOverload<double>(&QDoubleSpinBox::valueChanged),this,[this]{updateDraft();});
        sections.append(Segment{box,grid,w,summary});
        return sections.last();
    }
    QStringList targets;
    Preview* preview;
    bool updating=true;
    QComboBox* picker(QStringList items,QString current={}) {
        auto* box=new QComboBox;
        box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        box->setMinimumContentsLength(7);box->addItem(tr("未选"),QString());
        for(auto id:items) {
            box->addItem(id.startsWith("DSS-UWB-B-")?id.right(6):id,id);
            box->setItemData(box->count()-1,id,Qt::ToolTipRole);
        }
        if(!current.isEmpty()&&!items.contains(current)) box->addItem(tr("失效：")+current,current);
        box->setCurrentIndex(std::max(0,box->findData(current)));watch(box);return box;
    }
    void watch(QComboBox* b){connect(b,qOverload<int>(&QComboBox::currentIndexChanged),this,[this]{updateDraft();});}
    void addTurn(QString left={},QString rightId={},double degrees=90,double nextWidth=0) {
        auto& part=addSection(nextWidth);
        part.left=picker(targets,left);part.right=picker(targets,rightId);
        part.dir=new QComboBox;part.dir->addItems({tr("左转"),tr("右转")});
        part.dir->setCurrentIndex(degrees>0);watch(part.dir);
        part.angle=new QDoubleSpinBox;part.angle->setDecimals(1);part.angle->setRange(0,179.9);
        part.angle->setValue(std::abs(degrees));part.angle->setSuffix("°");
        connect(part.angle,qOverload<double>(&QDoubleSpinBox::valueChanged),this,[this]{updateDraft();});
        auto* g=part.fields;
        g->addWidget(new QLabel(tr("左交点")),1,0);g->addWidget(part.left,1,1);
        g->addWidget(new QLabel(tr("右交点")),1,2);g->addWidget(part.right,1,3);
        g->addWidget(new QLabel(tr("转向")),2,0);g->addWidget(part.dir,2,1);
        g->addWidget(new QLabel(tr("角度")),2,2);g->addWidget(part.angle,2,3);
    }
    static QComboBox* combo(QTableWidget* table,int i,int col){return static_cast<QComboBox*>(table->cellWidget(i,col));}
    void updateDraft(){
        if(updating)return;
        updating=true;
        Config c; c.enabled=enabled->isChecked();c.start=start->currentData().toString();c.forward=forward->currentData().toString();c.width=widthBox->value();
        c.sides[c.start]=c.sides[c.forward]=wall->currentIndex();
        for(int i=0;i<int(sections.size())-1;++i){
            const auto& part=sections.at(i+1);
            auto l=part.left->currentData().toString(),r=part.right->currentData().toString();
            if(!l.isEmpty()){c.sides[l]=0;c.segments[l]=i+1;}
            if(!r.isEmpty()){c.sides[r]=1;c.segments[r]=i+1;}
            const double a=part.angle->value();
            if(l.isEmpty() || (!r.isEmpty() && sites.value(r).confirmed && !sites.value(l).confirmed)) std::swap(l,r);
            c.turns.append(Corner{l,r,part.dir->currentIndex()?a:-a,part.width->value()});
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
            if(corner){const int s=c.segments[id];seg->addItem(tr("交点 %1 / %2").arg(s).arg(s+1));seg->setEnabled(false);continue;}
            const int role=side->currentIndex()-1;c.sides[id]=role;
            if(role==FreeStation || role<0){seg->addItem("—");seg->setEnabled(false);continue;}
            seg->setEnabled(true);
            for(int j=0;j<=int(sections.size())-1;++j)seg->addItem(tr("第 %1 段").arg(j+1));
            seg->setCurrentIndex(std::clamp(old,0,int(sections.size())-1));c.segments[id]=seg->currentIndex()+1;
        }
        draft=c;preview->model=c;preview->error=validate(c,sites);
        if(!c.enabled && !preview->error.isEmpty())preview->error=tr("当前选择关闭，退出无需补齐控制站或拐点。");
        refreshSection();updating=false;
    }
    void refreshSection(){
        double effective=draft.width;
        QVector<QStringList> left(sections.size()),right(sections.size());
        int pending=0,free=0;
        for(int i=0;i<targets.size();++i){
            const auto id=targets[i];
            const int role=draft.sides.value(id,-1);
            const int assigned=draft.segments.value(id)-1;
            if(role==FreeStation)++free;
            else if(role<0)++pending;
            else if(assigned>=0 && assigned<sections.size())
                (role==0?left:right)[assigned]<<id.right(6);
            stations->setRowHidden(i,view->currentIndex()>0 && role!=view->currentIndex()-2);
        }
        for(int i=0;i<sections.size();++i){
            auto& part=sections[i];
            if(i)part.width->setSpecialValueText(tr("同前 · %1 m").arg(effective));
            if(part.width->value()>0)effective=part.width->value();
            part.summary->setText(tr("左侧   %1\n右侧   %2")
                .arg(left[i].isEmpty()?tr("—"):left[i].join("  ·  "))
                .arg(right[i].isEmpty()?tr("—"):right[i].join("  ·  ")));
        }
        removeLast->setVisible(sections.size()>1);
        counts->setText(tr("共 %1 段    自由 %2    待指定 %3").arg(sections.size()).arg(free).arg(pending)
            + (pending ? tr("（强制推进时跳过）") : QString()));
        preview->activeSegment=0;preview->update();
    }
public:
    Config draft;
    std::function<bool(const Config&)> apply;
    void offer(const Suggestion& suggestion,bool fresh){
        auto* button=findChild<QPushButton*>("refillTunnel");
        auto* note=findChild<QLabel*>("inferenceNote");
        button->show();
        if(suggestion.config.forward.isEmpty()){
            button->setEnabled(false);
            button->setToolTip(suggestion.message);
            if(fresh)note->setText(suggestion.message);
            return;
        }
        preview->measured=suggestion.points;
        const auto fill=[this,suggestion,note]{
            updating=true;
            const auto& cfg=suggestion.config;
            enabled->setChecked(true);
            start->setCurrentIndex(start->findData(cfg.start));
            forward->setCurrentIndex(forward->findData(cfg.forward));
            widthBox->setValue(cfg.width);
            wall->setCurrentIndex(0);
            while(sections.size()>1){
                auto* panel=sections.takeLast().panel;
                stack->removeWidget(panel);
                delete panel;
            }
            for(auto t:cfg.turns){
                if(cfg.sides.value(t.first)==1)std::swap(t.first,t.second);
                addTurn(t.first,t.second,t.degrees,t.nextWidth);
            }
            view->setCurrentIndex(0);
            for(int row=0;row<targets.size();++row){
                const auto& id=targets[row];
                auto* side=combo(stations,row,2);
                auto* seg=combo(stations,row,1);
                side->setEnabled(true);
                side->setCurrentIndex(cfg.sides.value(id,-1)+1);
                seg->setEnabled(false);
                seg->setProperty("prior",cfg.segments.value(id,1)-1);
                const bool review=suggestion.review.contains(id) || !cfg.sides.contains(id);
                auto* item=stations->item(row,0);
                item->setBackground(review?QBrush(QColor("#ffedb1")):QBrush());
                item->setToolTip(!cfg.sides.contains(id)?tr("本批无可靠分配，请人工指定"):review?tr("请核对交点、侧别或定位偏差"):tr("根据自由定位自动填入"));
            }
            note->setText(tr("已自动填入 %1 台 · 黄色项请核对。%2").arg(cfg.segments.size()).arg(suggestion.message));
            updating=false;updateDraft();
        };
        connect(button,&QPushButton::clicked,this,[this,fill]{
            if(QMessageBox::question(this,tr("重新自动识别"),tr("用自由定位结果替换窗口中的分段和分配？检查并应用后才会保存。"),
                QMessageBox::Yes|QMessageBox::No,QMessageBox::No)==QMessageBox::Yes)fill();
        });
        if(fresh)fill();
        else preview->update();
    }
    Editor(const Config& c,const Sites& data,QWidget* parent=nullptr):QDialog(parent),sites(data){
        setWindowTitle(tr("强制隧道 · 推进基站"));setObjectName("forcedEditor");
        setStyleSheet("QDialog#forcedEditor{background:white;color:#173550;} #forcedEditor QLabel,#forcedEditor QCheckBox{color:#173550;background:transparent;} #forcedEditor QHeaderView::section{background:#eaf1f7;color:#344e68;border:0;padding:5px;} #forcedEditor QTableWidget{background:white;border:1px solid #dce5ee;color:#173550;gridline-color:#e3eaf1;} #forcedEditor QComboBox,#forcedEditor QDoubleSpinBox{background:white;color:#173550;border:1px solid #cfdeeb;padding:3px;} #forcedEditor QComboBox:disabled{background:#eef4f8;color:#57748b;} #forcedEditor QPushButton{padding:6px 12px;background:#edf3fa;color:#1d4562;border-radius:4px;} #forcedEditor QPushButton#applyForced{background:#126c67;color:white;font-weight:bold;} #forcedEditor QPushButton:hover{background:#d3e7f7;}");
        auto* root=new QVBoxLayout(this);root->setContentsMargins(16,14,16,14);root->setSpacing(10);
        auto* head=new QHBoxLayout;root->addLayout(head);
        auto* modes=new QButtonGroup(this);
        enabled=new QPushButton(tr("开启强制隧道"));
        enabled->setObjectName("forcedOn");
        auto* disabled=new QPushButton(tr("关闭强制隧道"));
        disabled->setObjectName("forcedOff");
        for(auto* b:{enabled,disabled}){
            b->setCheckable(true);
            modes->addButton(b);
            b->setStyleSheet("QPushButton{border:1px solid #b2c6d6;font-weight:bold;}"
                             "QPushButton:checked,QPushButton:checked:hover{background:#086659;color:white;border-color:#086659;}");
            head->addWidget(b);
        }
        (c.enabled?enabled:disabled)->setChecked(true);
        auto* refill=new QPushButton(tr("重新自动识别"));
        refill->setObjectName("refillTunnel");refill->hide();head->addWidget(refill);
        auto* state=new QLabel;
        state->setObjectName("forcedState");
        state->setWordWrap(true);
        head->addWidget(state,1);
        auto* exitMode=new QPushButton(tr("退出强制隧道"));
        exitMode->setObjectName("exitForced");
        exitMode->setToolTip(tr("立即关闭，保留已保存的隧道分段和坐标，不保存本窗口的编辑。"));
        exitMode->setVisible(c.enabled);
        head->addWidget(exitMode);
        // Exit uses the saved geometry, including stations currently unavailable in the editor.
        auto exitSaved=[this,c]{
            Config off=c;
            off.enabled=false;
            off.corrupt=false;
            if(apply && apply(off)) accept();
        };
        connect(exitMode,&QPushButton::clicked,this,exitSaved);
        auto* body=new QHBoxLayout;root->addLayout(body,1);body->setSpacing(14);
        auto* left=new QVBoxLayout;body->addLayout(left,11);preview=new Preview;body->addWidget(preview,12);
        QStringList anchors;
        for(auto i=sites.begin();i!=sites.end();++i)if(i->valid){if(!i->initial)targets<<i.key();else if(i->confirmed)anchors<<i.key();}
        scroll=new QScrollArea;
        scroll->setWidgetResizable(true);scroll->setFrameShape(QFrame::NoFrame);
        auto* contents=new QWidget;
        stack=new QVBoxLayout(contents);stack->setContentsMargins(0,0,5,0);
        stack->setSizeConstraint(QLayout::SetMinimumSize);
        stack->setAlignment(Qt::AlignTop);
        scroll->setWidget(contents);left->addWidget(scroll,5);
        auto& first=addSection(c.width);
        widthBox=first.width;
        auto* controls=first.fields;
        wall=new QComboBox;wall->addItems({tr("左侧"),tr("右侧")});wall->setCurrentIndex(c.sides.value(c.start)==1);watch(wall);
        start=picker(anchors,c.start);forward=picker(anchors,c.forward);
        controls->addWidget(new QLabel(tr("定向侧")),0,2);controls->addWidget(wall,0,3);
        controls->addWidget(new QLabel(tr("起点")),1,0);controls->addWidget(start,1,1);
        controls->addWidget(new QLabel(tr("同侧前方")),1,2);controls->addWidget(forward,1,3);
        auto* bar=new QHBoxLayout;left->addLayout(bar);
        auto* plus=new QPushButton(tr("＋ 添加下一段"));plus->setObjectName("addSegment");
        removeLast=new QPushButton(tr("删除末段"));removeLast->setObjectName("removeSegment");
        bar->addWidget(plus);bar->addWidget(removeLast);bar->addStretch();
        for(const auto& t:c.turns){const bool r=c.sides.value(t.first)==1;addTurn(r?t.second:t.first,r?t.first:t.second,t.degrees,t.nextWidth);}
        auto* filter=new QHBoxLayout;left->addLayout(filter);
        view=new QComboBox;view->setObjectName("stationView");view->addItems({tr("全部基站"),tr("待指定"),tr("左侧"),tr("右侧"),tr("自由基站")});
        counts=new QLabel;counts->setObjectName("stationCounts");counts->setWordWrap(true);filter->addWidget(view);filter->addWidget(counts,1);
        stations=new QTableWidget(targets.size(),3);stations->setObjectName("stations");
        stations->setHorizontalHeaderLabels({tr("基站 UUID"),tr("所属段"),tr("位置 / 角色")});
        stations->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        stations->verticalHeader()->hide();stations->verticalHeader()->setDefaultSectionSize(34);
        stations->setEditTriggers(QAbstractItemView::NoEditTriggers);left->addWidget(stations,3);
        for(int i=0;i<targets.size();++i){
            const auto id=targets[i];auto* item=new QTableWidgetItem(id);item->setTextAlignment(Qt::AlignCenter);stations->setItem(i,0,item);
            auto* seg=new QComboBox;seg->setEnabled(false);seg->setProperty("prior",segmentOf(c,id)-1);watch(seg);stations->setCellWidget(i,1,seg);
            auto* side=new QComboBox;side->addItems({tr("待指定"),tr("左侧"),tr("右侧"),tr("自由基站")});side->setCurrentIndex(c.sides.value(id,-1)+1);
            connect(side,qOverload<int>(&QComboBox::currentIndexChanged),this,[this,seg](int index){
                if(!seg->isEnabled() && (index==1 || index==2))seg->setProperty("prior",int(sections.size())-1);
                updateDraft();
            });stations->setCellWidget(i,2,side);
        }
        connect(view,qOverload<int>(&QComboBox::currentIndexChanged),this,[this]{refreshSection();});
        connect(plus,&QPushButton::clicked,this,[this]{
            addTurn();updateDraft();
            QTimer::singleShot(0,this,[this]{scroll->ensureWidgetVisible(sections.last().panel);});
        });
        connect(removeLast,&QPushButton::clicked,this,[this]{
            const int i=int(sections.size())-1;if(!i)return;
            if(QMessageBox::question(this,tr("删除末段"),tr("删除第 %1 段及入口交点？末段基站将并入前段，应用后生效。").arg(i+1),QMessageBox::Yes|QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes)return;
            updating=true;
            auto* panel=sections.takeLast().panel;
            stack->removeWidget(panel);panel->hide();panel->deleteLater();
            updating=false;updateDraft();
        });

        auto* footer=new QHBoxLayout;root->addLayout(footer);auto* note=new QLabel(tr("沿推进方向分左右。选侧后可修改所属段。每次转弯至少指定一侧交点。"));note->setObjectName("inferenceNote");note->setWordWrap(true);footer->addWidget(note,1);
        auto* cancel=new QPushButton(tr("取消"));auto* save=new QPushButton(tr("检查并应用"));save->setObjectName("applyForced");footer->addWidget(cancel);footer->addWidget(save);
        const auto showMode=[this,state,save,wasOn=c.enabled]{
            const bool on=enabled->isChecked();
            state->setText(on ? (wasOn?tr("当前已开启 · 辅助约束暂停"):tr("待开启 · 检查并应用后生效"))
                              : (wasOn?tr("待关闭 · 保留已保存分段，放弃本次编辑"):tr("当前已关闭 · 保留辅助约束")));
            save->setText(!on && wasOn?tr("应用关闭"):tr("检查并应用"));
            updateDraft();
        };
        connect(enabled,&QPushButton::toggled,this,showMode);
        showMode();
        connect(cancel,&QPushButton::clicked,this,&QDialog::reject);
        connect(save,&QPushButton::clicked,this,[this,wasOn=c.enabled,exitSaved]{
            if(wasOn && !enabled->isChecked()){exitSaved();return;}
            updateDraft();
            if(draft.enabled&&!preview->error.isEmpty()){QMessageBox::warning(this,windowTitle(),preview->error);return;}
            if(apply && apply(draft))accept();
        });
        for(auto b:findChildren<QPushButton*>())b->setAutoDefault(false);
        updating=false;updateDraft();resize(QSize(1250,820).boundedTo(screen()->availableGeometry().size()-QSize(26,60)));
    }
};
}
