/** @fileoverview Tests Wayland capture transforms and object cleanup. */
#include "transform-smoke.hpp"

#include "capture.hpp"
#include "editor.hpp"
#include "overlay-layer.hpp"
#include "surface-capture-smoke.hpp"

#include <QApplication>
#include <QDir>
#include <QEnterEvent>
#include <QFile>
#include <QImage>
#include <QMouseEvent>
#include <QTemporaryDir>
#include <QVector>

#include <wayland-client-protocol.h>

namespace {
/** Writes an executable helper used to replace an external command. */
bool writeExecutable(const QString &path, const QByteArray &contents) {
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly) ||
      file.write(contents) != contents.size())
    return false;
  file.close();
  return QFile::setPermissions(path, QFileDevice::ReadOwner |
                                         QFileDevice::WriteOwner |
                                         QFileDevice::ExeOwner);
}

/** Creates a small image whose red channel stores easy-to-check values. */
QImage indexedImage(const QVector<QVector<int>> &rows) {
  QImage image(rows.constFirst().size(), rows.size(), QImage::Format_RGB32);
  for (int y = 0; y < rows.size(); ++y) {
    for (int x = 0; x < rows.at(y).size(); ++x)
      image.setPixelColor(x, y, QColor(rows.at(y).at(x), 0, 0));
  }
  return image;
}
} // namespace

