/********************************************************************************
** Form generated from reading UI file 'form_edge.ui'
**
** Created by: Qt User Interface Compiler version 6.9.1
**
** WARNING! All changes made in this file will be lost when recompiling UI file!
********************************************************************************/

#ifndef FORM_EDGE_H
#define FORM_EDGE_H

#include <QtCore/QVariant>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QGridLayout>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLCDNumber>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMainWindow>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSpacerItem>
#include <QtWidgets/QTabWidget>
#include <QtWidgets/QTextBrowser>
#include <QtWidgets/QTextEdit>
#include <QtWidgets/QVBoxLayout>
#include <QtWidgets/QWidget>
#include "qcustomplot.h"

QT_BEGIN_NAMESPACE

class Ui_MainWindow
{
public:
    QWidget *centralwidget;
    QGridLayout *gridLayout_2;
    QTabWidget *tabWidget;
    QWidget *tab_system_status;
    QVBoxLayout *verticalLayout_2;
    QHBoxLayout *horizontalLayout;
    QTextBrowser *sys_status_texts;
    QVBoxLayout *verticalLayout;
    QLabel *listen_status_badge;
    QPushButton *sync_devs;
    QPushButton *udp_brod;
    QPushButton *server_status_btn;
    QLabel *label_2;
    QLCDNumber *lcdNumber_2;
    QCheckBox *checkBox;
    QCheckBox *checkBox_2;
    QCheckBox *low_power_mode;
    QLabel *label;
    QLCDNumber *lcdNumber;
    QPushButton *refresh_status;
    QWidget *tab_3;
    QVBoxLayout *verticalLayout_multi_channel_wave;
    QCustomPlot *multi_channel_wave;
    QWidget *horizontalLayoutWidget;
    QHBoxLayout *horizontalLayout_5;
    QPushButton *pauseBtn;
    QPushButton *refreshBtn;
    QCheckBox *normalizeCheck;
    QCheckBox *avgCheck;
    QCheckBox *bit24Check;
    QCheckBox *filterCheck;
    QLineEdit *lowcutEdit;
    QCheckBox *highpassCheck;
    QLineEdit *highcutEdit;
    QLineEdit *orderEdit;
    QWidget *horizontalLayoutWidget_2;
    QHBoxLayout *horizontalLayout_6;
    QWidget *horizontalLayoutWidget_3;
    QHBoxLayout *amplitudeLayout;
    QCheckBox *wienerCheck;
    QLineEdit *wienerStrengthEdit;
    QLineEdit *wienerWindowEdit;
    QSpacerItem *horizontalSpacer_9;
    QSpacerItem *horizontalSpacer_10;
    QSpacerItem *horizontalSpacer_8;
    QSpacerItem *horizontalSpacer_7;
    QCheckBox *num_avg;
    QSpacerItem *horizontalSpacer_6;
    QSpacerItem *horizontalSpacer_5;
    QSpacerItem *horizontalSpacer_3;
    QSpacerItem *horizontalSpacer_4;
    QSpacerItem *horizontalSpacer_2;
    QSpacerItem *horizontalSpacer;
    QCheckBox *bandpassCheck;
    QCheckBox *speed_mode;
    QPushButton *adjustment_mode;
    QCheckBox *wave_debug_mode;
    QCheckBox *showAmplitudeCheck;
    QCheckBox *showSignalParametersCheck;
    QCheckBox *englishWaveformCheck;
    QCheckBox *cleanWaveformCheck;
    QWidget *tab_4;
    QWidget *sys_config;
    QHBoxLayout *horizontalLayout_3;
    QTextBrowser *sys_status_texts_2;
    QWidget *wifi;
    QGridLayout *gridLayout;
    QTextBrowser *sys_status_texts_3;
    QPushButton *pushButton_3;
    QPushButton *ip_combo_2;
    QTextEdit *textEdit_3;
    QPushButton *send_cmd_btn;
    QPushButton *send_all_btn;
    QPushButton *change_ssid;
    QPushButton *data_imcoming;
    QPushButton *set_gain;
    QPushButton *set_sleep;
    QPushButton *set_SampleRate;
    QPushButton *save_data_btn;
    QPushButton *uuid_request;
    QPushButton *send_ota;
    QPushButton *set_uuid;
    QPushButton *ota_flash;
    QPushButton *pushButton_6;
    QPushButton *set_csv;
    QWidget *tab;
    QHBoxLayout *horizontalLayout_4;
    QTextBrowser *sys_status_texts_4;
    QVBoxLayout *verticalLayout_4;
    QFormLayout *formLayout;
    QPushButton *select_system_file;
    QPushButton *time_select;
    QPushButton *system_flie_drawing;
    QWidget *tab_6;
    QHBoxLayout *horizontalLayout_9;
    QHBoxLayout *horizontalLayout_7;
    QTextBrowser *sys_status_texts_7;
    QWidget *tab_5;
    QGridLayout *gridLayout_3;
    QTextBrowser *sys_status_texts_6;
    QGridLayout *gridLayout_4;
    QPushButton *send_uwb;
    QPushButton *choose_uuid;
    QPushButton *hammer_mode;
    QPushButton *Calibration_mode;
    QPushButton *scan_mode;
    QPushButton *pushButton_2;
    QGridLayout *gridLayout_6;
    QWidget *tab_2;
    QPushButton *choose_xy;
    QPushButton *draw_xy;
    QPushButton *reset_xy;

