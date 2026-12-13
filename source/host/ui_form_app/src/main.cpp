#include <QDir>
#include <QApplication>
#include <QFileInfo>
#include "AppWindow.h"
#include "SessionArchive.h"

namespace {

void configurePortableQtPluginPaths(const char* argv0)
{
  // UI is delivered as bin/ui/ui_form_app.exe, while the Qt DLLs and
  // platforms/qwindows.dll are shared by all programs in bin.
  const QString executablePath = QFileInfo(
    QString::fromLocal8Bit(argv0 ? argv0 : "")).absoluteFilePath();
  const QString applicationDir = QFileInfo(executablePath).absolutePath();
  const QString sharedBinRoot = QDir(applicationDir).absoluteFilePath(QStringLiteral(".."));
  const QString platformPluginPath = QDir(sharedBinRoot).filePath(QStringLiteral("platforms"));
  QByteArray searchPath = sharedBinRoot.toLocal8Bit();
  const QByteArray inheritedPath = qgetenv("PATH");
  if (!inheritedPath.isEmpty()) {
    searchPath += ';';
    searchPath += inheritedPath;
  }
  qputenv("PATH", searchPath);
  if (!QFileInfo::exists(QDir(platformPluginPath).filePath(QStringLiteral("qwindows.dll")))) {
    return;
  }
  qputenv("QT_PLUGIN_PATH", sharedBinRoot.toUtf8());
  qputenv("QT_QPA_PLATFORM_PLUGIN_PATH", platformPluginPath.toUtf8());
}

} // namespace

int main(int argc, char *argv[]){
  configurePortableQtPluginPaths(argc > 0 ? argv[0] : nullptr);
  QApplication app(argc, argv);
  const QString binaryRoot = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral(".."));
  SessionArchive::initialize(QStringLiteral("ui"), binaryRoot);
  QObject::connect(&app, &QCoreApplication::aboutToQuit, [] {
    if (auto* archive = SessionArchive::instance()) archive->finish(QStringLiteral("normal application shutdown"));
  });
  AppWindow w; w.show();
  return app.exec();
}
