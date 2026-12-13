#include "SystemFilePlotHostPage.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QResizeEvent>
#include <QShowEvent>
#include <QStackedLayout>
#include <QTimer>
#include <QVBoxLayout>
#include <QWindow>

namespace {

QString makeIpcName(const QObject* object)
{
  return QStringLiteral("dss_system_file_plot_%1_%2")
    .arg(QCoreApplication::applicationPid())
    .arg(QString::number(reinterpret_cast<quintptr>(object), 16));
}

QString makeToken()
{
  return QStringLiteral("%1-%2-%3")
    .arg(QCoreApplication::applicationPid())
    .arg(QDateTime::currentMSecsSinceEpoch())
    .arg(QString::number(qHash(QDateTime::currentDateTimeUtc().toString()), 16));
}

QString sharedBinaryRootFromAppDir()
{
  QDir dir(QCoreApplication::applicationDirPath());
  for (int i = 0; i < 5; ++i) {
    if (dir.dirName().compare(QStringLiteral("bin"), Qt::CaseInsensitive) == 0)
      return dir.absolutePath();
    if (!dir.cdUp()) break;
  }
  return QCoreApplication::applicationDirPath();
}

} // namespace

SystemFilePlotHostPage::SystemFilePlotHostPage(QWidget* parent)
  : QWidget(parent),
    ipcServerName_(makeIpcName(this)),
    ipcToken_(makeToken())
{
  setObjectName(QStringLiteral("systemFilePlotHostPage"));
  setAttribute(Qt::WA_NativeWindow, true);

  stack_ = new QStackedLayout(this);
  stack_->setContentsMargins(0, 0, 0, 0);
  stack_->setSpacing(0);

  statusPage_ = new QWidget(this);
  auto* statusLayout = new QVBoxLayout(statusPage_);
  statusLayout->setContentsMargins(24, 24, 24, 24);
  statusLayout->setSpacing(12);
  statusLabel_ = new QLabel(QStringLiteral("系统文件画图子程序准备中..."), statusPage_);
  statusLabel_->setAlignment(Qt::AlignCenter);
  statusLabel_->setWordWrap(true);
  restartButton_ = new QPushButton(QStringLiteral("启动/重启系统文件画图"), statusPage_);
  restartButton_->setMinimumWidth(220);
  statusLayout->addStretch(1);
  statusLayout->addWidget(statusLabel_);
  statusLayout->addWidget(restartButton_, 0, Qt::AlignHCenter);
  statusLayout->addStretch(1);

  surface_ = new QWidget(this);
  surface_->setObjectName(QStringLiteral("systemFilePlotEmbedSurface"));
  surface_->setAttribute(Qt::WA_NativeWindow, true);
  surface_->setFocusPolicy(Qt::StrongFocus);
  surfaceLayout_ = new QVBoxLayout(surface_);
  surfaceLayout_->setContentsMargins(0, 0, 0, 0);
  surfaceLayout_->setSpacing(0);

  stack_->addWidget(statusPage_);
  stack_->addWidget(surface_);
  stack_->setCurrentWidget(statusPage_);

  server_ = new QLocalServer(this);
  connect(server_, &QLocalServer::newConnection,
          this, &SystemFilePlotHostPage::onNewConnection);

  process_ = new QProcess(this);
  connect(process_, &QProcess::started,
          this, &SystemFilePlotHostPage::onProcessStarted);
  connect(process_, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
          this, &SystemFilePlotHostPage::onProcessFinished);
  connect(process_, &QProcess::errorOccurred,
          this, &SystemFilePlotHostPage::onProcessError);

  pingTimer_ = new QTimer(this);
  pingTimer_->setInterval(2000);
  connect(pingTimer_, &QTimer::timeout, this, [this]() {
    if (socket_ && socket_->state() == QLocalSocket::ConnectedState) {
      sendJson(QJsonObject{
        {QStringLiteral("protocol"), 1},
        {QStringLiteral("type"), QStringLiteral("command")},
        {QStringLiteral("name"), QStringLiteral("ping")},
        {QStringLiteral("request_id"), nextRequestId(QStringLiteral("ping"))}
      });
    }
  });

  connect(restartButton_, &QPushButton::clicked,
          this, &SystemFilePlotHostPage::restart);
}

SystemFilePlotHostPage::~SystemFilePlotHostPage()
{
  shutdown();
  clearEmbeddedWindow();
  if (server_) server_->close();
  QLocalServer::removeServer(ipcServerName_);
}

void SystemFilePlotHostPage::showEvent(QShowEvent* event)
{
  QWidget::showEvent(event);
  if (!hasStarted_) {
    hasStarted_ = true;
    QTimer::singleShot(0, this, &SystemFilePlotHostPage::startProcess);
  }
}

