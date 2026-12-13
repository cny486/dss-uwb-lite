#include "SessionArchive.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QMutex>
#include <QRegularExpression>
#include <QTextStream>

namespace {
SessionArchive* g_archive = nullptr;
QMutex g_archiveMutex;

QString now() { return QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")); }
QString safePart(QString value) {
    value.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]")), QStringLiteral("_"));
    return value.isEmpty() ? QStringLiteral("unknown") : value;
}
}

void SessionArchive::initialize(const QString& programName, const QString& binaryRoot) {
    if (g_archive) return;
    g_archive = new SessionArchive(programName, binaryRoot);
    if (QCoreApplication::instance()) QCoreApplication::instance()->installEventFilter(g_archive);
}

SessionArchive* SessionArchive::instance() { return g_archive; }

SessionArchive::SessionArchive(QString programName, QString binaryRoot)
    : programName_(safePart(std::move(programName))) {
    stamp_ = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz"));
    const QString root = QDir(binaryRoot).filePath(QStringLiteral("logs/%1/%2").arg(programName_, stamp_));
    QDir().mkpath(root);
    QDir().mkpath(QDir(root).filePath(QStringLiteral("数据")));
    sessionDir_ = QDir::cleanPath(root);
    summary(QStringLiteral("software"), programName_);
    summary(QStringLiteral("started_at"), now());
    summary(QStringLiteral("windows_user"), qEnvironmentVariable("USERNAME"));
    summary(QStringLiteral("computer_name"), qEnvironmentVariable("COMPUTERNAME"));
    summary(QStringLiteral("application_path"), QCoreApplication::applicationFilePath());
    operation(QStringLiteral("session archive created: %1").arg(sessionDir_));
}

QString SessionArchive::sessionDirectory() const { return sessionDir_; }
QString SessionArchive::timestamp() const { return stamp_; }
QString SessionArchive::dataDirectory(const QString& category) const {
    const QString path = category.isEmpty() ? QDir(sessionDir_).filePath(QStringLiteral("数据"))
                                             : QDir(sessionDir_).filePath(QStringLiteral("数据/%1").arg(safePart(category)));
    QDir().mkpath(path);
    return path;
}

QString SessionArchive::redact(const QString& source) const {
    QString text = source;
    const QRegularExpression secret(QStringLiteral("(?i)(api[_-]?key|token|password|secret|signature|authorization)(\\s*[:=]\\s*|\\s+Bearer\\s+)([^\\s,;\\\"}]+)"));
    text.replace(secret, QStringLiteral("\\1<REDACTED>"));
    return text;
}

void SessionArchive::writeLine(const QString& fileName, const QString& line) {
    if (sessionDir_.isEmpty()) return;
    QMutexLocker lock(&g_archiveMutex);
    QFile file(QDir(sessionDir_).filePath(fileName));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) return;
    QTextStream out(&file);
    out << line << '\n';
    out.flush();
}

void SessionArchive::operation(const QString& message) { writeLine(QStringLiteral("操作记录_") + stamp_ + QStringLiteral(".log"), now() + QStringLiteral(" [OPERATION] ") + redact(message)); }
void SessionArchive::error(const QString& message) { writeLine(QStringLiteral("异常记录_") + stamp_ + QStringLiteral(".log"), now() + QStringLiteral(" [ERROR] ") + redact(message)); }
void SessionArchive::summary(const QString& key, const QString& value) { writeLine(QStringLiteral("运行摘要_") + stamp_ + QStringLiteral(".txt"), key + QStringLiteral(": ") + redact(value)); }

void SessionArchive::raw(const QString& direction, const QString& channel, const QByteArray& payload) {
    const QString hex = QString::fromLatin1(payload.toHex(' '));
    const QString line = QStringLiteral("%1 [RAW] direction=%2 channel=%3 bytes=%4 hex=%5")
        .arg(now(), redact(direction), redact(channel)).arg(payload.size()).arg(hex);
    writeLine(QStringLiteral("原始通信_") + stamp_ + QStringLiteral(".log"), line);
}

void SessionArchive::finish(const QString& reason) {
    if (finished_) return;
    finished_ = true;
    summary(QStringLiteral("ended_at"), now());
    summary(QStringLiteral("exit_reason"), reason);
    operation(QStringLiteral("session finished: %1").arg(reason));
}

bool SessionArchive::eventFilter(QObject* watched, QEvent* event) {
    if (event && event->type() == QEvent::MouseButtonRelease) {
        operation(QStringLiteral("user mouse action class='%1' object='%2'")
                      .arg(QString::fromLatin1(watched ? watched->metaObject()->className() : "unknown"),
                           watched ? watched->objectName() : QString()));
    }
    return QObject::eventFilter(watched, event);
}
