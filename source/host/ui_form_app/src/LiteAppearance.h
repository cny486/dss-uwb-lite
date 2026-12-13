#pragma once

#include <QCheckBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QVBoxLayout>
#include <functional>

namespace LiteAppearance {
struct Theme {
    QString id, name, window, panel, field, text, border, accent, onAccent;
    bool industrial() const { return id.startsWith(QStringLiteral("industrial-")); }
};

inline QString industrialStyle(const Theme& t) {
    const bool dark = t.id == "industrial-dark";
    QString css = QStringLiteral(R"(
QTabWidget::pane { border-radius: 6px; background: %1; }
QTabBar::tab, QTabBar::tab:hover:!selected, QTabBar::tab:selected {
  border: none; border-bottom: 3px solid transparent; border-radius: 0;
  min-width: 72px; padding: 9px 14px; margin-right: 2px; background: %2; color: %4;
}
QTabBar::tab:hover:!selected { background: %8; }
QTabBar::tab:selected { color: %7; border-bottom-color: %7; }
QTextEdit, QPlainTextEdit, QTextBrowser, QListWidget, QTableWidget,
QTableWidget#device_stats_table, QTextBrowser#config_status_log,
QWidget#config_root_panel, QWidget#config_side_panel, QWidget#config_stat_card,
QWidget#config_log_card, QWidget#config_footer_bar { border-radius: 6px; }
QTableView, QTreeView { selection-background-color: %8; selection-color: %4; }
QTableView::item:selected, QTreeView::item:selected { background: %8; color: %4; }
QHeaderView::section, QTableWidget#device_stats_table QHeaderView::section {
  padding: 7px 8px; border: none; border-bottom: 1px solid %5; font-weight: 600;
}
QLineEdit, QComboBox, QPushButton {
  min-height: 34px; padding: 0 10px; border: 1px solid %5; border-radius: 5px;
}
QLineEdit:focus, QComboBox:focus { background: %3; border-color: %7; }
QPushButton, QPushButton#refresh_status { background: %2; color: %4; border-color: %5; }
QPushButton:hover, QPushButton#refresh_status:hover { background: %8; color: %4; border-color: %7; }
QPushButton:pressed, QPushButton#refresh_status:pressed { background: %5; color: %4; }
QPushButton#sync_devs, QPushButton#send_cmd_btn, QPushButton#save_data_btn, QPushButton#send_config {
  background: %6; color: white; border-color: %6;
}
QPushButton#sync_devs:hover, QPushButton#send_cmd_btn:hover, QPushButton#save_data_btn:hover, QPushButton#send_config:hover {
  background: #1678cd; border-color: %7;
}
QPushButton#sync_devs:pressed, QPushButton#send_cmd_btn:pressed, QPushButton#save_data_btn:pressed, QPushButton#send_config:pressed {
  background: #094e8c; border-color: #094e8c;
}
QListWidget#themeGallery::item:selected { background: %8; color: %4; border: 1px solid %7; border-radius: 6px; }
)").arg(t.window, t.panel, t.field, t.text, t.border, t.accent,
        dark ? "#68bdff" : "#095fa6", dark ? "#193953" : "#d9ecff");
    css += QStringLiteral(R"(
QPushButton#send_all_btn { background: %1; border-color: %2; color: %3; }
QPushButton#send_all_btn:hover { background: %4; border-color: %3; }
QPushButton#send_all_btn:pressed { background: #905000; color: white; border-color: #905000; }
QPushButton:focus { border-color: %5; }
QPushButton:disabled, QPushButton#refresh_status:disabled, QPushButton#sync_devs:disabled,
QPushButton#send_cmd_btn:disabled, QPushButton#send_all_btn:disabled, QPushButton#send_config:disabled,
QPushButton#save_data_btn:disabled, QLineEdit:disabled { background: %6; color: %7; border-color: %8; }
)").arg(dark ? "#352d22" : "#fff6e5", dark ? "#977039" : "#c6862f",
        dark ? "#ffbf62" : "#824600", dark ? "#513c1e" : "#ffe7b8",
        dark ? "#85ceff" : "#085699", dark ? "#202b36" : "#e8edf2",
        dark ? "#899bad" : "#687a89", t.border);
    return css;
}

