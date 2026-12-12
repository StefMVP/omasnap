#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include "capture.hpp"
#include "chrome-theme.hpp"
#include "cli-path.hpp"
#include "editor.hpp"
#include "instance-lock.hpp"
#include "output-config.hpp"
#include "overlay-chrome.hpp"
#include "overlay-dismissal.hpp"
#include "overlay-layer.hpp"
#include "pin.hpp"
#include "pin-file.hpp"
#include "recent-snaps.hpp"
#include "startup-timing.hpp"
#include "state-marker.hpp"

#include <LayerShellQt/Window>


#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTimer>
#include <QApplication>

#include <algorithm>
#include <memory>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QLockFile>
#include <QScopeGuard>
#include <QScreen>
#include <QSocketNotifier>
#include <QThread>
#include <QUrl>
#include <QWindow>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace {
class PosixSignalNotifier final : public QObject {
public:
  explicit PosixSignalNotifier(QObject *parent = nullptr) : QObject(parent) {
    if (::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                     fds_) != 0)
      return; // Default signal disposition stays in effect.
    signalFd_ = fds_[0];

    struct sigaction sa{};
    sa.sa_handler = [](int) {
      const int savedErrno = errno;
      const char byte = 1;
      const int fd = signalFd_;
      if (fd >= 0)
        static_cast<void>(::write(fd, &byte, sizeof(byte)));
      errno = savedErrno;
    };
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigintInstalled_ = ::sigaction(SIGINT, &sa, &previousSigint_) == 0;
    sigtermInstalled_ = ::sigaction(SIGTERM, &sa, &previousSigterm_) == 0;
    if (!sigintInstalled_ && !sigtermInstalled_) {
      closeSockets();
      return;
    }

    notifier_ = new QSocketNotifier(fds_[1], QSocketNotifier::Read, this);
    connect(notifier_, &QSocketNotifier::activated, this, [this] {
      notifier_->setEnabled(false);
      char bytes[32];
      while (::read(fds_[1], bytes, sizeof(bytes)) > 0) {
      }
      QCoreApplication::quit();
    });
  }

  ~PosixSignalNotifier() override {
    if (sigintInstalled_)
      ::sigaction(SIGINT, &previousSigint_, nullptr);
    if (sigtermInstalled_)
      ::sigaction(SIGTERM, &previousSigterm_, nullptr);
    closeSockets();
  }

private:
  void closeSockets() {
    signalFd_ = -1;
    for (int &fd : fds_) {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  }

  static inline int fds_[2]{-1, -1};
  static inline volatile sig_atomic_t signalFd_ = -1;
  struct sigaction previousSigint_{};
  struct sigaction previousSigterm_{};
  bool sigintInstalled_ = false;
  bool sigtermInstalled_ = false;
  QSocketNotifier *notifier_ = nullptr;
};
// All compositor IPC runs on a worker, including the pre-map rules. A
// missing or wedged hyprctl is bounded and never stalls a visible editor.
QByteArray hyprctlOutput(const QStringList &arguments) {
  QProcess process;
  process.start(QStringLiteral("hyprctl"), arguments);
  if (!process.waitForFinished(500)) {
    process.kill();
    process.waitForFinished(500);
    return {};
  }
  if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
    return {};
  return process.readAllStandardOutput();
}