void SystemFilePlotHostPage::resizeEvent(QResizeEvent* event)
{
  QWidget::resizeEvent(event);
  resizeEmbeddedWindow();
}

void SystemFilePlotHostPage::setStatus(const QString& text)
{
  if (statusLabel_) statusLabel_->setText(text);
  if (stack_) stack_->setCurrentWidget(statusPage_);
}

void SystemFilePlotHostPage::startProcess()
{
  if (closing_ || (process_ && process_->state() != QProcess::NotRunning)) return;

  const QString binRoot = sharedBinaryRootFromAppDir();
  executablePath_ = QDir(binRoot)
    .filePath(QStringLiteral("system_file_plot/system_file_plot_app.exe"));
  // Keep compatibility with a pre-layout build while the new package is
  // being assembled.
  if (!QFileInfo::exists(executablePath_)) {
    executablePath_ = QDir(QCoreApplication::applicationDirPath())
      .filePath(QStringLiteral("system_file_plot_app.exe"));
  }
  if (!QFileInfo::exists(executablePath_)) {
    setStatus(QStringLiteral("找不到独立程序：%1\n请确认 system_file_plot_app.exe 与主程序位于同一 bin 目录。")
                .arg(executablePath_));
    return;
  }

  if (socket_) {
    socket_->disconnectFromServer();
    socket_->deleteLater();
    socket_ = nullptr;
  }
  clearEmbeddedWindow();
  childHwnd_ = 0;
  stack_->setCurrentWidget(statusPage_);
  setStatus(QStringLiteral("正在启动系统文件画图子程序..."));

  server_->close();
  QLocalServer::removeServer(ipcServerName_);
  if (!server_->listen(ipcServerName_)) {
    setStatus(QStringLiteral("本地 IPC 服务启动失败：%1").arg(server_->errorString()));
    return;
  }

  process_->setWorkingDirectory(binRoot);
  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  env.insert(QStringLiteral("PATH"), binRoot + QLatin1Char(';') + env.value(QStringLiteral("PATH")));
  env.insert(QStringLiteral("QT_PLUGIN_PATH"), binRoot);
  const QString platformPluginPath = QDir(binRoot).filePath(QStringLiteral("platforms"));
  if (QFileInfo::exists(QDir(platformPluginPath).filePath(QStringLiteral("qwindows.dll")))) {
    env.insert(QStringLiteral("QT_QPA_PLATFORM_PLUGIN_PATH"), platformPluginPath);
  }
  process_->setProcessEnvironment(env);
  process_->setProgram(executablePath_);
  process_->setArguments({
    QStringLiteral("--ipc-name"), ipcServerName_,
    QStringLiteral("--ipc-token"), ipcToken_
  });
  process_->start();
}

void SystemFilePlotHostPage::stopProcess(bool waitForExit)
{
  if (socket_ && socket_->state() == QLocalSocket::ConnectedState) {
    sendJson(QJsonObject{
      {QStringLiteral("protocol"), 1},
      {QStringLiteral("type"), QStringLiteral("command")},
      {QStringLiteral("name"), QStringLiteral("shutdown")},
      {QStringLiteral("request_id"), nextRequestId(QStringLiteral("shutdown"))}
    });
    socket_->flush();
    if (waitForExit) socket_->waitForBytesWritten(250);
  }
  if (!process_ || process_->state() == QProcess::NotRunning) return;
  if (waitForExit) {
    if (!process_->waitForFinished(1500)) {
      process_->kill();
      process_->waitForFinished(1000);
    }
  } else {
    process_->terminate();
  }
  childHwnd_ = 0;
}

void SystemFilePlotHostPage::shutdown()
{
  // AppWindow::closeEvent() can run before QObject destruction, and
  // QApplication::aboutToQuit can call the same cleanup path again.  Make
  // the operation safe to call from both places.
  if (closing_ && (!process_ || process_->state() == QProcess::NotRunning)) {
    if (pingTimer_) pingTimer_->stop();
    return;
  }

  closing_ = true;
  if (pingTimer_) pingTimer_->stop();
  stopProcess(true);
  clearEmbeddedWindow();
  if (socket_) {
    socket_->disconnectFromServer();
    socket_->deleteLater();
    socket_ = nullptr;
  }
  rx_.clear();
  if (server_) server_->close();
  QLocalServer::removeServer(ipcServerName_);
}

void SystemFilePlotHostPage::restart()
{
  if (closing_) return;
  stopProcess(true);
  hasStarted_ = true;
  QTimer::singleShot(200, this, &SystemFilePlotHostPage::startProcess);
}