inline QString sheet(const Theme& t, const QString& classic) {
    if (t.id == "native") return {};
    if (t.id == "classic") return classic;
    // Retain Lite's metrics and status badge rules. Only override presentation colors.
    return classic + QStringLiteral(R"(
QMainWindow, QWidget#centralwidget, QTabWidget::pane, QScrollArea, QScrollArea > QWidget > QWidget {
  background: %1; color: %4; border-color: %5;
}
QWidget, QLabel, QCheckBox, QRadioButton, QGroupBox { color: %4; }
QLabel#config_page_title, QLabel#config_page_caption, QLabel#config_side_text,
QLabel#config_footer_label, QLabel#config_stat_title, QLabel#config_stat_value,
QLabel#config_stat_hint { color: %4; }
QWidget#config_root_panel, QWidget#config_side_panel, QWidget#config_stat_card[accent],
QWidget#config_stat_card, QWidget#config_log_card, QWidget#config_footer_bar,
QLabel#config_side_badge, QLabel#listen_status_badge,
QLCDNumber, QHeaderView::section, QTableWidget#device_stats_table QHeaderView::section,
QTableWidget#device_stats_table QTableCornerButton::section, QPushButton, QTabBar::tab {
  background: %2; color: %4; border-color: %5;
}
QAbstractItemView, QTableWidget, QTableWidget#device_stats_table, QListWidget, QTreeWidget,
QTextBrowser, QTextBrowser#config_status_log, QTextEdit, QPlainTextEdit, QLineEdit,
QComboBox, QAbstractSpinBox, QCheckBox::indicator, QMenu {
  background: %3; alternate-background-color: %2; color: %4; border-color: %5;
  selection-background-color: %6; selection-color: %7;
}
QTableView, QTableWidget#device_stats_table { gridline-color: %5; }
QPushButton:hover, QTabBar::tab:hover:!selected, QLineEdit:focus { background: %1; color: %4; border-color: %6; }
QTabBar::tab:selected, QCheckBox::indicator:checked, QPushButton:pressed,
QPushButton#sync_devs, QPushButton#refresh_status, QPushButton#send_cmd_btn,
QPushButton#send_all_btn, QPushButton#send_config, QPushButton#save_data_btn,
QListWidget#themeGallery::item:selected { background: %6; color: %7; border-color: %6; }
QPushButton:disabled, QLineEdit:disabled { color: %5; }
)").arg(t.window, t.panel, t.field, t.text, t.border, t.accent, t.onAccent)
        + (t.industrial() ? industrialStyle(t) : QString());
}

inline QPixmap preview(const QString& css, qreal scale, bool industrial) {
    QWidget sample;
    sample.setObjectName(QStringLiteral("centralwidget"));
    sample.setAttribute(Qt::WA_StyledBackground);
    auto* box = new QVBoxLayout(&sample);
    auto* tabs = new QTabWidget;
    box->addWidget(tabs);
    auto* page = new QWidget;
    tabs->addTab(page, QStringLiteral("设备概览"));
    tabs->addTab(new QWidget, QStringLiteral("采样统计"));
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(18, 16, 18, 16);
    layout->addWidget(new QLabel(QStringLiteral("设备地址   /   TCP")));
    auto* row = new QHBoxLayout;
    row->addWidget(new QLineEdit(QStringLiteral("192.168.1.20")), 1);
    auto* refresh = new QPushButton(QStringLiteral("刷新"));
    refresh->setObjectName(QStringLiteral("refresh_status"));
    row->addWidget(refresh);
    layout->addLayout(row);
    if (industrial) {
        layout->setContentsMargins(12, 6, 12, 6);
        layout->setSpacing(5);
        auto* actions = new QHBoxLayout;
        auto* send = new QPushButton(QStringLiteral("发送指令"));
        send->setObjectName(QStringLiteral("send_cmd_btn"));
        auto* all = new QPushButton(QStringLiteral("群发"));
        all->setObjectName(QStringLiteral("send_all_btn"));
        actions->addWidget(send);
        actions->addWidget(all);
        layout->addLayout(actions);
    }
    sample.setStyleSheet(css);
    sample.resize(420, 210);
    sample.ensurePolished();
    QPixmap image(sample.size() * scale);
    image.setDevicePixelRatio(scale);
    image.fill(sample.palette().window().color());
    sample.render(&image);
    return image;
}

