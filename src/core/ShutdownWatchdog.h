// ShutdownWatchdog.h — a last-resort guarantee that a requested quit always
// terminates the process.
//
// Why: teardown of GStreamer / a wedged GPU driver / a blocked worker thread,
// OR a quit() that never propagates because a nested modal event loop is
// running, can leave talq.exe alive after the user asked it to quit. A
// lingering process blocks Quit AND locks the program files so an auto-update
// can't replace them (field 2026-06-18: "I have to kill the process manually" +
// "the upgrade doesn't finish").
//
// Arm this at the moment quit is REQUESTED (tray Quit, auto-update relaunch,
// test hook) — NOT in aboutToQuit, which only fires once quit() has already
// propagated. The detached thread runs independently of the Qt event loop and
// every destructor, so it fires no matter where the shutdown wedges. A normal,
// timely exit terminates the process (and this thread with it) before the grace
// window elapses, so it never trips in the common case.
#pragma once

#include <atomic>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <QtGlobal>
#include <QApplication>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QWidget>
#include "TalqLog.h"

namespace talq {

inline std::atomic<bool> g_shutdownWatchdogArmed{false};

// Set once aboutToQuit has fired, i.e. quit() really propagated.
inline std::atomic<bool> g_aboutToQuitSeen{false};

// quit() is a REQUEST: Qt asks every top-level window to close, and one whose
// closeEvent() ignores the close (close-to-tray, a call window during a call)
// cancels the quit, so aboutToQuit never comes. A short while after the request,
// if aboutToQuit has still not fired, name what is keeping the event loop going.
// (If this line is missing while the grace window then elapses, the GUI thread
// itself is blocked.)
inline void logShutdownStall()
{
    if (g_aboutToQuitSeen.load())
        return;
    QStringList open;
    for (QWidget *w : QApplication::topLevelWidgets()) {
        if (w->isVisible() || w->isMinimized())
            open << QStringLiteral("%1%2").arg(QLatin1String(w->metaObject()->className()),
                                               w->isMinimized() ? QStringLiteral(" (minimized)")
                                                                : QString());
    }
    const QWidget *modal = QApplication::activeModalWidget();
    qWarning().noquote() << "[SHUTDOWN] 2 s after the quit request aboutToQuit has not fired; open windows:"
                         << (open.isEmpty() ? QStringLiteral("none") : open.join(QStringLiteral(", ")))
                         << "; modal:"
                         << (modal ? QString::fromLatin1(modal->metaObject()->className())
                                   : QStringLiteral("none"));
    TalqLog::syncToDisk();
}

// Idempotent — first caller wins, later calls are no-ops.
inline void armShutdownWatchdog(int graceSeconds = 6)
{
    bool expected = false;
    if (!g_shutdownWatchdogArmed.compare_exchange_strong(expected, true))
        return;
    qWarning() << "[SHUTDOWN] quit requested — force-exit watchdog armed ("
               << graceSeconds << "s grace)";
    TalqLog::syncToDisk();
    if (QCoreApplication::instance() && QThread::currentThread() == QCoreApplication::instance()->thread())
        QTimer::singleShot(2000, QCoreApplication::instance(), []() { logShutdownStall(); });
    std::thread([graceSeconds]() {
        std::this_thread::sleep_for(std::chrono::seconds(graceSeconds));
        qWarning() << "[SHUTDOWN] grace window elapsed — force-exiting "
                      "(shutdown wedged; see the last [SHUTDOWN] line)";
        TalqLog::syncToDisk();
        std::_Exit(0);
    }).detach();
}

} // namespace talq