void SystemFilePlotHostPage::openFiles(const QStringList& files)
{
  pendingOpenFiles_ = files;
  if (pendingOpenFiles_.isEmpty() || !socket_ || childHwnd_ == 0 ||
      socket_->state() != QLocalSocket::ConnectedState) {
    return;
  }
  QJsonArray fileArray;
  for (const QString& file : pendingOpenFiles_) fileArray.append(file);
  sendJson(QJsonObject{
    {QStringLiteral("protocol"), 1},
    {QStringLiteral("type"), QStringLiteral("command")},
    {QStringLiteral("name"), QStringLiteral("open_files")},
    {QStringLiteral("request_id"), nextRequestId(QStringLiteral("open_files"))},
    {QStringLiteral("payload"), QJsonObject{{QStringLiteral("files"), fileArray}}}
  });
}

void SystemFilePlotHostPage::setCoordinates(const QMap<QString, QPointF>& coordinates)
{
  pendingCoordinates_ = coordinates;
  if (!socket_ || childHwnd_ == 0 || socket_->state() != QLocalSocket::ConnectedState) return;
  QJsonArray entries;
  for (auto it = pendingCoordinates_.cbegin(); it != pendingCoordinates_.cend(); ++it) {
    entries.append(QJsonObject{
      {QStringLiteral("uuid"), it.key()},
      {QStringLiteral("x"), it.value().x()},
      {QStringLiteral("y"), it.value().y()}
    });
  }
  sendJson(QJsonObject{
    {QStringLiteral("protocol"), 1},
    {QStringLiteral("type"), QStringLiteral("command")},
    {QStringLiteral("name"), QStringLiteral("set_coordinates")},
    {QStringLiteral("request_id"), nextRequestId(QStringLiteral("set_coordinates"))},
    {QStringLiteral("payload"), QJsonObject{{QStringLiteral("coordinates"), entries}}}
  });
}

void SystemFilePlotHostPage::onNewConnection()
{
  while (server_->hasPendingConnections()) {
    QLocalSocket* candidate = server_->nextPendingConnection();
    if (socket_ && socket_->state() == QLocalSocket::ConnectedState) {
      candidate->disconnectFromServer();
      candidate->deleteLater();
      continue;
    }
    socket_ = candidate;
    socket_->setParent(this);
    connect(socket_, &QLocalSocket::readyRead,
            this, &SystemFilePlotHostPage::onSocketReadyRead);
    connect(socket_, &QLocalSocket::disconnected,
            this, &SystemFilePlotHostPage::onSocketDisconnected);
    setStatus(QStringLiteral("已连接子程序，正在完成窗口嵌入..."));
  }
}

void SystemFilePlotHostPage::onSocketReadyRead()
{
  if (!socket_) return;
  rx_.append(socket_->readAll());
  while (true) {
    const int newline = rx_.indexOf('\n');
    if (newline < 0) break;
    QByteArray line = rx_.left(newline).trimmed();
    rx_.remove(0, newline + 1);
    if (line.isEmpty()) continue;
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(line, &error);
    if (error.error == QJsonParseError::NoError && document.isObject()) {
      handleJsonMessage(document.object());
    }
  }
  if (rx_.size() > 1024 * 1024) rx_.clear();
}

void SystemFilePlotHostPage::handleJsonMessage(const QJsonObject& object)
{
  if (object.contains(QStringLiteral("protocol")) &&
      object.value(QStringLiteral("protocol")).toInt(1) != 1) {
    return;
  }
  const QString type = object.value(QStringLiteral("type")).toString();
  const QString name = object.value(QStringLiteral("name")).toString();
  const QJsonObject payload = object.value(QStringLiteral("payload")).toObject();
  if (type == QStringLiteral("event") && name == QStringLiteral("ready")) {
    if (payload.value(QStringLiteral("token")).toString() != ipcToken_) {
      setStatus(QStringLiteral("独立程序 IPC 校验失败，已拒绝嵌入。"));
      return;
    }
    bool ok = false;
    const quintptr hwnd = static_cast<quintptr>(payload.value(QStringLiteral("hwnd"))
                                                   .toString().toULongLong(&ok, 10));
    if (!ok || hwnd == 0) {
      setStatus(QStringLiteral("独立程序已启动，但没有返回有效窗口句柄。"));
      return;
    }
    embedChildWindow(hwnd);
    setCoordinates(pendingCoordinates_);
    if (!pendingOpenFiles_.isEmpty()) openFiles(pendingOpenFiles_);
    return;
  }
  if (type == QStringLiteral("event") && name == QStringLiteral("closed")) {
    // The child has already destroyed its native window. Remove the foreign
    // window container before Qt can process another paint/resize event for
    // the now-invalid HWND.
    clearEmbeddedWindow();
    setStatus(QStringLiteral("系统文件画图子程序已退出。"));
    return;
  }
  if (type == QStringLiteral("response") && name == QStringLiteral("pong")) {
    return;
  }
}