    void setupUi(QMainWindow *MainWindow)
    {
        if (MainWindow->objectName().isEmpty())
            MainWindow->setObjectName("MainWindow");
        MainWindow->resize(713, 696);
        QSizePolicy sizePolicy(QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Expanding);
        sizePolicy.setHorizontalStretch(0);
        sizePolicy.setVerticalStretch(0);
        sizePolicy.setHeightForWidth(MainWindow->sizePolicy().hasHeightForWidth());
        MainWindow->setSizePolicy(sizePolicy);
        centralwidget = new QWidget(MainWindow);
        centralwidget->setObjectName("centralwidget");
        sizePolicy.setHeightForWidth(centralwidget->sizePolicy().hasHeightForWidth());
        centralwidget->setSizePolicy(sizePolicy);
        gridLayout_2 = new QGridLayout(centralwidget);
        gridLayout_2->setSpacing(12);
        gridLayout_2->setObjectName("gridLayout_2");
        gridLayout_2->setContentsMargins(14, 14, 14, 14);
        tabWidget = new QTabWidget(centralwidget);
        tabWidget->setObjectName("tabWidget");
        sizePolicy.setHeightForWidth(tabWidget->sizePolicy().hasHeightForWidth());
        tabWidget->setSizePolicy(sizePolicy);
        tab_system_status = new QWidget();
        tab_system_status->setObjectName("tab_system_status");
        sizePolicy.setHeightForWidth(tab_system_status->sizePolicy().hasHeightForWidth());
        tab_system_status->setSizePolicy(sizePolicy);
        verticalLayout_2 = new QVBoxLayout(tab_system_status);
        verticalLayout_2->setSpacing(12);
        verticalLayout_2->setObjectName("verticalLayout_2");
        verticalLayout_2->setContentsMargins(14, 14, 14, 14);
        horizontalLayout = new QHBoxLayout();
        horizontalLayout->setSpacing(14);
        horizontalLayout->setObjectName("horizontalLayout");
        sys_status_texts = new QTextBrowser(tab_system_status);
        sys_status_texts->setObjectName("sys_status_texts");

        horizontalLayout->addWidget(sys_status_texts);

        verticalLayout = new QVBoxLayout();
        verticalLayout->setSpacing(10);
        verticalLayout->setObjectName("verticalLayout");
        listen_status_badge = new QLabel(tab_system_status);
        listen_status_badge->setObjectName("listen_status_badge");
        listen_status_badge->setAlignment(Qt::AlignmentFlag::AlignCenter);

        verticalLayout->addWidget(listen_status_badge);

        sync_devs = new QPushButton(tab_system_status);
        sync_devs->setObjectName("sync_devs");

        verticalLayout->addWidget(sync_devs);

        udp_brod = new QPushButton(tab_system_status);
        udp_brod->setObjectName("udp_brod");

        verticalLayout->addWidget(udp_brod);

        server_status_btn = new QPushButton(tab_system_status);
        server_status_btn->setObjectName("server_status_btn");

        verticalLayout->addWidget(server_status_btn);

        label_2 = new QLabel(tab_system_status);
        label_2->setObjectName("label_2");

        verticalLayout->addWidget(label_2);

        lcdNumber_2 = new QLCDNumber(tab_system_status);
        lcdNumber_2->setObjectName("lcdNumber_2");

        verticalLayout->addWidget(lcdNumber_2);

        checkBox = new QCheckBox(tab_system_status);
        checkBox->setObjectName("checkBox");
        QSizePolicy sizePolicy1(QSizePolicy::Policy::Fixed, QSizePolicy::Policy::Fixed);
        sizePolicy1.setHorizontalStretch(0);
        sizePolicy1.setVerticalStretch(0);
        sizePolicy1.setHeightForWidth(checkBox->sizePolicy().hasHeightForWidth());
        checkBox->setSizePolicy(sizePolicy1);

        verticalLayout->addWidget(checkBox);

        checkBox_2 = new QCheckBox(tab_system_status);
        checkBox_2->setObjectName("checkBox_2");

        verticalLayout->addWidget(checkBox_2);

        low_power_mode = new QCheckBox(tab_system_status);
        low_power_mode->setObjectName("low_power_mode");

        verticalLayout->addWidget(low_power_mode);

        label = new QLabel(tab_system_status);
        label->setObjectName("label");

        verticalLayout->addWidget(label);

        lcdNumber = new QLCDNumber(tab_system_status);
        lcdNumber->setObjectName("lcdNumber");

        verticalLayout->addWidget(lcdNumber);

        refresh_status = new QPushButton(tab_system_status);
        refresh_status->setObjectName("refresh_status");

        verticalLayout->addWidget(refresh_status);


        horizontalLayout->addLayout(verticalLayout);

        horizontalLayout->setStretch(0, 7);
        horizontalLayout->setStretch(1, 2);

        verticalLayout_2->addLayout(horizontalLayout);

        tabWidget->addTab(tab_system_status, QString());
        tab_3 = new QWidget();
        tab_3->setObjectName("tab_3");
        verticalLayout_multi_channel_wave = new QVBoxLayout(tab_3);
        verticalLayout_multi_channel_wave->setSpacing(10);
        verticalLayout_multi_channel_wave->setObjectName("verticalLayout_multi_channel_wave");
        verticalLayout_multi_channel_wave->setContentsMargins(14, 14, 14, 14);
        multi_channel_wave = new QCustomPlot(tab_3);
        multi_channel_wave->setObjectName("multi_channel_wave");
        horizontalLayoutWidget = new QWidget(multi_channel_wave);
        horizontalLayoutWidget->setObjectName("horizontalLayoutWidget");
        horizontalLayoutWidget->setGeometry(QRect(0, 0, 827, 41));
        horizontalLayout_5 = new QHBoxLayout(horizontalLayoutWidget);
        horizontalLayout_5->setSpacing(10);
        horizontalLayout_5->setObjectName("horizontalLayout_5");
        horizontalLayout_5->setContentsMargins(12, 8, 12, 8);
        pauseBtn = new QPushButton(horizontalLayoutWidget);
        pauseBtn->setObjectName("pauseBtn");
        sizePolicy1.setHeightForWidth(pauseBtn->sizePolicy().hasHeightForWidth());
        pauseBtn->setSizePolicy(sizePolicy1);

        horizontalLayout_5->addWidget(pauseBtn);

        refreshBtn = new QPushButton(horizontalLayoutWidget);
        refreshBtn->setObjectName("refreshBtn");
        sizePolicy1.setHeightForWidth(refreshBtn->sizePolicy().hasHeightForWidth());
        refreshBtn->setSizePolicy(sizePolicy1);
        refreshBtn->setMinimumSize(QSize(0, 0));

        horizontalLayout_5->addWidget(refreshBtn);

        normalizeCheck = new QCheckBox(horizontalLayoutWidget);
        normalizeCheck->setObjectName("normalizeCheck");

        horizontalLayout_5->addWidget(normalizeCheck);

        avgCheck = new QCheckBox(horizontalLayoutWidget);
        avgCheck->setObjectName("avgCheck");

        horizontalLayout_5->addWidget(avgCheck);

        bit24Check = new QCheckBox(horizontalLayoutWidget);
        bit24Check->setObjectName("bit24Check");

        horizontalLayout_5->addWidget(bit24Check);

        filterCheck = new QCheckBox(horizontalLayoutWidget);
        filterCheck->setObjectName("filterCheck");

        horizontalLayout_5->addWidget(filterCheck);

        lowcutEdit = new QLineEdit(horizontalLayoutWidget);
        lowcutEdit->setObjectName("lowcutEdit");

        horizontalLayout_5->addWidget(lowcutEdit);

        highpassCheck = new QCheckBox(horizontalLayoutWidget);
        highpassCheck->setObjectName("highpassCheck");

        horizontalLayout_5->addWidget(highpassCheck);

        highcutEdit = new QLineEdit(horizontalLayoutWidget);
        highcutEdit->setObjectName("highcutEdit");

        horizontalLayout_5->addWidget(highcutEdit);

        orderEdit = new QLineEdit(horizontalLayoutWidget);
        orderEdit->setObjectName("orderEdit");

        horizontalLayout_5->addWidget(orderEdit);

        horizontalLayoutWidget_2 = new QWidget(multi_channel_wave);
        horizontalLayoutWidget_2->setObjectName("horizontalLayoutWidget_2");
        horizontalLayoutWidget_2->setGeometry(QRect(0, 40, 641, 41));
        horizontalLayout_6 = new QHBoxLayout(horizontalLayoutWidget_2);
        horizontalLayout_6->setSpacing(10);
        horizontalLayout_6->setObjectName("horizontalLayout_6");
        horizontalLayout_6->setContentsMargins(12, 4, 12, 8);
        wienerCheck = new QCheckBox(horizontalLayoutWidget_2);
        wienerCheck->setObjectName("wienerCheck");
        sizePolicy1.setHeightForWidth(wienerCheck->sizePolicy().hasHeightForWidth());
        wienerCheck->setSizePolicy(sizePolicy1);

        horizontalLayout_6->addWidget(wienerCheck);

        wienerStrengthEdit = new QLineEdit(horizontalLayoutWidget_2);
        wienerStrengthEdit->setObjectName("wienerStrengthEdit");
        QSizePolicy sizePolicy2(QSizePolicy::Policy::Preferred, QSizePolicy::Policy::Fixed);
        sizePolicy2.setHorizontalStretch(0);
        sizePolicy2.setVerticalStretch(0);
        sizePolicy2.setHeightForWidth(wienerStrengthEdit->sizePolicy().hasHeightForWidth());
        wienerStrengthEdit->setSizePolicy(sizePolicy2);
        wienerStrengthEdit->setMinimumSize(QSize(1, 0));

        horizontalLayout_6->addWidget(wienerStrengthEdit);

        wienerWindowEdit = new QLineEdit(horizontalLayoutWidget_2);
        wienerWindowEdit->setObjectName("wienerWindowEdit");
        sizePolicy2.setHeightForWidth(wienerWindowEdit->sizePolicy().hasHeightForWidth());
        wienerWindowEdit->setSizePolicy(sizePolicy2);

        horizontalLayout_6->addWidget(wienerWindowEdit);

        horizontalSpacer_9 = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer_9);

