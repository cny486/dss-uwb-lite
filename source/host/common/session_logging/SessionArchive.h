#pragma once

#include <QObject>
#include <QString>

class SessionArchive final : public QObject {
public:
    static void initialize(const QString& programName, const QString& binaryRoot);
    static SessionArchive* instance();

    QString sessionDirectory() const;
    QString dataDirectory(const QString& category = QString()) const;
    QString timestamp() const;

    void operation(const QString& message);
    void error(const QString& message);
    void raw(const QString& direction, const QString& channel, const QByteArray& payload);
    void summary(const QString& key, const QString& value);
    void finish(const QString& reason);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    SessionArchive(QString programName, QString binaryRoot);
    void writeLine(const QString& fileName, const QString& line);
    QString redact(const QString& text) const;

    QString programName_;
    QString sessionDir_;
    QString stamp_;
    bool finished_ = false;
};