inline void install(QTabWidget* tabs, QCheckBox* native, const QString& classic,
                    std::function<void(bool)> setNative, QWidget* window) {
    const QVector<Theme> themes = {
        {"classic", QStringLiteral("Lite Classic · 经典浅色"), {}, {}, {}, {}, {}, {}, {}},
        {"industrial-light", QStringLiteral("Industrial Light · 工业浅色"), "#edf2f7", "#f8fbfe", "#ffffff", "#192f43", "#a7bacb", "#095fa6", "#ffffff"},
        {"industrial-dark", QStringLiteral("Industrial Dark · 工业深色"), "#10171f", "#19232e", "#101923", "#edf4fa", "#496073", "#146bb7", "#ffffff"},
        {"fluent", QStringLiteral("Fluent Light · 现代浅色"), "#f3f3f3", "#ffffff", "#ffffff", "#202020", "#b9c4cf", "#0067c0", "#ffffff"},
        {"professional", QStringLiteral("Professional Dark · 专业深色"), "#191d23", "#242930", "#1d2127", "#e6eaf0", "#526073", "#409eff", "#091b2c"},
        {"one", QStringLiteral("One Dark · 深灰蓝"), "#21252b", "#282c34", "#1e2227", "#c6ccd8", "#505969", "#61afef", "#15212e"},
        {"dracula", QStringLiteral("Dracula · 蓝紫"), "#21222c", "#282a36", "#1e1f29", "#f8f8f2", "#555872", "#bd93f9", "#21222c"},
        {"teal", QStringLiteral("Material Teal · 青绿"), "#192326", "#233136", "#172125", "#e0f2f1", "#49616a", "#36c2b1", "#102825"},
        {"native", QStringLiteral("Qt 原生 · 跟随系统"), {}, {}, {}, {}, {}, {}, {}}
    };
    auto* page = new QWidget;
    page->setObjectName(QStringLiteral("tab_appearance"));
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(20, 16, 20, 16);
    auto* title = new QLabel;
    layout->addWidget(title);
    layout->addWidget(new QLabel(QStringLiteral("点击预览图即可切换主题，下次启动时自动恢复。")));
    auto* list = new QListWidget;
    list->setObjectName(QStringLiteral("themeGallery"));
    list->setViewMode(QListView::IconMode);
    list->setMovement(QListView::Static);
    list->setResizeMode(QListView::Adjust);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setIconSize(QSize(294, 147));
    list->setGridSize(QSize(324, 204));
    list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    layout->addWidget(list, 1);
    tabs->addTab(page, QStringLiteral("设置"));
    const QString key = QStringLiteral("appearance/theme");
    QSettings settings("dss", "uwb_station_lite");
    const QString saved = settings.value(key).toString();
    int initial = 0;
    for (int i = 0; i < themes.size(); ++i) {
        if (themes[i].id == saved) initial = i;
        const auto pix = preview(sheet(themes[i], classic), window->devicePixelRatioF(), themes[i].industrial());
        QIcon icon(pix);
        icon.addPixmap(pix, QIcon::Selected);
        new QListWidgetItem(icon, themes[i].name, list);
    }
    const int systemRow = themes.size() - 1;
    QObject::connect(list, &QListWidget::currentRowChanged, page, [=](int row) {
        if (row < 0 || row >= themes.size()) return;
        const bool system = row == systemRow;
        if (native) {
            QSignalBlocker block(native);
            native->setChecked(system);
        }
        setNative(system);
        if (!system) {
            const auto css = sheet(themes[row], classic);
            if (window->styleSheet() != css) window->setStyleSheet(css);
            list->setProperty("lastCustom", row);
        }
        title->setText(QStringLiteral("外观设置    /    当前主题：%1").arg(themes[row].name));
        QSettings prefs("dss", "uwb_station_lite");
        if (prefs.value(key).toString() != themes[row].id) prefs.setValue(key, themes[row].id);
    });
    if (native) QObject::connect(native, &QCheckBox::toggled, page, [=](bool enabled) {
        list->setCurrentRow(enabled ? systemRow : list->property("lastCustom").toInt());
    });
    list->setCurrentRow(initial);
}
} // namespace LiteAppearance