void SystemFilePlotHostPage::embedChildWindow(quintptr hwndValue)
{
  clearEmbeddedWindow();
  childHwnd_ = hwndValue;
#ifdef Q_OS_WIN
  if (!childHwnd_ || !surface_ || !surfaceLayout_) {
    setStatus(QStringLiteral("窗口嵌入失败：无效 HWND。"));
    return;
  }
  // Use Qt's foreign-window container instead of changing a Qt top-level
  // window's Win32 style behind its own Qt event loop.  This keeps the native
  // window relationship represented by Qt and avoids invalid raster-paint
  // callbacks when a child dialog or plot is opened.
  foreignWindow_ = QWindow::fromWinId(static_cast<WId>(childHwnd_));
  if (!foreignWindow_) {
    childHwnd_ = 0;
    setStatus(QStringLiteral("窗口嵌入失败：无法创建 Qt 外部窗口对象。"));
    return;
  }
  windowContainer_ = QWidget::createWindowContainer(foreignWindow_, surface_);
  if (!windowContainer_) {
    delete foreignWindow_;
    foreignWindow_ = nullptr;
    childHwnd_ = 0;
    setStatus(QStringLiteral("窗口嵌入失败：无法创建窗口容器。"));
    return;
  }
  windowContainer_->setObjectName(QStringLiteral("systemFilePlotWindowContainer"));
  windowContainer_->setFocusPolicy(Qt::StrongFocus);
  windowContainer_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
  surfaceLayout_->addWidget(windowContainer_);
  resizeEmbeddedWindow();
  windowContainer_->show();
  stack_->setCurrentWidget(surface_);
  surface_->setFocus();
#else
  Q_UNUSED(hwndValue);
  setStatus(QStringLiteral("当前平台不是 Windows，暂不支持 HWND 嵌入。"));
#endif
}

void SystemFilePlotHostPage::clearEmbeddedWindow()
{
  if (windowContainer_) {
    if (surfaceLayout_) surfaceLayout_->removeWidget(windowContainer_);
    delete windowContainer_;
    windowContainer_ = nullptr;
    foreignWindow_ = nullptr;
  }
  childHwnd_ = 0;
}

void SystemFilePlotHostPage::resizeEmbeddedWindow()
{
#ifdef Q_OS_WIN
  if (!windowContainer_ || !surface_) return;
  windowContainer_->setGeometry(surface_->rect());
#endif
}

void SystemFilePlotHostPage::sendJson(const QJsonObject& object)
{
  if (!socket_ || socket_->state() != QLocalSocket::ConnectedState) return;
  socket_->write(QJsonDocument(object).toJson(QJsonDocument::Compact));
  socket_->write("\n");
  socket_->flush();
}

QString SystemFilePlotHostPage::nextRequestId(const QString& operation)
{
  ++requestSequence_;
  return QStringLiteral("%1-%2-%3")
    .arg(operation)
    .arg(QCoreApplication::applicationPid())
    .arg(requestSequence_);
}

void SystemFilePlotHostPage::onSocketDisconnected()
{
  if (sender() != socket_) return;
  clearEmbeddedWindow();
  if (!closing_) {
    setStatus(QStringLiteral("系统文件画图子程序连接已断开，可点击按钮重新启动。"));
  }
}

void SystemFilePlotHostPage::onProcessStarted()
{
  setStatus(QStringLiteral("系统文件画图子程序已启动，等待 IPC 握手..."));
  if (pingTimer_) pingTimer_->start();
}

void SystemFilePlotHostPage::onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
  if (pingTimer_) pingTimer_->stop();
  clearEmbeddedWindow();
  if (!closing_) {
    setStatus(QStringLiteral("系统文件画图子程序已退出（code=%1，%2）。")
                .arg(exitCode)
                .arg(exitStatus == QProcess::CrashExit ? QStringLiteral("崩溃") : QStringLiteral("正常退出")));
  }
}

void SystemFilePlotHostPage::onProcessError(QProcess::ProcessError error)
{
  if (closing_) return;
  setStatus(QStringLiteral("系统文件画图子程序启动失败（错误码 %1）：%2")
              .arg(static_cast<int>(error))
              .arg(process_ ? process_->errorString() : QString()));
}