bool runTransformSmoke(QString &error) {
  if (!runWaylandCleanupChecks()) {
    error =
        QStringLiteral("Wayland capture objects were not released in order");
    return false;
  }
  QTemporaryDir fakeCommands;
  if (!fakeCommands.isValid()) {
    error = QStringLiteral("Could not create transform-test directory");
    return false;
  }
  const QString fakeHyprctl =
      QDir(fakeCommands.path()).filePath(QStringLiteral("hyprctl"));
  const QByteArray hyprctlScript = QByteArrayLiteral(
      "#!/usr/bin/env bash\n"
      "set -euo pipefail\n"
      "if [[ \"${1:-}\" == \"monitors\" ]]; then\n"
      "  printf '[{\"focused\":true,\"scale\":1.0,\"width\":300,"
      "\"height\":200,\"transform\":%s,\"name\":\"TEST-ROTATED\","
      "\"x\":0,\"y\":0,\"activeWorkspace\":{\"id\":7}}]\\n' "
      "\"$OMASNAP_TEST_TRANSFORM\"\n"
      "else\n"
      "  printf '[{\"workspace\":{\"id\":7},\"at\":[0,0],\"size\":[100,100],"
      "\"title\":\"Test window\",\"stableId\":\"w1\"}]\\n'\n"
      "fi\n");
  if (!writeExecutable(fakeHyprctl, hyprctlScript)) {
    error = QStringLiteral("Could not create transform-test commands");
    return false;
  }
  QImage rotatedSource(300, 200, QImage::Format_RGB32);
  rotatedSource.fill(QColor(QStringLiteral("#123456")));
  const QString capturePath =
      QDir(fakeCommands.path()).filePath(QStringLiteral("source.png"));
  if (!rotatedSource.save(capturePath, "PNG")) {
    error = QStringLiteral("Could not create transform-test capture");
    return false;
  }

  const QByteArray originalPath = qgetenv("PATH");
  qputenv("PATH", fakeCommands.path().toUtf8() + ':' + originalPath);
  qputenv("OMASNAP_TEST_CAPTURE", capturePath.toUtf8());
  const auto restoreEnvironment = [&originalPath] {
    qputenv("PATH", originalPath);
    qunsetenv("OMASNAP_TEST_CAPTURE");
    qunsetenv("OMASNAP_TEST_TRANSFORM");
  };
  for (const int transform : {1, 3, 5, 7}) {
    qputenv("OMASNAP_TEST_TRANSFORM", QByteArray::number(transform));
    CaptureData rotatedCapture;
    if (!captureFocusedMonitor(rotatedCapture, true, error) ||
        rotatedCapture.monitor.geometry.size() != QSize(200, 300) ||
        rotatedCapture.previewSize != QSize(200, 300) ||
        rotatedCapture.windows.size() != 1) {
      if (error.isEmpty())
        error = QStringLiteral("Quarter-turn monitor geometry was not swapped");
      restoreEnvironment();
      return false;
    }
  }

  // Callers that never show the overlay skip window discovery entirely.
  qputenv("OMASNAP_TEST_TRANSFORM", QByteArrayLiteral("0"));
  CaptureData withoutWindows;
  if (!captureFocusedMonitor(withoutWindows, false, error) ||
      withoutWindows.source.size() != QSize(300, 200) ||
      withoutWindows.previewSize != QSize(300, 200) ||
      !withoutWindows.windows.isEmpty()) {
    if (error.isEmpty())
      error = QStringLiteral("Capture without window discovery was incorrect");
    restoreEnvironment();
    return false;
  }

  // Without a test capture, missing output-capture protocol must fail clearly.
  qunsetenv("OMASNAP_TEST_CAPTURE");
  CaptureData missingProtocol;
  QString protocolError;
  const bool captured =
      captureFocusedMonitor(missingProtocol, false, protocolError);
  if (captured || protocolError.isEmpty()) {
    error = QStringLiteral("Missing output capture did not report an error");
    restoreEnvironment();
    return false;
  }

  restoreEnvironment();

  const QImage upright = indexedImage({{1, 2}, {3, 4}, {5, 6}});
  const QVector<QPair<std::uint32_t, QImage>> transformedImages{
      {WL_OUTPUT_TRANSFORM_NORMAL, upright},
      {WL_OUTPUT_TRANSFORM_90, indexedImage({{2, 4, 6}, {1, 3, 5}})},
      {WL_OUTPUT_TRANSFORM_180, indexedImage({{6, 5}, {4, 3}, {2, 1}})},
      {WL_OUTPUT_TRANSFORM_270, indexedImage({{5, 3, 1}, {6, 4, 2}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED, indexedImage({{2, 1}, {4, 3}, {6, 5}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED_90, indexedImage({{1, 3, 5}, {2, 4, 6}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED_180, indexedImage({{5, 6}, {3, 4}, {1, 2}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED_270, indexedImage({{6, 4, 2}, {5, 3, 1}})},
  };
  for (const auto &[transform, transformed] : transformedImages) {
    if (normalizeWaylandCapture(transformed, transform) != upright) {
      error = QStringLiteral("Captured Wayland buffer was not upright");
      return false;
    }
  }

  // Multi-monitor pointer-following smoke: crossing from DP-3 (x=400..800) onto
  // HDMI-A-1 (x=0..400) via out-of-bounds motion (Hyprland 0.56.2) switches the
  // active capture to HDMI-A-1; crossing back via MonitorVeil::pointerMoved
  // (Hyprland 0.57+) switches back to DP-3. Also guards against Hyprland 0.56.2
  // double-offset wl_pointer.enter coordinates on non-zero-origin monitors.
  {
    const QByteArray savedHyprSig = qgetenv("HYPRLAND_INSTANCE_SIGNATURE");
    qunsetenv("HYPRLAND_INSTANCE_SIGNATURE");
    const auto restoreHyprSig = [&savedHyprSig] {
      if (!savedHyprSig.isEmpty())
        qputenv("HYPRLAND_INSTANCE_SIGNATURE", savedHyprSig);
    };

    CaptureData rightMon;
    rightMon.monitor.name = QStringLiteral("DP-3");
    rightMon.monitor.geometry = QRect(400, 0, 400, 300);
    rightMon.monitor.pixelSize = QSize(400, 300);
    rightMon.monitor.scale = 1.0;
    rightMon.previewSize = QSize(400, 300);
    rightMon.source = QImage(400, 300, QImage::Format_RGB32);
    rightMon.source.fill(QColor(QStringLiteral("#112233")));

    CaptureData leftMon;
    leftMon.monitor.name = QStringLiteral("HDMI-A-1");
    leftMon.monitor.geometry = QRect(0, 0, 400, 300);
    leftMon.monitor.pixelSize = QSize(400, 300);
    leftMon.monitor.scale = 1.0;
    leftMon.previewSize = QSize(400, 300);
    leftMon.source = QImage(400, 300, QImage::Format_RGB32);
    leftMon.source.fill(QColor(QStringLiteral("#cc4422")));

    CaptureEditor multi(rightMon, CaptureEditor::CaptureMode::Smart);
    multi.setSuppressSnapshots(true);
    multi.setInitialGlobalCursor(QPoint(550, 150));
    multi.resize(400, 300);
    multi.show();
    QApplication::processEvents();

    // Attach synthetic veils before painting so a bogus initial enter event
    // exercises retryMonitorMove() when veils finish painting.
    MonitorVeil *leftVeil = multi.addMonitorVeilForTest(leftMon);
    MonitorVeil *rightVeil = multi.addMonitorVeilForTest(rightMon);
    leftVeil->resize(400, 300);
    rightVeil->resize(400, 300);

    // Hyprland 0.56.2 can subtract a non-zero monitor origin twice on the
    // initial wl_pointer.enter, producing negative coordinates inside HDMI-A-1.
    // This must be ignored and must not jump off DP-3.
    QEnterEvent bogusEnter(QPointF(-250, 150), QPointF(150, 150),
                           QPointF(150, 150));
    QApplication::sendEvent(&multi, &bogusEnter);
    static_cast<void>(leftVeil->grab());
    static_cast<void>(rightVeil->grab());
    QApplication::processEvents();
    if (multi.captureData().monitor.name != QStringLiteral("DP-3")) {
      error = QStringLiteral("Bogus double-offset wl_pointer.enter caused "
                             "spurious jump to %1")
                  .arg(multi.captureData().monitor.name);
      multi.close();
      restoreHyprSig();
      return false;
    }

    // Hyprland 0.56.2 delivers negative local X when cursor moves left off DP-3.
    QMouseEvent crossLeft(QEvent::MouseMove, QPointF(-100, 150),
                          QPointF(300, 150), Qt::NoButton, Qt::NoButton,
                          Qt::NoModifier);
    QApplication::sendEvent(&multi, &crossLeft);
    QApplication::processEvents();
    if (multi.captureData().monitor.name != QStringLiteral("HDMI-A-1") ||
        multi.captureData().source.pixelColor(10, 10) !=
            QColor(QStringLiteral("#cc4422"))) {
      error = QStringLiteral("Overlay did not follow pointer onto HDMI-A-1 "
                             "(active=%1)")
                  .arg(multi.captureData().monitor.name);
      multi.close();
      restoreHyprSig();
      return false;
    }

    // Hyprland 0.57+ delivers pointer motion directly to the destination veil.
    QMouseEvent crossRight(QEvent::MouseMove, QPointF(120, 140),
                           QPointF(520, 140), Qt::NoButton, Qt::NoButton,
                           Qt::NoModifier);
    QApplication::sendEvent(rightVeil, &crossRight);
    QApplication::processEvents();
    if (multi.captureData().monitor.name != QStringLiteral("DP-3") ||
        multi.captureData().source.pixelColor(10, 10) !=
            QColor(QStringLiteral("#112233"))) {
      error = QStringLiteral("Overlay did not follow veil pointer back to DP-3 "
                             "(active=%1)")
                  .arg(multi.captureData().monitor.name);
      multi.close();
      restoreHyprSig();
      return false;
    }
    multi.close();
    restoreHyprSig();
  }
  return true;
}
