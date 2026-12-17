#pragma once
#include "TunnelRouteSettings.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

namespace tunnel_route {
namespace editor {

inline QString directionName(int direction)
{
    return direction<0 ? QStringLiteral("左转") :
        direction>0 ? QStringLiteral("右转") : QStringLiteral("自动");
}

inline void styleDialog(QDialog& dialog)
{
    // Lite themes style the fields and labels but leave the dialog background native.
    dialog.ensurePolished();
    if (!dialog.testAttribute(Qt::WA_StyleSheet)) return;
    QLineEdit field(&dialog);
    field.ensurePolished();
    dialog.setStyleSheet(QStringLiteral(
        "QDialog { background: %1; }"
        "QLineEdit, QComboBox, QPushButton { min-height: 24px; padding: 2px 6px; border-radius: 5px; }"
        "QComboBox QLineEdit { min-height: 0; padding: 0; border: none; }"
        "QPushButton { min-width: 64px; }").arg(field.palette().base().color().name()));
}

inline QLabel* errorLabel(QWidget* parent)
{
    auto* label=new QLabel(parent);
    label->setObjectName("routeError");
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setStyleSheet(parent->palette().window().color().lightness()<128 ?
        "color:#ff9b8b;" : "color:#ab321c;");
    return label;
}

inline QDialogButtonBox* buttons(QWidget* parent)
{
    auto* box=new QDialogButtonBox(QDialogButtonBox::Save|QDialogButtonBox::Cancel,parent);
    box->button(QDialogButtonBox::Save)->setText(QStringLiteral("保存"));
    box->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    return box;
}

inline bool editTurn(QWidget* owner,const QStringList& stations,Config& staged,int& index)
{
    const Turn old=index<0 ? Turn{} : staged.turns.at(index);
    QDialog dialog(owner);
    dialog.setObjectName("routeTurnEditor");
    styleDialog(dialog);
    dialog.setWindowTitle(index<0 ? QStringLiteral("添加拐点") : QStringLiteral("修改拐点"));
    auto* layout=new QVBoxLayout(&dialog);
    auto* tip=new QLabel(QStringLiteral("选择工程基站，或输入唯一的 UUID 尾号（如 713）。\n"
        "起始站留空时，使用左右首站中编号较小的站。"));
    tip->setWordWrap(true);
    layout->addWidget(tip);
    auto* form=new QFormLayout;
    layout->addLayout(form);
    auto* name=new QLineEdit(old.name);
    name->setObjectName("turnName");
    name->setPlaceholderText(QStringLiteral("选填"));
    form->addRow(QStringLiteral("拐点名称"),name);
    auto station=[&](const char* id,const QString& title,const QString& value) {
        auto* box=new QComboBox;
        box->setObjectName(id);
        box->setEditable(true);
        box->setInsertPolicy(QComboBox::NoInsert);
        box->setCompleter(nullptr);
        box->addItem(QString());
        box->addItems(stations);
        if (!value.isEmpty() && !stations.contains(value)) box->addItem(value);
        box->setCurrentText(value);
        form->addRow(title,box);
        return box;
    };
    auto* start=station("turnStart",QStringLiteral("起始站"),old.start);
    auto* left=station("turnLeft",QStringLiteral("左侧首站"),old.left);
    auto* right=station("turnRight",QStringLiteral("右侧首站"),old.right);
    auto* end=station("turnExit",QStringLiteral("出弯站"),old.exit);
    end->lineEdit()->setPlaceholderText(QStringLiteral("选填，出弯后直段的第一站"));
    auto* direction=new QComboBox;
    direction->setObjectName("turnDirection");
    for (const int value:{0,-1,1}) direction->addItem(directionName(value),value);
    direction->setCurrentIndex(direction->findData(old.direction));
    form->addRow(QStringLiteral("转向"),direction);
    auto field=[](const QString& id,const QString& hint,std::optional<double> value) {
        auto* input=new QLineEdit;
        input->setObjectName(id);
        input->setPlaceholderText(hint);
        if (value) input->setText(QString::number(*value,'g',15));
        return input;
    };
    auto* coordinates=new QHBoxLayout;
    auto* x=field("turnX",{},old.centre ? std::optional<double>(old.centre->x()) : std::nullopt);
    auto* y=field("turnY",{},old.centre ? std::optional<double>(old.centre->y()) : std::nullopt);
    coordinates->addWidget(new QLabel("X"));
    coordinates->addWidget(x);
    coordinates->addWidget(new QLabel("Y"));
    coordinates->addWidget(y);
    form->addRow(QStringLiteral("弯道起点中心线坐标\n（m，选填）"),coordinates);
    auto* radius=field("turnRadius",QStringLiteral("正数"),old.radius);
    auto* angle=field("turnAngle",QStringLiteral("大于 0，最大 180"),old.angle);
    form->addRow(QStringLiteral("半径（m，选填）"),radius);
    form->addRow(QStringLiteral("角度（°，选填）"),angle);
    auto* enabled=new QCheckBox(QStringLiteral("启用该拐点"));
    enabled->setChecked(old.enabled);
    form->addRow(enabled);
    auto* error=errorLabel(&dialog);
    layout->addWidget(error);
    auto* actions=buttons(&dialog);
    layout->addWidget(actions);
    actions->button(QDialogButtonBox::Save)->setText(QStringLiteral("确定"));
    QObject::connect(actions,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    Config next;
    QObject::connect(actions,&QDialogButtonBox::accepted,&dialog,[&] {
        Turn t;
        t.enabled=enabled->isChecked();
        t.direction=direction->currentData().toInt();
        t.name=name->text().trimmed();
        QString issue;
        if (!settings::resolveStation(start->currentText(),stations,old.start,t.start,issue) ||
            !settings::resolveStation(left->currentText(),stations,old.left,t.left,issue) ||
            !settings::resolveStation(right->currentText(),stations,old.right,t.right,issue) ||
            !settings::resolveStation(end->currentText(),stations,old.exit,t.exit,issue)) {
            error->setText(issue);
            return;
        }
        auto number=[&](QLineEdit* input)->std::optional<double> {
            const auto text=input->text().trimmed();
            if (text.isEmpty()) return {};
            bool ok=false;
            const double value=text.toDouble(&ok);
            if (!ok || !std::isfinite(value)) issue=QStringLiteral("请用数字填写坐标、半径和角度。");
            return value;
        };
        const auto px=number(x),py=number(y);
        if (px && py) t.centre=QPointF(*px,*py);
        else if (px || py) issue=QStringLiteral("请同时填写 X 和 Y，或同时留空。");
        t.radius=number(radius);
        t.angle=number(angle);
        next=staged;
        const int current=index<0 ? int(next.turns.size()) : index;
        if (index<0) next.turns.append(t);
        else next.turns[index]=t;
        // Keep the edited row selected after validation sorts the list.
        const auto startId=settings::serial(settings::startKey(t));
        int destination=0;
        for (int i=0;i<next.turns.size();++i) {
            const auto other=settings::serial(settings::startKey(next.turns.at(i)));
            if (other<startId || (other==startId && i<current)) ++destination;
        }
        if (issue.isEmpty()) issue=settings::validate(next);
        if (!issue.isEmpty()) {error->setText(issue);return;}
        index=destination;
        dialog.accept();
    });
    dialog.resize(440,dialog.sizeHint().height());
    if (dialog.exec()!=QDialog::Accepted) return false;
    staged=next;
    return true;
}

} // namespace editor

inline bool editConfig(QWidget* owner,const QStringList& stationKeys,Config& staged)
{
    Config draft=staged;
    QStringList stations;
    for (const auto& key:stationKeys)
        if (settings::isStationKey(key)) stations.append(key);
    stations.removeDuplicates();
    std::sort(stations.begin(),stations.end(),[](const auto& a,const auto& b){
        return settings::serial(a)<settings::serial(b);
    });

    QDialog dialog(owner);
    dialog.setObjectName("routeEditor");
    editor::styleDialog(dialog);
    dialog.setWindowTitle(QStringLiteral("拐点管理"));
    auto* layout=new QVBoxLayout(&dialog);
    auto* options=new QHBoxLayout;
    auto* detect=new QCheckBox(QStringLiteral("自动检测拐弯"));
    auto* pause=new QCheckBox(QStringLiteral("偏差超限时暂停"));
    detect->setObjectName("routeDetect");
    pause->setObjectName("routePause");
    detect->setChecked(draft.detect);
    pause->setChecked(draft.pause);
    options->addWidget(detect);
    options->addWidget(pause);
    options->addStretch();
    layout->addLayout(options);
    auto* thresholds=new QHBoxLayout;
    auto threshold=[&](const char* id,const QString& title,double value) {
        thresholds->addWidget(new QLabel(title));
        auto* input=new QDoubleSpinBox;
        input->setObjectName(id);
        input->setDecimals(3);
        input->setRange(0.001,99999);
        input->setSingleStep(0.05);
        input->setSuffix(" m");
        input->setValue(value);
        thresholds->addWidget(input);
        return input;
    };
    auto* snap=threshold("routeSnap",QStringLiteral("贴线偏差"),draft.snap);
    auto* alert=threshold("routeAlert",QStringLiteral("暂停阈值"),draft.alert);
    thresholds->addStretch();
    layout->addLayout(thresholds);
    auto* help=new QLabel(QStringLiteral("按站号从小到大推进。未填出弯站时，弯段延续到下一启用拐点之前，"
        "最后一个弯段延续到末站。停用的拐点保留设置。"));
    help->setWordWrap(true);
    layout->addWidget(help);
    auto* table=new QTableWidget(0,7);
    table->setObjectName("routeTurns");
    table->setHorizontalHeaderLabels({"状态","名称","起始站","左侧首站","右侧首站","出弯站","转向"});
    table->verticalHeader()->hide();
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1,QHeaderView::Stretch);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(true);
    layout->addWidget(table,1);
    auto* row=new QHBoxLayout;
    layout->addLayout(row);
    auto button=[&](const char* id,const QString& label) {
        auto* control=new QPushButton(label);
        control->setObjectName(id);
        control->setAutoDefault(false);
        row->addWidget(control);
        return control;
    };
    auto* add=button("routeAdd",QStringLiteral("添加拐点"));
    auto* change=button("routeEdit",QStringLiteral("修改"));
    auto* toggle=button("routeToggle",QStringLiteral("停用"));
    auto* remove=button("routeRemove",QStringLiteral("删除"));
    row->addStretch();
    auto* error=editor::errorLabel(&dialog);
    layout->addWidget(error);
    auto* actions=editor::buttons(&dialog);
    layout->addWidget(actions);
    auto selectionChanged=[&] {
        const int index=table->currentRow();
        const bool selected=index>=0 && index<draft.turns.size();
        for (auto* control:{change,toggle,remove}) control->setEnabled(selected);
        toggle->setText(selected && !draft.turns.at(index).enabled ? QStringLiteral("启用") : QStringLiteral("停用"));
    };
    QObject::connect(table,&QTableWidget::itemSelectionChanged,&dialog,selectionChanged);
    auto refresh=[&](int selected) {
        const auto missing=settings::missingStations(draft,stations);
        error->setText(missing.isEmpty() ? QString() :
            QStringLiteral("当前推进站列表缺少 %1。原分段仍按站号生效，请核对是否改号或变更分工。")
                .arg(missing.join("、")));
        table->setRowCount(0);
        for (const auto& turn:std::as_const(draft.turns)) {
            const int index=table->rowCount();
            table->insertRow(index);
            const QStringList values{turn.enabled?"启用":"停用",turn.name,turn.start,turn.left,turn.right,
                                     turn.exit,editor::directionName(turn.direction)};
            for (int col=0;col<values.size();++col) {
                const auto value=values[col];
                auto* cell=new QTableWidgetItem(col>=2 && col<=5 ? settings::serial(value) : value);
                cell->setToolTip(value);
                table->setItem(index,col,cell);
            }
        }
        if (table->rowCount()) table->selectRow(std::min(selected,table->rowCount()-1));
        selectionChanged();
    };
    auto edit=[&](int index) {
        if (editor::editTurn(&dialog,stations,draft,index)) refresh(index);
    };
    QObject::connect(add,&QPushButton::clicked,&dialog,[&]{edit(-1);});
    QObject::connect(change,&QPushButton::clicked,&dialog,[&]{edit(table->currentRow());});
    QObject::connect(table,&QTableWidget::cellDoubleClicked,&dialog,[&](int index,int){edit(index);});
    QObject::connect(remove,&QPushButton::clicked,&dialog,[&]{
        const int index=table->currentRow();
        if (index<0) return;
        draft.turns.removeAt(index);
        refresh(index);
    });
    QObject::connect(toggle,&QPushButton::clicked,&dialog,[&]{
        const int index=table->currentRow();
        if (index<0) return;
        Config next=draft;
        next.turns[index].enabled=!next.turns[index].enabled;
        const auto issue=settings::validate(next);
        if (!issue.isEmpty()) { error->setText(issue);return; }
        draft=next;
        refresh(index);
    });
    QObject::connect(actions,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    QObject::connect(actions,&QDialogButtonBox::accepted,&dialog,[&] {
        draft.detect=detect->isChecked();
        draft.pause=pause->isChecked();
        draft.snap=snap->value();
        draft.alert=alert->value();
        Config sorted=draft;
        const auto issue=settings::validate(sorted);
        if (!issue.isEmpty()) {error->setText(issue);return;}
        draft=sorted;
        dialog.accept();
    });
    refresh(0);
    dialog.resize(740,440);
    if (dialog.exec()!=QDialog::Accepted) return false;
    staged=draft;
    return true;
}

} // namespace tunnel_route