bool readExact(int fd, void *buf, std::size_t len, int timeoutMs) {
  auto *out = static_cast<unsigned char *>(buf);
  std::size_t got = 0;
  while (got < len) {
    pollfd pfd{fd, POLLIN, 0};
    const int rc = ::poll(&pfd, 1, timeoutMs);
    if (rc <= 0)
      return false;
    const ssize_t n = ::read(fd, out + got, len - got);
    if (n > 0) {
      got += static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

void writeReplyByte(int fd, char code) {
  ssize_t r = 0;
  do {
    r = ::write(fd, &code, 1);
  } while (r < 0 && errno == EINTR);
}

bool isCaptureModeKeyword(const QString &value) {
  return value == QStringLiteral("smart") ||
         value == QStringLiteral("region") ||
         value == QStringLiteral("window") ||
         value == QStringLiteral("windows") ||
         value == QStringLiteral("fullscreen") ||
         value == QStringLiteral("scroll");
}

int runDaemon(QApplication &application, const QString &runtime) {
  QLockFile daemonLock(
      QDir(runtime).filePath(QStringLiteral("omasnap.daemon.lock")));
  daemonLock.setStaleLockTime(0);
  if (!daemonLock.tryLock(0)) {
    qCritical() << "Another omasnap daemon is already running";
    return 1;
  }

  // Pre-warm bundled fonts and FontConfig matches once at daemon startup so
  // every triggered capture pays 0 ms for font loading.
  static_cast<void>(loadCaptureFonts());
  static_cast<void>(QFontMetrics(chromeMonoFont(12, true))
                        .horizontalAdvance(QStringLiteral("1920 × 1080")));
  static_cast<void>(
      QFontMetrics(chromeFont(13)).horizontalAdvance(QStringLiteral("Shortcuts")));

  const QString sockPath =
      QDir(runtime).filePath(QStringLiteral("daemon.sock"));
  const QByteArray encoded = QFile::encodeName(sockPath);
  sockaddr_un addr{};
  if (encoded.isEmpty() ||
      static_cast<std::size_t>(encoded.size()) >= sizeof(addr.sun_path)) {
    qCritical() << "Daemon socket path is too long";
    return 1;
  }
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, encoded.constData(),
              static_cast<std::size_t>(encoded.size()) + 1);

  const int listenFd =
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (listenFd < 0) {
    qCritical("Could not create daemon socket: %s", std::strerror(errno));
    return 1;
  }
  ::unlink(addr.sun_path);
  if (::bind(listenFd, reinterpret_cast<const sockaddr *>(&addr),
             sizeof(addr)) != 0 ||
      ::chmod(addr.sun_path, 0600) != 0 || ::listen(listenFd, 16) != 0) {
    qCritical("Could not listen on daemon socket: %s", std::strerror(errno));
    ::close(listenFd);
    ::unlink(addr.sun_path);
    return 1;
  }
  const auto cleanupSocket = qScopeGuard([listenFd, sockPath] {
    ::close(listenFd);
    QFile::remove(sockPath);
  });

  application.setQuitOnLastWindowClosed(false);
  const QByteArray baseShotDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
  const QByteArray baseNotify = qgetenv("OMASNAP_NOTIFY");

  std::unique_ptr<CaptureEditor> activeEditor;
  std::unique_ptr<OverlayDismissal> activeDismissal;

  QSocketNotifier notifier(listenFd, QSocketNotifier::Read);
  QObject::connect(&notifier, &QSocketNotifier::activated, &application, [&] {
    for (;;) {
      const int client =
          ::accept4(listenFd, nullptr, nullptr, SOCK_CLOEXEC);
      if (client < 0)
        break;
      const auto closeClient = qScopeGuard([client] { ::close(client); });

      uint32_t payloadLen = 0;
      if (!readExact(client, &payloadLen, sizeof(payloadLen), 200) ||
          payloadLen > 65536) {
        writeReplyByte(client, 'F');
        continue;
      }
      QByteArray payload(static_cast<qsizetype>(payloadLen), Qt::Uninitialized);
      if (payloadLen > 0 &&
          !readExact(client, payload.data(), payloadLen, 200)) {
        writeReplyByte(client, 'F');
        continue;
      }

      bool profile = false;
      QByteArray reqShotDir;
      QStringList reqArgs{QStringLiteral("omasnap")};
      qsizetype pos = 0;
      while (pos < payload.size()) {
        const qsizetype end = payload.indexOf('\0', pos);
        const QByteArray token =
            end < 0 ? payload.mid(pos) : payload.mid(pos, end - pos);
        pos = end < 0 ? payload.size() : end + 1;
        if (token.startsWith('\x01')) {
          if (token == "\x01PROFILE=1")
            profile = true;
          else if (token.startsWith("\x01SHOT_DIR="))
            reqShotDir = token.mid(10);
        } else {
          reqArgs.push_back(QString::fromLocal8Bit(token));
        }
      }

      QCommandLineParser reqParser;
      configureCaptureCommandLine(reqParser);
      if (!reqParser.parse(reqArgs) ||
          reqParser.isSet(QStringLiteral("help")) ||
          reqParser.isSet(QStringLiteral("version")) ||
          reqParser.isSet(QStringLiteral("daemon")) ||
          reqParser.isSet(QStringLiteral("pin")) ||
          reqParser.isSet(QStringLiteral("preview")) ||
          reqParser.isSet(QStringLiteral("clipboard")) ||
          reqParser.isSet(QStringLiteral("recent")) ||
          !reqParser.value(QStringLiteral("file")).isEmpty()) {
        writeReplyByte(client, 'F');
        continue;
      }
      const QStringList positional = reqParser.positionalArguments();
      if (positional.size() > 1 ||
          (!positional.isEmpty() &&
           !resolveLocalImagePath(positional.first()).isEmpty())) {
        writeReplyByte(client, 'F');
        continue;
      }

      // Toggle off an already-open capture overlay immediately.
      if (activeEditor) {
        activeEditor->close();
        writeReplyByte(client, '0');
        continue;
      }

      startupTimingReset(profile);
      startupTimingMark("daemon request received");

      if (reqParser.isSet(QStringLiteral("notify")))
        qputenv("OMASNAP_NOTIFY", "1");
      else if (baseNotify.isEmpty())
        qunsetenv("OMASNAP_NOTIFY");
      else
        qputenv("OMASNAP_NOTIFY", baseNotify);

      if (!reqShotDir.isEmpty())
        qputenv("OMASNAP_SCREENSHOT_DIR", reqShotDir);
      else if (baseShotDir.isEmpty())
        qunsetenv("OMASNAP_SCREENSHOT_DIR");
      else
        qputenv("OMASNAP_SCREENSHOT_DIR", baseShotDir);

      const QString editorModeArg =
          reqParser.value(QStringLiteral("editor")).trimmed().toLower();
      if (!editorModeArg.isEmpty() &&
          editorModeArg != QStringLiteral("window") &&
          editorModeArg != QStringLiteral("overlay")) {
        writeReplyByte(client, 'F');
        continue;
      }
      const bool editorWindowMode =
          editorModeArg == QStringLiteral("window") ||
          (editorModeArg.isEmpty() && loadEditorWindowMode(defaultConfigPath()));

      QuickOutputMode quickOutputMode = QuickOutputMode::None;
      if (reqParser.isSet(QStringLiteral("copy")) &&
          reqParser.isSet(QStringLiteral("save")))
        quickOutputMode = QuickOutputMode::Both;
      else if (reqParser.isSet(QStringLiteral("copy")))
        quickOutputMode = QuickOutputMode::Copy;
      else if (reqParser.isSet(QStringLiteral("save")))
        quickOutputMode = QuickOutputMode::Save;
      if (quickOutputMode == QuickOutputMode::None &&
          !reqParser.isSet(QStringLiteral("editor")))
        quickOutputMode = QuickOutputMode::CopyAndPreview;

      CaptureEditor::CaptureMode captureMode =
          CaptureEditor::CaptureMode::Smart;
      if (reqParser.isSet(QStringLiteral("capture-fullscreen")))
        captureMode = CaptureEditor::CaptureMode::Fullscreen;
      else if (reqParser.isSet(QStringLiteral("capture-window")))
        captureMode = CaptureEditor::CaptureMode::Window;
      else if (reqParser.isSet(QStringLiteral("scroll")))
        captureMode = CaptureEditor::CaptureMode::Scroll;
      else if (reqParser.isSet(QStringLiteral("capture-region")))
        captureMode = CaptureEditor::CaptureMode::Region;
      if (!positional.isEmpty()) {
        const QString mode = positional.first();
        if (mode == QStringLiteral("fullscreen"))
          captureMode = CaptureEditor::CaptureMode::Fullscreen;
        else if (mode == QStringLiteral("windows") ||
                 mode == QStringLiteral("window"))
          captureMode = CaptureEditor::CaptureMode::Window;
        else if (mode == QStringLiteral("smart"))
          captureMode = CaptureEditor::CaptureMode::Smart;
        else if (mode == QStringLiteral("region"))
          captureMode = CaptureEditor::CaptureMode::Region;
        else if (mode == QStringLiteral("scroll"))
          captureMode = CaptureEditor::CaptureMode::Scroll;
        else {
          writeReplyByte(client, 'F');
          continue;
        }
      }

      CaptureData capture;
      QVector<MonitorInfo> allMonitors;
      QPoint initialCursor;
      QString error;
      if (!probeTargetMonitor(capture.monitor, allMonitors, error, true, 10000,
                              &initialCursor)) {
        qCritical().noquote() << error;
        sendCaptureNotification(
            QStringLiteral("Screenshot failed: %1").arg(error));
        writeReplyByte(client, '1');
        continue;
      }
      startupTimingMark("focused monitor probed");

      const bool instantFullscreenOutput =
          captureMode == CaptureEditor::CaptureMode::Fullscreen &&
          quickOutputMode != QuickOutputMode::None &&
          quickOutputMode != QuickOutputMode::CopyAndPreview;
      const QByteArray clientsJson =
          instantFullscreenOutput ? QByteArray{} : fetchClientsJson(5000);
      if (!captureMonitorPixels(
              capture.monitor, capture, !instantFullscreenOutput, error,
              clientsJson.isEmpty() ? nullptr : &clientsJson)) {
        qCritical().noquote() << error;
        sendCaptureNotification(
            QStringLiteral("Screenshot failed: %1").arg(error));
        writeReplyByte(client, '1');
        continue;
      }
      startupTimingMark("monitor pixels captured");

      if (instantFullscreenOutput) {
        QString outputError;
        const QSize expectedSize(
            qRound(capture.previewSize.width() * capture.monitor.scale),
            qRound(capture.previewSize.height() * capture.monitor.scale));
        const QImage output =
            capture.monitor.scale <= 1.0 || capture.source.size() == expectedSize
                ? capture.source
                : renderCapture(capture, QRectF(QPointF(), capture.previewSize),
                                {}, BackgroundStyle::None);
        const bool ok =
            quickOutput(output, quickOutputMode, outputError, capture.previewSize);
        if (!ok)
          qCritical().noquote() << outputError;
        writeReplyByte(client, ok ? '0' : '1');
        continue;
      }

      QScreen *targetScreen = QGuiApplication::primaryScreen();
      for (QScreen *screen : QGuiApplication::screens()) {
        if (screen->name() == capture.monitor.name) {
          targetScreen = screen;
          break;
        }
      }
      if (!targetScreen) {
        writeReplyByte(client, '1');
        continue;
      }

      activeEditor = std::make_unique<CaptureEditor>(
          std::move(capture), captureMode, quickOutputMode, OperationLog{},
          nullptr, editorWindowMode);
      activeEditor->setOtherMonitors(allMonitors, clientsJson);
      activeEditor->setInitialGlobalCursor(initialCursor);
      startupTimingMark("CaptureEditor constructed");
      activeEditor->setScreen(targetScreen);
      LayerShellQt::Window *layerWindow =
          configureOverlayLayer(*activeEditor, targetScreen, true);
      if (!layerWindow) {
        activeEditor.reset();
        writeReplyByte(client, '1');
        continue;
      }
      activeEditor->setLayerWindow(layerWindow);
      activeEditor->syncRefreshRate(targetScreen);
      activeDismissal = std::make_unique<OverlayDismissal>(*activeEditor);
      QObject::connect(
          activeEditor.get(), &CaptureEditor::sessionFinished, &application,
          [&activeEditor, &activeDismissal] {
            activeDismissal.reset();
            if (activeEditor) {
              activeEditor->hide();
              finishSavingStateMarkers();
              CaptureEditor *retiring = activeEditor.release();
              retiring->deleteLater();
            }
          });
      startupTimingMark("layer surface configured");
      activeEditor->show();
      activeEditor->setFocus(Qt::ActiveWindowFocusReason);
      startupTimingMark("show requested; entering event loop");
      writeReplyByte(client, '0');
    }
  });

  const int result = application.exec();
  activeDismissal.reset();
  if (activeEditor) {
    activeEditor->hide();
    finishSavingStateMarkers();
    activeEditor.reset();
  }
  daemonLock.unlock();
  return result;
}

} // namespace

int main(int argc, char **argv) {
  startupTimingMark("entered main");
  QCoreApplication::setApplicationName(QStringLiteral("omasnap"));
  QCoreApplication::setApplicationVersion(QString::fromLatin1(OMASNAP_VERSION));
  QCoreApplication::setOrganizationName(QStringLiteral("Omarchy"));
  // Resolve editor presentation before Qt consumes its own command-line flags.
  QStringList rawArguments;
  for (int index = 0; index < argc; ++index)
    rawArguments.push_back(QString::fromLocal8Bit(argv[index]));
  QCommandLineParser startupParser;
  configureCaptureCommandLine(startupParser, true);
  const bool startupParsed = startupParser.parse(rawArguments);
  const bool daemonRequested =
      startupParsed && startupParser.isSet(QStringLiteral("daemon"));
  const bool windowedEditorProcess = startupParsed && !daemonRequested &&
      windowedEditorRequested(startupParser, loadEditorWindowMode(defaultConfigPath()));

  // For cold live captures, overlap direct Hyprland socket + Wayland output
  // capture on a worker thread with QApplication construction on the main thread.
  const QStringList earlyPositional =
      startupParsed ? startupParser.positionalArguments() : QStringList{};
  const bool earlyLiveCapture =
      startupParsed && !daemonRequested &&
      !startupParser.isSet(QStringLiteral("help")) &&
      !startupParser.isSet(QStringLiteral("version")) &&
      !startupParser.isSet(QStringLiteral("pin")) &&
      !startupParser.isSet(QStringLiteral("preview")) &&
      !startupParser.isSet(QStringLiteral("clipboard")) &&
      !startupParser.isSet(QStringLiteral("recent")) &&
      startupParser.value(QStringLiteral("file")).isEmpty() &&
      earlyPositional.size() <= 1 &&
      (earlyPositional.isEmpty() || isCaptureModeKeyword(earlyPositional.first()));

  const QString runtime = secureRuntimeDirectory();
  std::unique_ptr<QLockFile> preLock;
  bool earlyLockAcquired = false;
  bool preCaptureStarted = false;
  bool preCaptureOk = false;
  CaptureData preCaptureData;
  QVector<MonitorInfo> preAllMonitors;
  QPoint preInitialCursor;
  QByteArray preClientsJson;
  QString preCaptureError;
  std::thread preCaptureThread;
  const auto joinPreCapture = qScopeGuard([&preCaptureThread] {
    if (preCaptureThread.joinable())
      preCaptureThread.join();
  });

  if (earlyLiveCapture && !runtime.isEmpty()) {
    // If an overlay is already active (including inside --daemon), dismiss it
    // without touching the screen or spawning a capture thread.
    if (dismissActiveOverlay())
      return 0;
    preLock = std::make_unique<QLockFile>(
        QDir(runtime).filePath(QStringLiteral("omasnap.instance")));
    preLock->setStaleLockTime(0);
    if (preLock->tryLock(0)) {
      earlyLockAcquired = true;
      const bool earlyFullscreen =
          startupParser.isSet(QStringLiteral("capture-fullscreen")) ||
          (!earlyPositional.isEmpty() &&
           earlyPositional.first() == QStringLiteral("fullscreen"));
      const bool earlyInstantFullscreen =
          earlyFullscreen && (startupParser.isSet(QStringLiteral("copy")) ||
                              startupParser.isSet(QStringLiteral("save")));
      preCaptureStarted = true;
      preCaptureThread = std::thread([&, includeWindows = !earlyInstantFullscreen] {
        if (!probeTargetMonitor(preCaptureData.monitor, preAllMonitors,
                                preCaptureError, true, 10000,
                                &preInitialCursor))
          return;
        if (includeWindows)
          preClientsJson = fetchClientsJson(5000);
        preCaptureOk = captureMonitorPixels(
            preCaptureData.monitor, preCaptureData, includeWindows,
            preCaptureError,
            preClientsJson.isEmpty() ? nullptr : &preClientsJson);
      });
    } else {
      preLock.reset();
    }
  }

  // Window::get below gives only the capture surface a layer-shell role.
  // Dialogs and pinned windows keep Qt's normal xdg-shell integration.
  qunsetenv("QT_WAYLAND_SHELL_INTEGRATION");
  // Omarchy exports QT_QPA_PLATFORMTHEME=gtk3 session-wide. Honouring it
  // loads the qgtk3 plugin, which initialises GTK inside this process
  // (measured 81-112 ms of QApplication construction, plus ~20-24 MiB of
  // RSS) for hand-painted chrome and Qt's own file chooser.
  // Qt's built-in generic theme is all it needs, so select it by name
  // (an empty value would let Qt pick a theme from XDG_CURRENT_DESKTOP
  // instead). The chrome font is pinned in chromeFont() rather than taken
  // from the theme. `-platformtheme gtk3` on the command line still
  // overrides this for debugging.
  qputenv("QT_QPA_PLATFORMTHEME", "generic");
  QGuiApplication::setDesktopFileName(QStringLiteral("omasnap"));
  QApplication application(argc, argv);
  startupTimingMark("QApplication constructed");
  // With the external desktop theme bypassed, Qt's default font would be
  // generic "Sans Serif 9"; pin what the theme used to install before any
  // widget is created, so painter/widget default-font text keeps its size and
  // face.
  QApplication::setFont(chromeDefaultFont());

  // A stitched scroll capture (or any tall pinned image) exceeds Qt's default
  // 256 MB image-decode allocation limit; lift it so --file/--pin can open it.
  QImageReader::setAllocationLimit(0);
  PosixSignalNotifier signalNotifier(&application);

  QCommandLineParser parser;
  configureCaptureCommandLine(parser);
  parser.process(application);
  startupTimingMark("command line parsed");
  // The environment carries --notify to the pins and editors this starts.
  if (parser.isSet(QStringLiteral("notify")))
    qputenv("OMASNAP_NOTIFY", "1");
  // After parsing: --help and --version exit() inside process(), which skips
  // ~QApplication's wait for the theme loader thread and crashes its teardown.
  initializeChromeTheme();

  if (parser.isSet(QStringLiteral("daemon"))) {
    if (runtime.isEmpty()) {
      qCritical() << "Could not create private runtime directory";
      return 1;
    }
    return runDaemon(application, runtime);
  }

  QString filePath = parser.value(QStringLiteral("file"));
  const bool clipboardInput = parser.isSet(QStringLiteral("clipboard"));

  const QString editorModeArg = parser.value(QStringLiteral("editor")).trimmed().toLower();
  if (!editorModeArg.isEmpty() &&
      editorModeArg != QStringLiteral("window") &&
      editorModeArg != QStringLiteral("overlay")) {
    qCritical() << "--editor takes window or overlay";
    return 2;
  }
  const bool editorWindowMode =
      editorModeArg == QStringLiteral("window") ||
      (editorModeArg.isEmpty() && loadEditorWindowMode(defaultConfigPath()));

  QuickOutputMode quickOutputMode = QuickOutputMode::None;
  if (parser.isSet(QStringLiteral("copy")) && parser.isSet(QStringLiteral("save")))
    quickOutputMode = QuickOutputMode::Both;
  else if (parser.isSet(QStringLiteral("copy")))
    quickOutputMode = QuickOutputMode::Copy;
  else if (parser.isSet(QStringLiteral("save")))
    quickOutputMode = QuickOutputMode::Save;

  CaptureEditor::CaptureMode captureMode = CaptureEditor::CaptureMode::Smart;
  int requestedModes = parser.isSet(QStringLiteral("capture-fullscreen")) +
                       parser.isSet(QStringLiteral("capture-window")) + parser.isSet(QStringLiteral("capture-region")) +
                       parser.isSet(QStringLiteral("scroll"));
  if (parser.isSet(QStringLiteral("capture-fullscreen")))
    captureMode = CaptureEditor::CaptureMode::Fullscreen;
  else if (parser.isSet(QStringLiteral("capture-window")))
    captureMode = CaptureEditor::CaptureMode::Window;
  else if (parser.isSet(QStringLiteral("scroll")))
    captureMode = CaptureEditor::CaptureMode::Scroll;
  else if (parser.isSet(QStringLiteral("capture-region")))
    captureMode = CaptureEditor::CaptureMode::Region;

  const QStringList positional = parser.positionalArguments();
  if (parser.isSet(QStringLiteral("pin")) || parser.isSet(QStringLiteral("preview"))) {
    if (!filePath.isEmpty() || clipboardInput || requestedModes > 0 ||
        !positional.isEmpty() || quickOutputMode != QuickOutputMode::None ||
        (parser.isSet(QStringLiteral("pin")) && parser.isSet(QStringLiteral("preview")))) {
      qCritical()
          << "Pinned mode cannot be combined with capture or edit targets";
      return 2;
    }
    const bool preview = parser.isSet(QStringLiteral("preview"));
    const QString target = parser.value(preview ? QStringLiteral("preview") : QStringLiteral("pin"));
    QString pinPath = QUrl(target).toLocalFile();
    if (pinPath.isEmpty())
      pinPath = target;
    return runPinnedCapture(pinPath, preview ? PinLifetime::Timed : PinLifetime::Persistent);
  }
  if (positional.size() > 1) {
    qCritical() << "Only one capture target may be specified";
    return 2;
  }
  if (!positional.isEmpty()) {
    const QString localTarget = resolveLocalImagePath(positional.first());
    if (filePath.isEmpty() && !localTarget.isEmpty()) {
      filePath = localTarget;
    } else {
      ++requestedModes;
      const QString mode = positional.first();
      if (mode == QStringLiteral("fullscreen"))
        captureMode = CaptureEditor::CaptureMode::Fullscreen;
      else if (mode == QStringLiteral("windows") ||
               mode == QStringLiteral("window"))
        captureMode = CaptureEditor::CaptureMode::Window;
      else if (mode == QStringLiteral("smart"))
        captureMode = CaptureEditor::CaptureMode::Smart;
      else if (mode == QStringLiteral("region"))
        captureMode = CaptureEditor::CaptureMode::Region;
      else if (mode == QStringLiteral("scroll"))
        captureMode = CaptureEditor::CaptureMode::Scroll;
      else {
        qCritical().noquote()
            << QStringLiteral("Unknown capture target: %1").arg(mode);
        return 2;
      }
    }
  }
  if (filePath.isEmpty() && requestedModes > 1) {
    qCritical() << "Capture mode options are mutually exclusive";
    return 2;
  }
  if (!filePath.isEmpty() && requestedModes > 0) {
    qCritical() << "An image file cannot be combined with a capture mode";
    return 2;
  }
  if (clipboardInput && (!filePath.isEmpty() || requestedModes > 0)) {
    qCritical() << "Clipboard input cannot be combined with another target";
    return 2;
  }
  // A --notify toast's Edit reopens its capture's layers from the recent
  // shelf, like the overlay's recent cards; the image given alongside is the
  // fallback once the shelf has dropped that capture.
  std::optional<RecentSnap> reopenedRecent;
  if (parser.isSet(QStringLiteral("recent"))) {
    reopenedRecent = findRecentSnap(parser.value(QStringLiteral("recent")));
    if (reopenedRecent)
      filePath = reopenedRecent->sourcePath;
  }
  const bool editingImage = clipboardInput || !filePath.isEmpty();
  if (editingImage && quickOutputMode != QuickOutputMode::None) {
    qCritical()
        << "Quick output options cannot be combined with an image input";
    return 2;
  }
  if (!editingImage && quickOutputMode == QuickOutputMode::None &&
      !parser.isSet(QStringLiteral("editor")))
    quickOutputMode = QuickOutputMode::CopyAndPreview;
  startupTimingMark("options resolved");
  // Annotation fonts (Neucha, JetBrains Mono, Inter Display) are loaded lazily
  // after the first overlay paint or on first annotationTextFont() call, saving
  // ~8.6 ms on the capture launch path.
  if (editingImage && !loadCaptureFonts())
    return 1;
  startupTimingMark("capture font loaded");
  application.setQuitOnLastWindowClosed(true);

  startupTimingMark("runtime directory ready");
  if (runtime.isEmpty()) {
    qCritical() << "Could not create private runtime directory";
    return 1;
  }
  if (editingImage) {
    // Dismiss any daemon-owned overlay cleanly without terminating the daemon.
    if (dismissActiveOverlay())
      QThread::msleep(20);
  }
  std::unique_ptr<QLockFile> ownedLock;
  QLockFile *activeLock = nullptr;
  if (earlyLockAcquired && preLock) {
    activeLock = preLock.get();
    startupTimingMark("instance lock acquired");
  } else {
    ownedLock = std::make_unique<QLockFile>(
        QDir(runtime).filePath(QStringLiteral("omasnap.instance")));
    // Every capture, quick output included, dismisses a running overlay instead
    // of starting a second one: a late capture would otherwise photograph that overlay.
    // Editing an image always takes over so the requested editor can open.
    const InstanceLockResult lockResult = acquireInstanceLock(
        *ownedLock, editingImage ? InstanceMode::EditFile
                                 : InstanceMode::Capture);
    startupTimingMark("instance lock acquired");
    if (lockResult.signalledPid != 0)
      qInfo().noquote() << QStringLiteral("Asked the running omasnap (pid %1) to "
                                          "quit")
                               .arg(lockResult.signalledPid);
    if (!lockResult.proceed) {
      if (!lockResult.error.isEmpty())
        qCritical().noquote() << lockResult.error;
      return lockResult.exitCode;
    }
    activeLock = ownedLock.get();
  }
  QLockFile &instanceLock = *activeLock;

  CaptureData capture;
  QVector<MonitorInfo> allMonitors;
  QPoint initialCursor;
  QByteArray clientsJson;
  OperationLog restoredLog;
  QString error;
  std::shared_ptr<PinSnapshotFile> pinDocument;
  if (parser.isSet(QStringLiteral("pin-document"))) {
    const QString path = parser.value(QStringLiteral("pin-document"));
    if (!editingImage || !PinSnapshotFile::isOwnedPath(path)) {
      qCritical("Invalid pinned document");
      return 1;
    }
    pinDocument = std::make_shared<PinSnapshotFile>(path);
    if (!pinDocument->isLocked()) {
      qCritical("Could not retain the pinned document");
      return 1;
    }
  }
  const bool instantFullscreenOutput =
      !editingImage && captureMode == CaptureEditor::CaptureMode::Fullscreen &&
      quickOutputMode != QuickOutputMode::None &&
      quickOutputMode != QuickOutputMode::CopyAndPreview;
  if (editingImage) {
    QImage image;
    QString inputName;
    if (clipboardInput) {
      if (!loadClipboardImage(image, error)) {
        const QString message =
            QStringLiteral("Could not load clipboard image: %1").arg(error);
        qCritical().noquote() << message;
        sendCaptureNotification(message);
        return 1;
      }
      inputName = QStringLiteral("clipboard image");
    } else {
      QString localFile = QUrl(filePath).toLocalFile();
      if (localFile.isEmpty())
        localFile = filePath;
      image.load(localFile);
      if (image.isNull()) {
        qCritical().noquote()
            << QStringLiteral("Could not load image: %1").arg(filePath);
        return 1;
      }
      inputName = localFile;
      if (!loadSidecarOperationLog(localFile, restoredLog, error)) {
        qCritical().noquote()
            << QStringLiteral("Could not restore operation log: %1").arg(error);
        return 1;
      }
      // Ownership of private handoff files ends once both source and log
      // are in memory. Ordinary user files are excluded by the helper.
      removeEditorHandoff(localFile, parser.value(QStringLiteral("handoff-token")));
    }
    describeFileCapture(capture, image, restoredLog);
    capture.monitor.name = parser.value(QStringLiteral("handoff-monitor"));
    // Without a handoff, open where the user is, like a capture does: a
    // toast's Edit is clicked on the focused monitor, not the primary one.
    // The lookup is optional, so a stalled hyprctl falls back to the
    // primary screen quickly instead of delaying the editor.
    if (capture.monitor.name.isEmpty()) {
      MonitorInfo focused;
      QString focusError;
      if (probeFocusedMonitor(focused, focusError, 500))
        capture.monitor.name = focused.name;
    }
    captureMode = CaptureEditor::CaptureMode::File;
    qInfo().noquote() << QStringLiteral("Opened %1 for annotation (%2x%3)")
                             .arg(inputName)
                             .arg(image.width())
                             .arg(image.height());
    startupTimingMark("input image prepared");
    startupTimingMark("pixel capture skipped");
  } else if (preCaptureStarted) {
    if (preCaptureThread.joinable())
      preCaptureThread.join();
    if (!preCaptureOk) {
      qCritical().noquote() << preCaptureError;
      sendCaptureNotification(
          QStringLiteral("Screenshot failed: %1").arg(preCaptureError));
      return 1;
    }
    capture = std::move(preCaptureData);
    allMonitors = std::move(preAllMonitors);
    initialCursor = preInitialCursor;
    clientsJson = std::move(preClientsJson);
    startupTimingMark("focused monitor probed");
    startupTimingMark("monitor pixels captured");
  } else {
    if (!probeTargetMonitor(capture.monitor, allMonitors, error, true, 10000,
                            &initialCursor)) {
      qCritical().noquote() << error;
      sendCaptureNotification(QStringLiteral("Screenshot failed: %1").arg(error));
      return 1;
    }
    startupTimingMark("focused monitor probed");
    if (!instantFullscreenOutput)
      clientsJson = fetchClientsJson(5000);
    if (!captureMonitorPixels(capture.monitor, capture, !instantFullscreenOutput,
                              error,
                              clientsJson.isEmpty() ? nullptr : &clientsJson)) {
      qCritical().noquote() << error;
      sendCaptureNotification(QStringLiteral("Screenshot failed: %1").arg(error));
      return 1;
    }
    startupTimingMark("monitor pixels captured");
  }

  if (instantFullscreenOutput) {
    QString outputError;
    const QSize expectedSize(
        qRound(capture.previewSize.width() * capture.monitor.scale),
        qRound(capture.previewSize.height() * capture.monitor.scale));
    const QImage output = capture.monitor.scale <= 1.0 ||
                                  capture.source.size() == expectedSize
                              ? capture.source
                              : renderCapture(capture,
                                              QRectF(QPointF(), capture.previewSize), {},
                                              BackgroundStyle::None);
    if (!quickOutput(output, quickOutputMode, outputError, capture.previewSize)) {
      qCritical().noquote() << outputError;
      return 1;
    }
    return 0;
  }

  QScreen *targetScreen = QGuiApplication::primaryScreen();
  for (QScreen *screen : QGuiApplication::screens()) {
    if (screen->name() == capture.monitor.name) {
      targetScreen = screen;
      break;
    }
  }

  if (!editingImage) {
    qInfo().noquote() << QStringLiteral(
                             "Captured %1 workspace %2 with %3 selectable "
                             "windows")
                             .arg(capture.monitor.name)
                             .arg(capture.monitor.workspaceId)
                             .arg(capture.windows.size());
  }

  const QSize editingPreview = capture.previewSize;
  CaptureEditor editor(std::move(capture), captureMode, quickOutputMode,
                       restoredLog, nullptr, editorWindowMode && !editingImage);
  if (!editingImage) {
    editor.setOtherMonitors(allMonitors, clientsJson);
    editor.setInitialGlobalCursor(initialCursor);
  }
  editor.setPinDocument(std::move(pinDocument));
  if (reopenedRecent)
    editor.setEditingRecent(std::move(*reopenedRecent));
  startupTimingMark("CaptureEditor constructed");
  editor.setScreen(targetScreen);
  if (windowedEditorProcess && editingImage) {
    // An ordinary compositor window: the compositor manages it, and its own
    // float toggle works either way. The overlay chrome carries over
    // unchanged; only the surface role differs.
    editor.setWindowedPresentation(true);
    editor.setWindowedBackdropOpaque(
        loadEditorWindowBackdropOpaque(defaultConfigPath()));
    editor.setWindowTitle(
        filePath.isEmpty() ? QStringLiteral("Screenshot")
                           : QStringLiteral("Screenshot %1")
                                 .arg(QFileInfo(filePath).fileName()));
    // Size to the visible selection, not the pristine canvas: a handed-off
    // capture keeps its whole monitor underneath, but the window should hug
    // what is actually being annotated.
    const QSizeF selectionSize = editor.currentSelection().size();
    const QSize hugged =
        selectionSize.isEmpty() ? editingPreview : selectionSize.toSize();
    // The guide band's height depends on how wide the card may be, so
    // measure it at the width this window will have.
    const int legendHeight =
        hotkeyLegendAnchoredSize(editorHotkeyEntries(),
                                 std::max(392, hugged.width() + 100))
            .height();
    const QSize naturalSize =
        editorWindowSize(hugged, targetScreen->availableGeometry().size(),
                         legendHeight);
    // A hard floor clamps interactive floating resizes where the toolbar
    // still reads; a tiled window's compositor overrides the hint, and
    // that path is accepted as the tiled look.
    editor.setMinimumSize(640, 420);
    editor.resize(naturalSize);
    // Both rules registered before the window maps, so the compositor
    // floats, centers, and keeps it opaque from the first frame instead of
    // tiling briefly and popping out.
    const bool floatingWindow = loadEditorWindowFloating(defaultConfigPath());
    auto *rules = new QFutureWatcher<void>(&editor);
    QObject::connect(rules, &QFutureWatcher<void>::finished, &editor,
                     [&editor, rules, floatingWindow, naturalSize] {
      rules->deleteLater();
      editor.show();
      editor.setFocus(Qt::ActiveWindowFocusReason);
      if (!floatingWindow)
        return;
      auto *settle = new QTimer(&editor);
      settle->setInterval(50);
      settle->setSingleShot(true);
      auto *probe = new QFutureWatcher<bool>(&editor);
      QObject::connect(probe, &QFutureWatcher<bool>::finished, &editor,
                       [probe, settle, attempts = 0]() mutable {
        if (!probe->result() && ++attempts < 10)
          settle->start();
        else {
          settle->deleteLater();
          probe->deleteLater();
        }
      });
      const auto placementApplied = std::make_shared<bool>(false);
      QObject::connect(settle, &QTimer::timeout, &editor, [probe, naturalSize, placementApplied] {
        const qint64 pid = QCoreApplication::applicationPid();
        probe->setFuture(QtConcurrent::run([pid, naturalSize, placementApplied] {
          const QJsonArray clients = QJsonDocument::fromJson(
              hyprctlOutput({QStringLiteral("-j"), QStringLiteral("clients")})).array();
          for (const QJsonValue &value : clients) {
            const QJsonObject client = value.toObject();
            if (client.value(QStringLiteral("pid")).toInteger() != pid)
              continue;
            const bool floating = client.value(QStringLiteral("floating")).toBool();
            const QJsonArray size = client.value(QStringLiteral("size")).toArray();
            const bool sized = size.size() == 2 &&
                std::abs(size.at(0).toInt() - naturalSize.width()) <= 1 &&
                std::abs(size.at(1).toInt() - naturalSize.height()) <= 1;
            if (*placementApplied && floating && sized)
              return true;
            const QString selector = QStringLiteral("window = \"pid:%1\"").arg(pid);
            const auto dispatch = [](const QString &command) {
              return hyprctlOutput({QStringLiteral("dispatch"), command}).trimmed() == "ok";
            };
            if (!floating && !dispatch(QStringLiteral("hl.dsp.window.float({ %1 })").arg(selector)))
              return false;
            if (!dispatch(QStringLiteral("hl.dsp.window.resize({ x = %1, y = %2, relative = false, %3 })")
                              .arg(naturalSize.width()).arg(naturalSize.height()).arg(selector)) ||
                !dispatch(QStringLiteral("hl.dsp.window.center({ %1 })").arg(selector)))
              return false;
            *placementApplied = true;
            // A successful command precedes the compositor's state update.
            // Probe again rather than treating dispatch as confirmed placement.
            return false;
          }
          return false;
        }));
      });
      settle->start();
    });
    rules->setFuture(QtConcurrent::run([floatingWindow] {
      hyprctlOutput({QStringLiteral("eval"), editorFloatRuleScript(floatingWindow)});
      hyprctlOutput({QStringLiteral("eval"),
                     QStringLiteral("hl.window_rule({ name = \"omasnap-editor-opaque\", "
                                    "match = { class = \"^omasnap$\", title = \"^Screenshot( .+)?$\" }, opacity = 1 })")});
    }));
    const int result = application.exec();
    // The closed editor may still be retaining its recent document. A fresh
    // capture must not mistake that background save for an active overlay.
    editor.hide();
    finishSavingStateMarkers();
    instanceLock.unlock();
    return result;
  }
  LayerShellQt::Window *layerWindow =
      configureOverlayLayer(editor, targetScreen, true);
  if (!layerWindow) {
    qCritical() << "Could not create capture overlay layer";
    return 1;
  }
  editor.setLayerWindow(layerWindow);
  editor.syncRefreshRate(targetScreen);
  OverlayDismissal overlayDismissal(editor);
  startupTimingMark("layer surface configured");
  editor.show();
  editor.setFocus(Qt::ActiveWindowFocusReason);
  startupTimingMark("show requested; entering event loop");

  const int result = application.exec();
  editor.hide();
  finishSavingStateMarkers();
  instanceLock.unlock();
  return result;
}
