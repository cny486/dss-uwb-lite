#pragma once
#include <QWidget>
#include <QJsonObject>
#include <QQueue>
class UploadRecoveryClient;
class BarcodeScanWidget;
class QLabel;
class QPushButton;
class QTableWidget;
class QMessageBox;
class QLineEdit;
class UploadRecoveryPage : public QWidget {
    Q_OBJECT
public:
    explicit UploadRecoveryPage(QWidget *parent=nullptr, QString serverName={});
    void setActive(bool active);
    UploadRecoveryClient *client() const { return client_; }
private:
    UploadRecoveryClient *client_;
    BarcodeScanWidget *scan_;
    QLabel *context_,*status_,*summary_,*feedback_;
    QPushButton *begin_,*pause_,*review_;
    QLabel *reviewSummary_;
    QTableWidget *reviewTable_;
    QTableWidget *table_;
    QLineEdit *filter_;
    QQueue<QJsonObject> alerts_;
    bool alertOpen_=false;
    void redraw();
    void showResult(const QJsonObject &);
    void nextAlert();
    void exportCsv();
};