        horizontalSpacer_10 = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer_10);

        horizontalSpacer_8 = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer_8);

        horizontalSpacer_7 = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer_7);

        num_avg = new QCheckBox(horizontalLayoutWidget_2);
        num_avg->setObjectName("num_avg");

        horizontalLayout_6->addWidget(num_avg);

        horizontalSpacer_6 = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer_6);

        horizontalSpacer_5 = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer_5);

        horizontalSpacer_3 = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer_3);

        horizontalSpacer_4 = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer_4);

        horizontalSpacer_2 = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer_2);

        horizontalSpacer = new QSpacerItem(40, 20, QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Minimum);

        horizontalLayout_6->addItem(horizontalSpacer);

        bandpassCheck = new QCheckBox(horizontalLayoutWidget_2);
        bandpassCheck->setObjectName("bandpassCheck");
        sizePolicy1.setHeightForWidth(bandpassCheck->sizePolicy().hasHeightForWidth());
        bandpassCheck->setSizePolicy(sizePolicy1);

        horizontalLayout_6->addWidget(bandpassCheck);

        speed_mode = new QCheckBox(horizontalLayoutWidget_2);
        speed_mode->setObjectName("speed_mode");
        sizePolicy1.setHeightForWidth(speed_mode->sizePolicy().hasHeightForWidth());
        speed_mode->setSizePolicy(sizePolicy1);

        horizontalLayout_6->addWidget(speed_mode);

        adjustment_mode = new QPushButton(horizontalLayoutWidget_2);
        adjustment_mode->setObjectName("adjustment_mode");
        sizePolicy1.setHeightForWidth(adjustment_mode->sizePolicy().hasHeightForWidth());
        adjustment_mode->setSizePolicy(sizePolicy1);

        horizontalLayout_6->addWidget(adjustment_mode);
        wave_debug_mode = new QCheckBox(horizontalLayoutWidget_2);
        wave_debug_mode->setObjectName("wave_debug_mode");
        horizontalLayout_6->addWidget(wave_debug_mode);

        horizontalLayoutWidget_3 = new QWidget(multi_channel_wave);
        horizontalLayoutWidget_3->setObjectName("horizontalLayoutWidget_3");
        horizontalLayoutWidget_3->setGeometry(QRect(640, 40, 520, 41));
        amplitudeLayout = new QHBoxLayout(horizontalLayoutWidget_3);
        amplitudeLayout->setContentsMargins(12, 4, 12, 8);
        showAmplitudeCheck = new QCheckBox(horizontalLayoutWidget_3);
        showAmplitudeCheck->setObjectName("showAmplitudeCheck");
        showAmplitudeCheck->setChecked(true);
        amplitudeLayout->addWidget(showAmplitudeCheck);
        showSignalParametersCheck = new QCheckBox(horizontalLayoutWidget_3);
        showSignalParametersCheck->setObjectName("showSignalParametersCheck");
        showSignalParametersCheck->setChecked(true);
        amplitudeLayout->addWidget(showSignalParametersCheck);
        englishWaveformCheck = new QCheckBox(horizontalLayoutWidget_3);
        englishWaveformCheck->setObjectName("englishWaveformCheck");
        englishWaveformCheck->setChecked(false);
        amplitudeLayout->addWidget(englishWaveformCheck);
        cleanWaveformCheck = new QCheckBox(horizontalLayoutWidget_3);
        cleanWaveformCheck->setObjectName("cleanWaveformCheck");
        cleanWaveformCheck->setChecked(false);
        amplitudeLayout->addWidget(cleanWaveformCheck);


        verticalLayout_multi_channel_wave->addWidget(multi_channel_wave);

        tabWidget->addTab(tab_3, QString());
        tab_4 = new QWidget();
        tab_4->setObjectName("tab_4");
        tabWidget->addTab(tab_4, QString());
        sys_config = new QWidget();
        sys_config->setObjectName("sys_config");
        sizePolicy.setHeightForWidth(sys_config->sizePolicy().hasHeightForWidth());
        sys_config->setSizePolicy(sizePolicy);
        horizontalLayout_3 = new QHBoxLayout(sys_config);
        horizontalLayout_3->setSpacing(12);
        horizontalLayout_3->setObjectName("horizontalLayout_3");
        horizontalLayout_3->setContentsMargins(14, 14, 14, 14);
        sys_status_texts_2 = new QTextBrowser(sys_config);
        sys_status_texts_2->setObjectName("sys_status_texts_2");

        horizontalLayout_3->addWidget(sys_status_texts_2);

        tabWidget->addTab(sys_config, QString());
        wifi = new QWidget();
        wifi->setObjectName("wifi");
        gridLayout = new QGridLayout(wifi);
        gridLayout->setObjectName("gridLayout");
        gridLayout->setHorizontalSpacing(12);
        gridLayout->setVerticalSpacing(10);
        gridLayout->setContentsMargins(14, 14, 14, 14);
        sys_status_texts_3 = new QTextBrowser(wifi);
        sys_status_texts_3->setObjectName("sys_status_texts_3");

        gridLayout->addWidget(sys_status_texts_3, 0, 0, 9, 1);

        pushButton_3 = new QPushButton(wifi);
        pushButton_3->setObjectName("pushButton_3");

        gridLayout->addWidget(pushButton_3, 0, 1, 1, 1);

        ip_combo_2 = new QPushButton(wifi);
        ip_combo_2->setObjectName("ip_combo_2");
        sizePolicy1.setHeightForWidth(ip_combo_2->sizePolicy().hasHeightForWidth());
        ip_combo_2->setSizePolicy(sizePolicy1);

        gridLayout->addWidget(ip_combo_2, 0, 2, 1, 1);

        textEdit_3 = new QTextEdit(wifi);
        textEdit_3->setObjectName("textEdit_3");
        QSizePolicy sizePolicy3(QSizePolicy::Policy::Expanding, QSizePolicy::Policy::Fixed);
        sizePolicy3.setHorizontalStretch(0);
        sizePolicy3.setVerticalStretch(0);
        sizePolicy3.setHeightForWidth(textEdit_3->sizePolicy().hasHeightForWidth());
        textEdit_3->setSizePolicy(sizePolicy3);
        textEdit_3->setMinimumSize(QSize(0, 56));
        textEdit_3->setMaximumSize(QSize(16777215, 72));

        gridLayout->addWidget(textEdit_3, 1, 1, 1, 2);

        send_cmd_btn = new QPushButton(wifi);
        send_cmd_btn->setObjectName("send_cmd_btn");
        sizePolicy1.setHeightForWidth(send_cmd_btn->sizePolicy().hasHeightForWidth());
        send_cmd_btn->setSizePolicy(sizePolicy1);

        gridLayout->addWidget(send_cmd_btn, 2, 1, 1, 1);

        send_all_btn = new QPushButton(wifi);
        send_all_btn->setObjectName("send_all_btn");
        QSizePolicy sizePolicy4(QSizePolicy::Policy::Minimum, QSizePolicy::Policy::Fixed);
        sizePolicy4.setHorizontalStretch(0);
        sizePolicy4.setVerticalStretch(0);
        sizePolicy4.setHeightForWidth(send_all_btn->sizePolicy().hasHeightForWidth());
        send_all_btn->setSizePolicy(sizePolicy4);

        gridLayout->addWidget(send_all_btn, 2, 2, 1, 1);

        change_ssid = new QPushButton(wifi);
        change_ssid->setObjectName("change_ssid");

        gridLayout->addWidget(change_ssid, 3, 1, 1, 1);

        data_imcoming = new QPushButton(wifi);
        data_imcoming->setObjectName("data_imcoming");

        gridLayout->addWidget(data_imcoming, 3, 2, 1, 1);

        set_gain = new QPushButton(wifi);
        set_gain->setObjectName("set_gain");

        gridLayout->addWidget(set_gain, 4, 1, 1, 1);

        set_sleep = new QPushButton(wifi);
        set_sleep->setObjectName("set_sleep");

        gridLayout->addWidget(set_sleep, 4, 2, 1, 1);

        set_SampleRate = new QPushButton(wifi);
        set_SampleRate->setObjectName("set_SampleRate");

        gridLayout->addWidget(set_SampleRate, 5, 1, 1, 1);

        save_data_btn = new QPushButton(wifi);
        save_data_btn->setObjectName("save_data_btn");
        sizePolicy4.setHeightForWidth(save_data_btn->sizePolicy().hasHeightForWidth());
        save_data_btn->setSizePolicy(sizePolicy4);

        gridLayout->addWidget(save_data_btn, 5, 2, 1, 1);

        uuid_request = new QPushButton(wifi);
        uuid_request->setObjectName("uuid_request");

        gridLayout->addWidget(uuid_request, 6, 1, 1, 1);

        send_ota = new QPushButton(wifi);
        send_ota->setObjectName("send_ota");

        gridLayout->addWidget(send_ota, 6, 2, 1, 1);

        set_uuid = new QPushButton(wifi);
        set_uuid->setObjectName("set_uuid");

        gridLayout->addWidget(set_uuid, 7, 1, 1, 1);

        ota_flash = new QPushButton(wifi);
        ota_flash->setObjectName("ota_flash");

        gridLayout->addWidget(ota_flash, 7, 2, 1, 1);

        pushButton_6 = new QPushButton(wifi);
        pushButton_6->setObjectName("pushButton_6");

        gridLayout->addWidget(pushButton_6, 8, 1, 1, 1);

        set_csv = new QPushButton(wifi);
        set_csv->setObjectName("set_csv");

        gridLayout->addWidget(set_csv, 8, 2, 1, 1);

        gridLayout->setRowStretch(8, 1);
        gridLayout->setColumnStretch(0, 10);
        gridLayout->setColumnStretch(1, 2);
        gridLayout->setColumnStretch(2, 2);
        tabWidget->addTab(wifi, QString());
        tab = new QWidget();
        tab->setObjectName("tab");
        horizontalLayout_4 = new QHBoxLayout(tab);
        horizontalLayout_4->setSpacing(12);
        horizontalLayout_4->setObjectName("horizontalLayout_4");
        horizontalLayout_4->setContentsMargins(14, 14, 14, 14);
        sys_status_texts_4 = new QTextBrowser(tab);
        sys_status_texts_4->setObjectName("sys_status_texts_4");

        horizontalLayout_4->addWidget(sys_status_texts_4);

        verticalLayout_4 = new QVBoxLayout();
        verticalLayout_4->setObjectName("verticalLayout_4");
        formLayout = new QFormLayout();
        formLayout->setObjectName("formLayout");
        select_system_file = new QPushButton(tab);
        select_system_file->setObjectName("select_system_file");
        sizePolicy.setHeightForWidth(select_system_file->sizePolicy().hasHeightForWidth());
        select_system_file->setSizePolicy(sizePolicy);

        formLayout->setWidget(0, QFormLayout::ItemRole::LabelRole, select_system_file);

        time_select = new QPushButton(tab);
        time_select->setObjectName("time_select");
        sizePolicy.setHeightForWidth(time_select->sizePolicy().hasHeightForWidth());
        time_select->setSizePolicy(sizePolicy);

        formLayout->setWidget(2, QFormLayout::ItemRole::LabelRole, time_select);

        system_flie_drawing = new QPushButton(tab);
        system_flie_drawing->setObjectName("system_flie_drawing");
        sizePolicy.setHeightForWidth(system_flie_drawing->sizePolicy().hasHeightForWidth());
        system_flie_drawing->setSizePolicy(sizePolicy);

        formLayout->setWidget(1, QFormLayout::ItemRole::LabelRole, system_flie_drawing);



        verticalLayout_4->addLayout(formLayout);


        horizontalLayout_4->addLayout(verticalLayout_4);

        horizontalLayout_4->setStretch(0, 8);
        tabWidget->addTab(tab, QString());
        tab_6 = new QWidget();
        tab_6->setObjectName("tab_6");
        horizontalLayout_9 = new QHBoxLayout(tab_6);
        horizontalLayout_9->setSpacing(12);
        horizontalLayout_9->setObjectName("horizontalLayout_9");
        horizontalLayout_9->setContentsMargins(14, 14, 14, 14);
        horizontalLayout_7 = new QHBoxLayout();
        horizontalLayout_7->setSpacing(12);
        horizontalLayout_7->setObjectName("horizontalLayout_7");
        sys_status_texts_7 = new QTextBrowser(tab_6);
        sys_status_texts_7->setObjectName("sys_status_texts_7");

        horizontalLayout_7->addWidget(sys_status_texts_7);


        horizontalLayout_9->addLayout(horizontalLayout_7);

        tabWidget->addTab(tab_6, QString());
        tab_5 = new QWidget();
        tab_5->setObjectName("tab_5");
        gridLayout_3 = new QGridLayout(tab_5);
        gridLayout_3->setObjectName("gridLayout_3");
        sys_status_texts_6 = new QTextBrowser(tab_5);
        sys_status_texts_6->setObjectName("sys_status_texts_6");

        gridLayout_3->addWidget(sys_status_texts_6, 5, 0, 1, 1);

        gridLayout_4 = new QGridLayout();
        gridLayout_4->setObjectName("gridLayout_4");
        send_uwb = new QPushButton(tab_5);
        send_uwb->setObjectName("send_uwb");

        gridLayout_4->addWidget(send_uwb, 1, 0, 1, 1);

        choose_uuid = new QPushButton(tab_5);
        choose_uuid->setObjectName("choose_uuid");

        gridLayout_4->addWidget(choose_uuid, 0, 0, 1, 1);

        hammer_mode = new QPushButton(tab_5);
        hammer_mode->setObjectName("hammer_mode");

        gridLayout_4->addWidget(hammer_mode, 1, 1, 1, 1);

        Calibration_mode = new QPushButton(tab_5);
        Calibration_mode->setObjectName("Calibration_mode");

        gridLayout_4->addWidget(Calibration_mode, 0, 1, 1, 1);

        scan_mode = new QPushButton(tab_5);
        scan_mode->setObjectName("scan_mode");

        gridLayout_4->addWidget(scan_mode, 2, 0, 1, 1);

        pushButton_2 = new QPushButton(tab_5);
        pushButton_2->setObjectName("pushButton_2");

        gridLayout_4->addWidget(pushButton_2, 2, 1, 1, 1);


        gridLayout_3->addLayout(gridLayout_4, 0, 0, 1, 1);

        gridLayout_6 = new QGridLayout();
        gridLayout_6->setObjectName("gridLayout_6");

        gridLayout_3->addLayout(gridLayout_6, 4, 0, 1, 1);

        tabWidget->addTab(tab_5, QString());
        tab_2 = new QWidget();
        tab_2->setObjectName("tab_2");
        choose_xy = new QPushButton(tab_2);
        choose_xy->setObjectName("choose_xy");
        choose_xy->setGeometry(QRect(10, 10, 81, 21));
        draw_xy = new QPushButton(tab_2);
        draw_xy->setObjectName("draw_xy");
        draw_xy->setGeometry(QRect(110, 10, 68, 21));
        reset_xy = new QPushButton(tab_2);
        reset_xy->setObjectName("reset_xy");
        reset_xy->setGeometry(QRect(190, 10, 68, 21));
        tabWidget->addTab(tab_2, QString());

        gridLayout_2->addWidget(tabWidget, 0, 0, 1, 1);

        MainWindow->setCentralWidget(centralwidget);

        retranslateUi(MainWindow);

        tabWidget->setCurrentIndex(0);


        QMetaObject::connectSlotsByName(MainWindow);
    } // setupUi

    void retranslateUi(QMainWindow *MainWindow)
    {
        MainWindow->setWindowTitle(QCoreApplication::translate("MainWindow", "\345\210\206\345\270\203\345\274\217\351\234\207\345\212\250\345\213\230\346\216\242\344\274\240\346\204\237\347\263\273\347\273\237", nullptr));
        listen_status_badge->setText(QCoreApplication::translate("MainWindow", "\346\234\252\347\233\221\345\220\254\346\210\226\346\226\255\345\274\200\350\277\236\346\216\245", nullptr));
        sync_devs->setText(QCoreApplication::translate("MainWindow", "\347\233\221\345\220\254\350\256\276\345\244\207", nullptr));
        udp_brod->setText(QCoreApplication::translate("MainWindow", "UDP\345\271\277\346\222\255", nullptr));
        server_status_btn->setText(QCoreApplication::translate("MainWindow", "\346\234\215\345\212\241\345\231\250\347\256\241\347\220\206", nullptr));
        label_2->setText(QCoreApplication::translate("MainWindow", "\350\256\276\345\244\207\346\225\260\351\207\217", nullptr));
        checkBox->setText(QCoreApplication::translate("MainWindow", "\345\256\236\346\227\266\346\263\242\345\275\242", nullptr));
        checkBox_2->setText(QCoreApplication::translate("MainWindow", "\345\256\236\346\227\266\350\256\260\345\275\225", nullptr));
        low_power_mode->setText(QCoreApplication::translate("MainWindow", "\344\275\216\345\212\237\350\200\227\346\250\241\345\274\217", nullptr));
        label->setText(QCoreApplication::translate("MainWindow", "\345\220\214\346\255\245\345\256\214\346\210\220", nullptr));
        refresh_status->setText(QCoreApplication::translate("MainWindow", "\345\210\267\346\226\260", nullptr));
        tabWidget->setTabText(tabWidget->indexOf(tab_system_status), QCoreApplication::translate("MainWindow", "\350\256\276\345\244\207\347\212\266\346\200\201", nullptr));
        pauseBtn->setText(QCoreApplication::translate("MainWindow", "\346\232\202\345\201\234", nullptr));
        refreshBtn->setText(QCoreApplication::translate("MainWindow", "\345\210\267\346\226\260", nullptr));
        normalizeCheck->setText(QCoreApplication::translate("MainWindow", "\345\275\222\344\270\200\345\214\226", nullptr));
        avgCheck->setText(QCoreApplication::translate("MainWindow", "\351\207\207\346\240\267\345\271\263\345\235\207", nullptr));
        bit24Check->setText(QCoreApplication::translate("MainWindow", "24\344\275\215\346\225\260\346\215\256", nullptr));
        filterCheck->setText(QCoreApplication::translate("MainWindow", "\344\275\216\351\200\232\346\273\244\346\263\242", nullptr));
        highpassCheck->setText(QCoreApplication::translate("MainWindow", "\351\253\230\351\200\232\346\273\244\346\263\242", nullptr));
        wienerCheck->setText(QCoreApplication::translate("MainWindow", "\347\273\264\347\272\263\346\273\244\346\263\242", nullptr));
        num_avg->setText(QCoreApplication::translate("MainWindow", "\346\225\260\345\255\227\345\271\263\345\235\207", nullptr));
        bandpassCheck->setText(QCoreApplication::translate("MainWindow", "\345\270\246\351\200\232\346\273\244\346\263\242", nullptr));
        speed_mode->setText(QCoreApplication::translate("MainWindow", "\351\200\237\345\272\246\346\250\241\345\274\217", nullptr));
        adjustment_mode->setText(QCoreApplication::translate("MainWindow", "\350\277\233\345\205\245\350\260\203\350\212\202\346\250\241\345\274\217 ", nullptr));
        wave_debug_mode->setText(QCoreApplication::translate("MainWindow", "测试日志(Debug)", nullptr));
        wave_debug_mode->setToolTip(QCoreApplication::translate("MainWindow", "勾选后记录自动增益和波形收包诊断日志到 logs/ui/wave-debug.log", nullptr));
        showAmplitudeCheck->setText(QString::fromUtf8("显示信号幅度"));
        tabWidget->setTabText(tabWidget->indexOf(tab_3), QCoreApplication::translate("MainWindow", "\345\244\232\351\200\232\351\201\223\346\263\242\345\275\242", nullptr));
        tabWidget->setTabText(tabWidget->indexOf(tab_4), QCoreApplication::translate("MainWindow", "Agent\346\250\241\345\236\213", nullptr));
        tabWidget->setTabText(tabWidget->indexOf(sys_config), QCoreApplication::translate("MainWindow", "\350\256\276\345\244\207\350\256\276\347\275\256", nullptr));
        pushButton_3->setText(QCoreApplication::translate("MainWindow", "\350\257\267\351\200\211\346\213\251\346\214\207\344\273\244", nullptr));
        ip_combo_2->setText(QCoreApplication::translate("MainWindow", "\350\257\267\351\200\211\346\213\251\350\256\276\345\244\207", nullptr));
        send_cmd_btn->setText(QCoreApplication::translate("MainWindow", "\345\217\221\351\200\201\346\214\207\344\273\244", nullptr));
        send_all_btn->setText(QCoreApplication::translate("MainWindow", "\347\276\244\345\217\221", nullptr));
        change_ssid->setText(QCoreApplication::translate("MainWindow", "\344\277\256\346\224\271SSID", nullptr));
        data_imcoming->setText(QCoreApplication::translate("MainWindow", "\345\217\226\346\266\210\346\225\260\346\215\256\345\205\245\351\230\237", nullptr));
        set_gain->setText(QCoreApplication::translate("MainWindow", "\344\277\256\346\224\271\345\242\236\347\233\212", nullptr));
        set_sleep->setText(QCoreApplication::translate("MainWindow", "\350\256\276\347\275\256\347\235\241\347\234\240\346\227\266\351\227\264", nullptr));
        set_SampleRate->setText(QCoreApplication::translate("MainWindow", "\350\256\276\347\275\256\351\207\207\346\240\267\347\216\207", nullptr));
        save_data_btn->setText(QCoreApplication::translate("MainWindow", "\344\277\235\345\255\230\346\225\260\346\215\256", nullptr));
        uuid_request->setText(QCoreApplication::translate("MainWindow", "\350\257\267\346\261\202UUID", nullptr));
        send_ota->setText(QCoreApplication::translate("MainWindow", "\345\217\221\351\200\201OTA\345\233\272\344\273\266", nullptr));
        set_uuid->setText(QCoreApplication::translate("MainWindow", "\350\256\276\347\275\256UUID", nullptr));
        ota_flash->setText(QCoreApplication::translate("MainWindow", "OTA\345\233\272\344\273\266\347\203\247\345\275\225", nullptr));
        pushButton_6->setText(QCoreApplication::translate("MainWindow", "NTP\346\227\266\351\227\264\345\220\214\346\255\245", nullptr));
        set_csv->setText(QCoreApplication::translate("MainWindow", "\347\224\237\346\210\220\345\235\220\346\240\207\346\226\207\344\273\266", nullptr));
        tabWidget->setTabText(tabWidget->indexOf(wifi), QCoreApplication::translate("MainWindow", "Wifi\347\256\241\347\220\206", nullptr));
        select_system_file->setText(QCoreApplication::translate("MainWindow", "\351\200\211\346\213\251\n"
"\347\263\273\347\273\237\346\226\207\344\273\266", nullptr));
        time_select->setText(QCoreApplication::translate("MainWindow", "\346\227\266\351\227\264\345\272\217\345\210\227\n"
"\346\243\200\347\264\242", nullptr));
        system_flie_drawing->setText(QCoreApplication::translate("MainWindow", "\347\263\273\347\273\237\346\226\207\344\273\266\n"
"\347\224\273\345\233\276", nullptr));
        tabWidget->setTabText(tabWidget->indexOf(tab), QCoreApplication::translate("MainWindow", "\350\257\273\345\217\226\346\226\207\344\273\266", nullptr));
        tabWidget->setTabText(tabWidget->indexOf(tab_6), QCoreApplication::translate("MainWindow", "\346\212\245\350\255\246\344\277\241\346\201\257", nullptr));
        send_uwb->setText(QCoreApplication::translate("MainWindow", "\345\217\221\351\200\201UWB\346\265\213\350\267\235\346\214\207\344\273\244", nullptr));
        choose_uuid->setText(QCoreApplication::translate("MainWindow", "\346\240\207\345\256\232\345\237\272\347\253\231", nullptr));
        hammer_mode->setText(QCoreApplication::translate("MainWindow", "\350\277\233\345\205\245\351\224\244\345\207\273\346\250\241\345\274\217", nullptr));
        Calibration_mode->setText(QCoreApplication::translate("MainWindow", "\350\277\233\345\205\245\346\240\207\345\256\232\346\250\241\345\274\217", nullptr));
        scan_mode->setText(QCoreApplication::translate("MainWindow", "\346\211\253\346\217\217\346\250\241\345\274\217", nullptr));
        pushButton_2->setText(QCoreApplication::translate("MainWindow", "PushButton", nullptr));
        tabWidget->setTabText(tabWidget->indexOf(tab_5), QCoreApplication::translate("MainWindow", "UWB\346\265\213\350\267\235", nullptr));
        choose_xy->setText(QCoreApplication::translate("MainWindow", "\351\200\211\346\213\251\345\235\220\346\240\207\346\226\207\344\273\266", nullptr));
        draw_xy->setText(QCoreApplication::translate("MainWindow", "\347\224\273\345\235\220\346\240\207\345\233\276", nullptr));
        reset_xy->setText(QCoreApplication::translate("MainWindow", "\350\247\206\350\247\222\345\244\215\345\216\237", nullptr));
        tabWidget->setTabText(tabWidget->indexOf(tab_2), QCoreApplication::translate("MainWindow", "\345\256\232\344\275\215\344\277\241\346\201\257\345\261\225\347\244\272\351\241\265", nullptr));
    } // retranslateUi

};

namespace Ui {
    class MainWindow: public Ui_MainWindow {};
} // namespace Ui

QT_END_NAMESPACE

#endif // FORM_EDGE_H
