#pragma once
#include <QObject>
#include <QJsonObject>
#include <QJsonArray>
#include <QQueue>
#include <QTimer>
#include <functional>

class UploadRecoveryClient : public QObject {
    Q_OBJECT
public:
    explicit UploadRecoveryClient(QObject *parent=nullptr, QString serverName={});
    const QJsonObject &snapshot() const { return snapshot_; }
    bool available() const { return available_; }
    bool armed() const { return armed_; }
    void setActive(bool active);
    void refresh();
    void begin();
    void pause();
    void scan(const QString &raw);
    void review();
    bool reviewing() const { return reviewing_; }
    const QJsonObject &reviewResult() const { return reviewResult_; }
    const QString &reviewError() const { return reviewError_; }
    static QString storageRoot();
    static bool validateSnapshot(const QJsonObject &, QString *error);
    static QString classify(const QJsonObject &, const QString &suffix, const QString &full);
    static bool saveEvent(const QJsonObject &, QString *error);
    static QList<QJsonObject> records(const QJsonObject &context);
signals:
    void changed();
    void status(const QString &message);
    void result(const QJsonObject &event);
private:
    QString serverName_;
    QTimer poll_;
    QJsonObject snapshot_;
    QQueue<QJsonObject> queue_;
    bool available_=false, armed_=false, refreshing_=false, submitting_=false;
    quint64 refreshGeneration_=0;
    QString submittingId_;
    bool reviewing_=false;
    QJsonObject reviewResult_;
    QString reviewError_;
    void request(QJsonObject, std::function<void(QJsonObject,QString)>, int timeoutMs=2500);
    void reviewPage(const QJsonObject &, const QJsonObject &, int, QJsonArray);
    void finishReview(const QJsonObject &, const QJsonArray &, const QString &);
    void fetchPage(const QJsonObject &, int offset, QJsonObject accumulated, quint64 generation);
    void pump();
    void unavailable(const QString &reason);
};
