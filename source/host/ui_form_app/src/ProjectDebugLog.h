#pragma once
#include "SessionArchive.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QTimer>
#include <QUuid>
#include <functional>

// Keep the original files and copy only this workspace's portion of each log.
class ProjectDebugLog final : public QObject {
public:
  ProjectDebugLog(QObject* parent, std::function<void(const QString&)> notify)
      : QObject(parent), notify_(std::move(notify)) {
    timer_.setInterval(1000);
    connect(&timer_, &QTimer::timeout, this, [this] { sync(false); });
    QDir backend(QDir(QCoreApplication::applicationDirPath()).absoluteFilePath("../backend"));
    if (auto* archive = SessionArchive::instance()) roots_["ui"] = archive->sessionDirectory();
    roots_["backend"] = backend.absoluteFilePath(QDir::fromNativeSeparators(qEnvironmentVariable("BACKEND_LOG_DIR", "logs/backend")));
    roots_["uwb_range"] = backend.absoluteFilePath(QDir::fromNativeSeparators(qEnvironmentVariable("BACKEND_RANGE_LOG_DIR", "logs/uwb_range")));
  }

  void enterWorkspace(const QString& root, const QString& id) {
    stop();
    workspace_ = root;
    project_ = id;
    first_ = true;
    snapshotOffsets();
  }

  bool start() {
    if (!directory_.isEmpty()) return true;
    if (!first_) snapshotOffsets();
    const auto stamp = QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss_zzz");
    directory_ = QDir(workspace_).filePath("logs/debug/" + stamp + "-" + QUuid::createUuid().toString(QUuid::Id128).left(8));
    if (!QDir().mkpath(directory_) || !record("debug_start", {{"schema_version", 1}, {"project_id", project_},
        {"ui_source", roots_.value("ui")}, {"backend_source", roots_.value("backend")},
        {"range_source", roots_.value("uwb_range")}})) {
      directory_.clear();
      notify_(tr("创建调试日志失败，请检查工程目录权限和磁盘空间。"));
      return false;
    }
    // The UI summary contains startup metadata and normally has no new
    // lines until shutdown. Include it even when Debug starts mid-session.
    if (auto* archive = SessionArchive::instance()) {
      const QString name = QStringLiteral("运行摘要_") + archive->timestamp() + ".txt";
      offsets_[QDir(archive->sessionDirectory()).absoluteFilePath(name)] = 0;
    }
    first_ = false;
    notify_(tr("定位调试日志：%1").arg(QDir::toNativeSeparators(directory_)));
    sync(false);
    timer_.start();
    return true;
  }

  void stop() {
    if (directory_.isEmpty()) return;
    timer_.stop();
    sync(true);
    record("debug_stop", {});
    directory_.clear();
    errors_.clear();
  }

  bool record(const QString& event, QJsonObject fields) {
    if (directory_.isEmpty()) return false;
    fields["event"] = event;
    if (!fields.contains("time")) fields["time"] = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
    const auto bytes = QJsonDocument(fields).toJson(QJsonDocument::Compact) + '\n';
    QFile out(directory_ + "/positioning.jsonl");
    if (out.open(QIODevice::WriteOnly | QIODevice::Append) && out.write(bytes) == bytes.size() && out.flush()) return true;
    warn(out.fileName());
    return false;
  }

private:
  template<class Visitor>
  void visitLogs(Visitor visit) const {
    for (auto it = roots_.cbegin(); it != roots_.cend(); ++it) {
      const auto files = QDir(it.value()).entryInfoList({"*.log", "*.txt"}, QDir::Files | QDir::NoSymLinks);
      for (const auto& file : files) visit(it.key(), file);
    }
  }

  void snapshotOffsets() {
    offsets_.clear();
    visitLogs([this](const QString&, const QFileInfo& file) {
      QFile source(file.absoluteFilePath());
      if (source.open(QIODevice::ReadOnly)) offsets_[source.fileName()] = source.size();
      else warn(source.fileName());
    });
  }

  void warn(const QString& path) {
    if (errors_.contains(path)) return;
    errors_.insert(path);
    notify_(tr("调试日志读写失败：%1").arg(QDir::toNativeSeparators(path)));
  }

  void sync(bool drain) {
    visitLogs([this, drain](const QString& category, const QFileInfo& file) {
      const auto source = file.absoluteFilePath();
      auto& offset = offsets_[source];
      QFile in(source);
      if (!in.open(QIODevice::ReadOnly)) { warn(source); return; }
      // Windows directory entries can keep reporting zero until the backend
      // closes its stream. Query the open handle for the current length.
      const qint64 size = in.size();
      if (size < offset) offset = 0;
      if (size == offset) return;
      if (!in.seek(offset)) { warn(source); return; }
      const QDir dir(directory_);
      QFile out(dir.filePath(category + '/' + file.fileName()));
      if (!dir.mkpath(category) || !out.open(QIODevice::WriteOnly | QIODevice::Append)) { warn(out.fileName()); return; }
      const qint64 limit = drain ? size : qMin(size, offset + 1024 * 1024);
      while (offset < limit) {
        const auto bytes = in.read(qMin<qint64>(65536, limit - offset));
        if (bytes.isEmpty()) { warn(source); return; }
        const auto written = out.write(bytes);
        if (written > 0) offset += written;
        if (written != bytes.size() || !out.flush()) { warn(out.fileName()); return; }
      }
    });
  }

  std::function<void(const QString&)> notify_;
  QTimer timer_;
  QString workspace_, project_, directory_;
  bool first_ = true;
  QMap<QString, QString> roots_;
  QMap<QString, qint64> offsets_;
  QSet<QString> errors_;
};
