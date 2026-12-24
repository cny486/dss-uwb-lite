#pragma once
#include "../../common/RangeModel.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QPainter>
#include <QDialog>
#include <QTabWidget>
#include <QGridLayout>
#include <QDialogButtonBox>
#include <QVBoxLayout>
#include <QTableWidget>
#include <QHeaderView>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QLabel>
#include <QPushButton>
#include <QMessageBox>

namespace range_panel {
using namespace distance_profile;
inline QString text(double n){return QString::number(n,'f',6);}
inline QString formula(Model m){
    if(!m.mode) return QStringLiteral("分段线性插值");
    return (m.mode==1?QStringLiteral("D = %1 × d + (%2)"):QStringLiteral("D = d + %1 × ln(d/1m) + (%2)")).arg(text(m.a),text(m.b));
}
inline Model fromEntries(QJsonArray entries,int ch,Knots* points=nullptr){
    Model m;
    for(auto v:entries){
        const auto p=v.toObject();
        if(p["channel"].toInt()!=ch) continue;
        if(points) (*points)[p["query_meters"].toDouble(p["actual_meters"].toDouble())]=p["offset_meters"].toDouble();
        m=Model::decode(p["range_model"].toString().toStdString());
    }
    return m;
}
struct Plot:QWidget {
    Knots k;
    Model model;
    Plot(Knots points,Model m):k(points),model(m){setMinimumSize(490,192);}
    void paintEvent(QPaintEvent*) override {
        if(k.empty()) return;
        QPainter p(this);p.setRenderHint(QPainter::Antialiasing);
        double l=k.begin()->first,r=k.rbegin()->first,margin=std::max(.02,(r-l)*.22);
        double x0=std::max(l*.25,l-margin),x1=r+margin,y0=-.001,y1=.001;
        auto bounds=[&](double y){y0=std::min(y0,y);y1=std::max(y1,y);};
        for(auto [x,y]:k) bounds(y);
        Model base=model,low=model,high=model;
        base.a=model.a0;base.b=model.b0;
        auto band=[&](double x){
            bool neg=model.mode==2 && (model.extend?x:std::clamp(x,l,r))<1;
            low.a=neg?model.hiA:model.loA;high.a=neg?model.loA:model.hiA;
            low.b=model.loB;high.b=model.hiB;
            return std::make_pair(low.correction(k,x),high.correction(k,x));
        };
        QVector<Model> lines;
        for(int i=0;i<3;++i){
            Model m;m.mode=i;m.extend=model.extend;
            if(i!=model.mode && m.fit(k)) lines<<m;
        }
        lines<<base<<model;
        QVector<double> xs;
        for(int i=0;i<=160;++i) xs<<x0+i*(x1-x0)/160;
        for(auto [x,y]:k) xs<<x;
        std::sort(xs.begin(),xs.end());
        for(double x:xs){
            for(auto m:lines) bounds(m.correction(k,x));
            auto [a,b]=band(x);bounds(a);bounds(b);
        }
        const QRectF rect(73,24,width()-102,height()-66);
        auto pt=[&](double x,double y){return QPointF(rect.left()+rect.width()*(x-x0)/(x1-x0),rect.bottom()-rect.height()*(y-y0)/(y1-y0));};
        p.drawText(6,16,tr("补偿 (m)   蓝 · 插值   绿 · 线性   橙 · Log   灰 · 初始   粗线 · 当前   阴影 · 浮动范围"));
        for(int i=0;i<=4;++i){
            double y=y0+(y1-y0)*i/4,x=x0+(x1-x0)*i/4;
            p.setPen(palette().mid().color());p.drawLine(pt(x0,y),pt(x1,y));
            p.setPen(palette().text().color());p.drawText(4,int(pt(x,y).y()+4),QString::number(y,'f',3));
            p.drawText(int(pt(x,y).x()-20),height()-23,QString::number(x,'f',2));
        }
        p.drawText(width()/2-50,height()-3,tr("原始测距 (m)"));
        QPolygonF shade;
        for(auto x:xs) shade<<pt(x,band(x).first);
        for(auto it=xs.crbegin();it!=xs.crend();++it)shade<<pt(*it,band(*it).second);
        p.setPen(Qt::NoPen);p.setBrush(QColor(88,151,205,44));p.drawPolygon(shade);
        QColor colors[]={"#2375ce","#139551","#dc790b"};
        for(int i=0;i<lines.size();++i){
            auto m=lines[i];
            for(int j=1;j<xs.size();++j){
                double x=xs[j-1],z=xs[j];
                p.setPen(QPen(i==lines.size()-2?QColor("#808080"):colors[m.mode],i==lines.size()-1?3:1.3,
                          x<l || z>r?Qt::DashLine:Qt::SolidLine));
                p.drawLine(pt(x,m.correction(k,x)),pt(z,m.correction(k,z)));
            }
        }
        std::vector<double> errs;
        for(auto [x,y]:k) errs.push_back(std::abs(y-model.correction(k,x)));
        double cut=std::max(.001,3*1.4826*median(errs));
        p.setPen(Qt::NoPen);
        int i=0;
        for(auto [x,y]:k){p.setBrush(errs[i++]>cut?QColor("#dc3333"):palette().text().color());p.drawEllipse(pt(x,y),4,4);}
    }
};
inline bool configure(QWidget* parent,Knots k,Model& current,bool locked=false){
    if(k.empty()){QMessageBox::information(parent,"距离标定","请选择已有标定点的通道或先采集。");return false;}
    QDialog dlg(parent);dlg.setWindowTitle("补偿曲线与参数 · 距离单位 m");
    QVBoxLayout root(&dlg);
    auto modes=new QComboBox;modes->addItems({"分段线性插值","强制线性拟合","Log 对数拟合"});
    modes->setCurrentIndex(current.mode);modes->setEnabled(!locked);
    auto outside=new QComboBox;outside->addItems({"越界 · 最近端点补偿","越界 · 继续沿曲线外推"});
    outside->setCurrentIndex(current.extend);outside->setEnabled(!locked);
    QHBoxLayout row;root.addLayout(&row);row.addWidget(modes);row.addWidget(outside);
    auto reset=new QPushButton("恢复初始参数");row.addWidget(reset);
    auto graph=new Plot(k,current);root.addWidget(graph,2);
    auto info=new QLabel;info->setWordWrap(true);root.addWidget(info);
    QGridLayout grid;root.addLayout(&grid);
    QCheckBox *vary[2]={new QCheckBox("整网优化 A"),new QCheckBox("整网优化 B")};
    QDoubleSpinBox* spin[4];
    for(int i=0;i<4;++i){
        auto d=spin[i]=new QDoubleSpinBox;
        d->setRange(-1000,1000);d->setDecimals(10);d->setSingleStep(i<2?.001:.01);
        d->setPrefix(i%2?"上限  ":"下限  ");grid.addWidget(d,i/2,1+i%2);
    }
    for(int i=0;i<2;++i)grid.addWidget(vary[i],i,0);
    auto fitTable=new QTableWidget(4,5);
    fitTable->verticalHeader()->setDefaultSectionSize(24);
    fitTable->setHorizontalHeaderLabels({"模型","平均绝对误差","RMSE","最大误差","留一 RMSE"});
    auto errors=new QTableWidget(int(k.size()),5);
    errors->setHorizontalHeaderLabels({"参考距离","原始测距","拟合补偿","修正距离","残差"});
    auto tabs=new QTabWidget;
    tabs->addTab(fitTable,"效果对比");tabs->addTab(errors,"标定点");
    for(auto t:{fitTable,errors}){
        t->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        t->setEditTriggers(QAbstractItemView::NoEditTriggers);
    }
    root.addWidget(tabs,1);
    auto buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(locked?"开始计算":"确认");
    buttons->button(QDialogButtonBox::Cancel)->setText("取消");
    root.addWidget(buttons);
    QObject::connect(buttons,&QDialogButtonBox::accepted,&dlg,&QDialog::accept);
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dlg,&QDialog::reject);
    Model options[3];bool present[3]={};
    for(int i=0;i<3;++i){
        options[i].mode=i;
        options[i].varyA=options[i].varyB=i!=0;
        present[i]=options[i].fit(k);
    }
    options[current.mode]=current;
    Model candidate;
    bool changing=false;
    auto update=[&]{
        if(changing)return;
        int index=modes->currentIndex();
        auto& m=options[index];
        m.extend=outside->currentIndex();m.varyA=index && vary[0]->isChecked();m.varyB=index && vary[1]->isChecked();
        if(index){
            const auto val=[&](int i,double old){return std::abs(spin[i]->value()-old)<1e-10?old:spin[i]->value();};
            m.loA=val(0,m.loA);m.hiA=val(1,m.hiA);m.loB=val(2,m.loB);m.hiB=val(3,m.hiB);
        }
        candidate=m;
        bool ok=present[index] && m.valid() && (!(m.mode||m.extend)||k.size()>1);
        for(auto [x,y]:k) if(!(x+m.correction(k,x)>0)) ok=false;
        buttons->button(QDialogButtonBox::Ok)->setEnabled(ok);
        info->setText(ok ? QString("%1    范围 %2 ～ %3 m    %4 点    初始 A %5 / B %6%7").arg(formula(m),text(k.begin()->first),text(k.rbegin()->first)).arg(k.size()).arg(text(m.a0),text(m.b0),k.size()<3?" · 冗余不足":"")
            : QString("请检查参数边界、正距离和有效标定点。拟合或外推至少需要两个不同距离。"));
        graph->model=m;graph->update();
        int row=0;
        for(auto [x,y]:k){
            int col=0;double c=m.correction(k,x);
            for(double d:{x+y,x,c,x+c,c-y})errors->setItem(row,col++,new QTableWidgetItem(text(d)));
            ++row;
        }
        fitTable->clearContents();
        for(int i=-1;i<3;++i){
            Model f=i<0?Model{}:options[i];f.extend=m.extend;
            if(i>=0 && !present[i])continue;
            double sum=0,sq=0,mx=0,cv=0;bool valid=k.size()>=3 && k.size()<=128;
            for(auto [x,y]:k){
                double d=std::abs((i<0?0:f.correction(k,x))-y);
                sum+=d;sq+=d*d;mx=std::max(mx,d);
                if(valid){
                    auto train=k;train.erase(x);auto test=f;
                    if(i>=0 && !test.fit(train))valid=false;
                    double e=(i<0?0:test.correction(train,x))-y;cv+=e*e;
                }
            }
            int j=0;
            for(auto cell:QStringList{i<0?QString("未补偿"):modes->itemText(i),text(sum/k.size()),text(std::sqrt(sq/k.size())),text(mx),valid?text(std::sqrt(cv/k.size())):QString("—")})
                fitTable->setItem(i+1,j++,new QTableWidgetItem(cell));
        }
    };
    auto load=[&]{
        changing=true;
        auto m=options[modes->currentIndex()];
        int i=0;
        for(double x:{m.loA,m.hiA,m.loB,m.hiB})spin[i++]->setValue(x);
        vary[0]->setChecked(m.varyA);vary[1]->setChecked(m.varyB);
        for(auto d:spin)d->setEnabled(m.mode);
        for(auto v:vary)v->setEnabled(m.mode);
        changing=false;update();
    };
    QObject::connect(modes,&QComboBox::currentIndexChanged,&dlg,load);
    QObject::connect(outside,&QComboBox::currentIndexChanged,&dlg,update);
    for(auto d:spin)QObject::connect(d,&QDoubleSpinBox::valueChanged,&dlg,update);
    for(auto v:vary)QObject::connect(v,&QCheckBox::toggled,&dlg,update);
    QObject::connect(reset,&QPushButton::clicked,&dlg,[&]{auto& m=options[modes->currentIndex()];m.a=m.a0;m.b=m.b0;load();});
    load();dlg.resize(800,660);
    if(dlg.exec()!=QDialog::Accepted)return false;
    current=candidate;return true;
}
}
