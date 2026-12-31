#include <QApplication>
#include <QIcon>
#include <QRegularExpression>
#include <cerrno>
#include <QSharedMemory>
#include <QLocalServer>
#include <QLocalSocket>
#include <QScreen>
#include <QRadialGradient>
#include <QPainter>
#include <QSplashScreen>
#include <QStandardPaths>
#include <QSettings>
#include "core/Version.h"
#include "ui/SplashArt.h"
#include "core/GeoLocation.h"
#include "ui/InterfaceZoom.h"
#include <QTimer>
#include <QThread>
#include <QEventLoop>
#include <QSslSocket>
#include <QSslConfiguration>
#include <thread>
#include <chrono>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QTime>
#include <QtConcurrent>
#include <QElapsedTimer>
#include <cmath>
#include <QPointer>
#include <csignal>
#include <cstdlib>
#include <exception>

#ifdef Q_OS_WIN
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <dwmapi.h>
#include <dbghelp.h>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "dbghelp.lib")
#include "core/CrashDumpFlags.h"
#endif

// Crash backstop. A native fault (access violation, etc.) would otherwise
// make TalQ vanish silently with no trace — unacceptable for a comms app.
// This last-resort filter writes a minidump + a marker line next to the
// log so EVERY crash is diagnosable, then lets the process terminate
// (cleanly, with evidence) instead of disappearing. It is the safety net
// BEHIND the real fix: every foreseeable media failure is made non-fatal
// at its source so we never reach here in normal operation.
#ifdef Q_OS_WIN
namespace {
wchar_t g_crashDumpPath[MAX_PATH] = L"";

// Writing a dump from inside the crashed process can wait for ever: it stops the
// other threads, and one of them may hold a lock it needs (a library being loaded,
// the heap). The window then hung for ten minutes instead of closing (2026-12-17).
// This thread ends the process when the dump takes too long. It is started with the
// crash handler, because a new thread cannot start while the loader lock is held, and
// the dump leaves it out, because a thread in the dump is stopped with the others.
constexpr DWORD kCrashDumpMaxMs = 15000;
HANDLE g_crashSeen = nullptr;
DWORD  g_crashWatchdogId = 0;

DWORD WINAPI talqCrashWatchdog(LPVOID)
{
    if (WaitForSingleObject(g_crashSeen, INFINITE) != WAIT_OBJECT_0) return 0;
    Sleep(kCrashDumpMaxMs);
    TerminateProcess(GetCurrentProcess(), 0xC0000005);
    return 0;
}

void talqArmCrashWatchdog()
{
    g_crashSeen = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_crashSeen) return;
    if (HANDLE t = CreateThread(nullptr, 64 * 1024, talqCrashWatchdog, nullptr,
                                STACK_SIZE_PARAM_IS_A_RESERVATION, &g_crashWatchdogId))
        CloseHandle(t);
}

BOOL CALLBACK talqDumpCallback(PVOID, PMINIDUMP_CALLBACK_INPUT in, PMINIDUMP_CALLBACK_OUTPUT)
{
    return !(in->CallbackType == IncludeThreadCallback
             && in->IncludeThread.ThreadId == g_crashWatchdogId);
}

// Shared dump writer. `info` is non-null only for the SEH path; abort()
// and std::terminate have no exception record (pass nullptr).
void talqWriteMiniDump(EXCEPTION_POINTERS *info)
{
    if (g_crashSeen) SetEvent(g_crashSeen);
    if (!g_crashDumpPath[0]) return;
    HANDLE f = CreateFileW(g_crashDumpPath, GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = GetCurrentThreadId();
    mei.ExceptionPointers = info;
    mei.ClientPointers = FALSE;
    // Stacks, contexts, modules and thread info only. The old
    // MiniDumpWithIndirectlyReferencedMemory copied heap pages referenced from
    // stacks, and a shared 2026-09-16 dump carried the user's app password,
    // session cookies and TURN credentials that way (core/CrashDumpFlags.h).
    MINIDUMP_CALLBACK_INFORMATION callback{};
    callback.CallbackRoutine = talqDumpCallback;
    const BOOL written = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                                           kTalqMiniDumpType,
                                           info ? &mei : nullptr, nullptr, &callback);
    CloseHandle(f);
    fprintf(stderr, written ? "[TalQ FATAL] minidump written\n"
                            : "[TalQ FATAL] minidump write FAILED\n");
    fflush(stderr);
}

LONG WINAPI talqCrashFilter(EXCEPTION_POINTERS *info)
{
    // stderr is freopen'd to the log file; record the crash there first so
    // it survives even if minidump writing fails.
    fprintf(stderr,
            "\n[TalQ FATAL] unhandled exception 0x%08lX at %p — writing dump\n",
            info ? info->ExceptionRecord->ExceptionCode : 0,
            info ? (void*)info->ExceptionRecord->ExceptionAddress : nullptr);
    fflush(stderr);
    talqWriteMiniDump(info);
    return EXCEPTION_EXECUTE_HANDLER;  // terminate with evidence, not silently
}

// SetUnhandledExceptionFilter does NOT catch abort() (SIGABRT). GLib fatal
// logs (g_error, a failed g_assert, a critical or recursion GLib treats as
// fatal) and a plugin that panics or aborts all terminate via abort(), which
// would otherwise vanish with no dump. This backstop catches that class too.
// The banner names the class, not a guess: the last log lines say which.
extern "C" void talqAbortHandler(int)
{
    fprintf(stderr, "\n[TalQ FATAL] abort()/SIGABRT — a GLib fatal log or assertion "
                     "(see the lines above), g_error, or a plugin panic. Writing dump.\n");
    fflush(stderr);
    talqWriteMiniDump(nullptr);
    signal(SIGABRT, SIG_DFL);
    _exit(134);  // 128 + SIGABRT, with evidence
}

void talqTerminateHandler()
{
    fprintf(stderr, "\n[TalQ FATAL] std::terminate (unhandled C++ exception). "
                     "Writing dump.\n");
    fflush(stderr);
    talqWriteMiniDump(nullptr);
    _exit(134);
}
} // namespace
#endif

namespace {
// The start-up splash with a little life in it: a short voice waveform under
// the version that breathes while TalQ gets ready (Kalin, 2026-12-11). Its bars
// have the voice card's shape and colour, so it reads as TalQ's own.
//
// The GUI thread is busy during start-up: it only pumps events in the device
// warm-up loop (about every 70 ms) and is blocked by the font warm-up and the
// main window's construction. So the bars are placed from the time elapsed,
// not counted in frames: a late repaint lands on the right shape and never
// costs the start-up anything. With Windows' "Animation effects" turned off
// the bars stand still.
class AnimatedSplash : public QSplashScreen
{
public:
    explicit AnimatedSplash(const QPixmap &canvas)
        : QSplashScreen(canvas)
    {
        // The status line at the foot: small, it stands over the picture.
        QFont small = font();
        small.setPixelSize(10);
        setFont(small);
        bool animate = true;
#ifdef Q_OS_WIN
        BOOL on = TRUE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0))
            animate = on != FALSE;
#endif
        m_clock.start();
        if (animate) {
            m_tick = new QTimer(this);
            m_tick->setInterval(33);
            connect(m_tick, &QTimer::timeout, this, [this]() { QWidget::repaint(m_wave.toAlignedRect()); });
            m_tick->start();
        }
    }

    // Where the bars go: the canvas's own coordinates (380 x 280).
    static constexpr int kBars = 9;
    static constexpr qreal kBarW = 3.0, kGap = 4.0, kMaxH = 16.0;

protected:
    // finish() hides the splash for good: stop waking the GUI thread for it.
    void hideEvent(QHideEvent *e) override
    {
        if (m_tick) m_tick->stop();
        QSplashScreen::hideEvent(e);
    }

    // Qt hides a splash that is clicked; during a long first start that looks like a dead program.
    void mousePressEvent(QMouseEvent *) override {}

    void drawContents(QPainter *p) override
    {
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        const qreal t = m_tick && m_tick->isActive() ? m_clock.elapsed() / 1000.0 : 0.0;
        // A release line may have two figures of its own there instead of the waveform.
        const bool pair = talq::drawSplashPair(*p, t);
        p->setPen(Qt::NoPen);
        const qreal total = kBars * kBarW + (kBars - 1) * kGap;
        const qreal x0 = (380.0 - total) / 2.0, cy = 250.0;
        for (int i = 0; !pair && i < kBars; ++i) {
            // A slow wave travelling left to right (one pass in about 1.4 s),
            // highest in the middle so the row keeps the shape of a voice.
            const qreal phase = t * 4.5 - i * 0.7;
            const qreal envelope = 0.45 + 0.55 * std::sin(3.14159265358979 * (i + 0.5) / kBars);
            const qreal amp = 0.25 + 0.75 * envelope * (0.5 + 0.5 * std::sin(phase));
            const qreal h = qMax(kBarW, kMaxH * amp);
            QColor c(0xe4, 0xe0, 0xda);
            c.setAlphaF(0.35 + 0.5 * amp);
            p->setBrush(c);
            p->drawRoundedRect(QRectF(x0 + i * (kBarW + kGap), cy - h / 2.0, kBarW, h),
                               kBarW / 2.0, kBarW / 2.0);
        }
        // The status line stands on whatever the picture has at its foot, snow too: a dark
        // pill behind it keeps it readable.
        if (!message().isEmpty()) {
            const QFontMetricsF fm(font());
            const QRectF pill(0, 0, fm.horizontalAdvance(message()) + 18.0, fm.height() + 4.0);
            p->setBrush(QColor(0x08, 0x16, 0x38, 170));
            p->drawRoundedRect(pill.translated((width() - pill.width()) / 2.0,
                                               height() - 5.0 - fm.height() - 2.0),
                               pill.height() / 2.0, pill.height() / 2.0);
        }
        p->restore();
        QSplashScreen::drawContents(p);   // the status line ("Starting TalQ…")
    }

private:
    QElapsedTimer m_clock;
    QTimer *m_tick = nullptr;
    // The moving part's box, under the version: the waveform, or the two figures.
    const QRectF m_wave{0, 218, 380, 42};
};
} // namespace

#include "core/Accounts.h"
#include "core/ApiClient.h"
#include "core/AuthManager.h"
#include "core/BackgroundAccounts.h"
#include "core/DebugLogSender.h"
#include "core/MessageCache.h"
#include "core/OutboxStore.h"
#include "core/NotificationManager.h"
#include "core/ToastGatePolicy.h"
#include "core/ChatSoundLogic.h"
#include <memory>
#include "core/PushClient.h"
#include "core/EntryController.h"
#include "core/SignalingClient.h"
#include "models/ConversationListModel.h"
#include "models/MessageListModel.h"
#include "models/ThreadListModel.h"
#include "models/TopicSeenSync.h"
#include "core/MediaDeviceManager.h"
#include "core/CallManager.h"
#include "core/CameraExposurePriority.h"
#include "core/UserStatusManager.h"
#include "core/DebugMonitor.h"
#include "core/HangWatch.h"
#include "core/AppSettings.h"
#include "core/MediaRegistry.h"
#include "core/EmojiData.h"
#include "core/TalqLog.h"
#include "core/ShutdownWatchdog.h"
#include "core/TempFileLogic.h"
#include "core/LogArchive.h"
#include "core/UpdateLog.h"
#include "ui/MainWindow.h"
#include "core/CtiService.h"
#include "ui/NotificationPopup.h"
#include "ui/NotificationStack.h"
#include "ui/IncomingCallCard.h"
#include "painter/ChatPainter.h"
#include "painter/SidebarPainter.h"
#include "painter/PainterTheme.h"
#include "painter/BodyHtml.h"
#include <QFontDatabase>
#include <QFontMetrics>
#include <QFont>
#include <QMessageBox>
#include <gst/gst.h>
#include <cstring>
#include <string_view>
#include "core/GLibLogWriter.h"      // D1 — GLib log writer without the Win32 handler race
#include "core/GstLogFunction.h"     // D11 — redacted GStreamer debug output
#include "core/LogRedaction.h"
#include "core/LogSink.h"
#include "core/VideoEncoderUtil.h"   // B1/B4 — software-decode latch + HW-decoder demotion
#include "core/HwEncoderProbe.h"     // #74 — cached out-of-process HW-encoder probe
#ifdef TALQ_SELFTEST
#include "core/CallSelfTest.h"       // hidden headless CallManager self-test (--selftest-call)
#endif
#include "core/InstanceProfile.h"   // side-by-side test builds
#include "core/Organisation.h"
#include "core/Takeover.h"
#include <QNetworkAccessManager>

// B4 (0.60.2 — REMOVED, it was a FALSE POSITIVE that crippled hardware decode).
//
// This used to latch talqHwDecodeFaultDetected() whenever GStreamer logged a WARNING
// from gst_d3d11_device_get_video_device_handle ("D3D11 call failed: 0x80004002, No
// such interface supported" = E_NOINTERFACE). That was wrong, and it was actively
// harmful. Proven by experiment on 2026-07-13 (Kalin's RTX 3070 + Intel UHD laptop,
// GStreamer 1.28.1, real gst-launch pipelines):
//
//   * The d3d11 plugin ENUMERATES EVERY ADAPTER at plugin_init and registers a decoder
//     per adapter, GATED on this very QueryInterface succeeding. A WARP / "Microsoft
//     Basic Display" / virtual-display adapter has no ID3D11VideoDevice, so the QI
//     returns E_NOINTERFACE, GStreamer logs this warning ONCE, skips that adapter, and
//     binds the decoder to a real GPU. Microsoft documents E_NOINTERFACE as the
//     EXPECTED result for WARP/Basic-Display adapters. The warning is a normal probe
//     result on almost any Windows box — NOT a decode failure.
//   * Measured: with the warning present, d3d11h264dec still decoded 120/120 frames
//     (exit 0), bound to adapter=0, vendor-id=4318 (NVIDIA), "GeForce RTX 3070".
//     The Intel adapter's decoder (d3d11h264device1dec) decoded 120/120 too.
//   * The "Invalid frame num N, maybe frame drop" flood that accompanied it is NOT a
//     decoder fault either — it is upstream FRAME LOSS. Injecting 20% packet loss
//     reproduced the flood identically on d3d11 AND on NVDEC (33 warnings each), and
//     BOTH kept decoding to EOS. Only software avdec_h264 hides it, because libav does
//     its own concealment.
//
// Net effect of the old probe: a benign warning + ordinary packet loss ("concealment")
// made CallManager demote the whole session to SOFTWARE decode. Software-decoding a
// peer's 1080p stream then burned enough CPU that the receive-load governor collapsed
// receive quality to lyr0/fps15 — i.e. TalQ crippled itself on a false positive.
// Field 2026-07-13: it fired on BOTH endpoints of a 2-party call and is the likely
// cause of the long-standing "TalQ is bad on Intel-only boxes" reports.
//
// A GENUINE hardware-decoder failure still demotes: it arrives as a hard decoder BUS
// ERROR, which CallManager already handles (that path is trustworthy enough to persist
// across launches). We no longer guess from log warnings.


int main(int argc, char *argv[])
{
    // D1 (2026-09-16 call crash) — replace GLib's default log writer FIRST.
    // The default one races on a process-global CRT handler when two threads
    // log at once and turns that into a fatal MessageBox + abort (reproduced in
    // tests/glib_log_race_test.cpp). GLib accepts one writer per process and it
    // must be set before any GLib/GStreamer thread exists, so: here, before the
    // probe branch too (the probe child runs real pipelines).
    TalqGLibLog::install();

    // A side-by-side test build keeps all of HKCU in its own sandbox (core/InstanceProfile.h).
    // First, before anything below reads a setting.
    if (!talq::profile::enterSideBySideHive()) {
        std::fputs("side-by-side: could not redirect HKEY_CURRENT_USER -- refusing to touch the real settings\n", stderr);
        return 65;
    }

    // #74 — hidden hardware-encoder probe entry point. When launched with
    // --probe-hwcodec this process is a short-lived CHILD spawned by a running
    // TalQ: it instantiates each hardware H.264 encoder in a real 720p pipeline,
    // records which reach PLAYING, caches the verdict by GPU signature, and exits.
    // It MUST run before all normal startup (single-instance guard, log archive/
    // truncate, splash, GUI): it is not a UI process and must never disturb the
    // primary instance's live log or single-instance lock.
    for (int i = 1; i < argc; ++i) {
        if (QByteArray(argv[i]) == "--probe-hwcodec")
            return talqRunHwEncoderProbe(argc, argv);
    }

    // Scan argv manually (before QApplication/gst_init) so verbose logging
    // is active during startup, including gst_init plugin-scan output.
    bool debugRequested = false;
    for (int i = 1; i < argc; ++i) {
        QByteArray a(argv[i]);
        if (a == "--debug" || a == "-d") { debugRequested = true; break; }
    }
    // Logging is ALWAYS on (release included): a comms app that can die
    // mid-call must never do so without a log + minidump next to it. The
    // FILE-LEVEL log + crash backstop are unconditional. What's tunable is:
    //   (a) `g_verbose` — captures qDebug app diagnostics. DEFAULT ON
    //       (user-stated 2026-05-23: "debug log must be always enabled");
    //       Settings → Diagnostics → "Detailed logging" can opt OUT.
    //   (b) heavy GST tracing (GST_DEBUG=2 + per-element categories) — still
    //       opt-IN via `--debug` because it floods the log and costs perf.
    bool detailedLogging = true;
    {
        QSettings s("TalQ", "TalQ");
        s.beginGroup("Diagnostics");
        detailedLogging = s.value("detailedLogging", true).toBool();
        s.endGroup();
    }
    bool verbose = detailedLogging || debugRequested;
#ifdef QT_DEBUG
    verbose = true;
#endif
    if (verbose) TalqLog::g_verbose = true;

    // Set GStreamer plugin path relative to the exe (before gst_init)
    {
        std::string exePath(argv[0]);
        auto lastSlash = exePath.find_last_of("\\/");
        std::string appDir = (lastSlash != std::string::npos) ? exePath.substr(0, lastSlash) : ".";
        std::string gstPath = appDir + "/gst-plugins";
        qputenv("GST_PLUGIN_PATH", QByteArray::fromStdString(gstPath));
        // Point at the deployed out-of-process plugin scanner. Without it
        // GStreamer logs "Couldn't create helper process" and falls back to
        // scanning EVERY plugin in-process, which balloons the main process by
        // ~450 MB on each launch (field: ~780 MB peak) and doesn't cache the
        // registry cleanly, so it re-scans every time. With the scanner present
        // GStreamer scans out-of-process and caches the registry — fast, lean
        // startups. The scanner is deployed next to talq.exe by the build/deploy
        // scripts.
        std::string scanner = appDir + "/gst-plugin-scanner.exe";
        qputenv("GST_PLUGIN_SCANNER", QByteArray::fromStdString(scanner));
        talq::useOwnMediaRegistry();
    }

    // Hidden headless CallManager self-test (core/CallSelfTest.h). Like the probe
    // above it must run BEFORE the single-instance detection, the log archive and
    // QApplication: it opens its own log, never takes the instance lock, and
    // never touches a running TalQ's window or writes its settings. It sits after the
    // plugin-path block because it needs GStreamer to find the deployed plugins.
    for (int i = 1; i < argc; ++i) {
        if (QByteArray(argv[i]) == "--selftest-call") {
#ifdef TALQ_SELFTEST
            return talqRunCallSelfTest(argc, argv);
#else
            // Not built into this binary (release builds never have it; see
            // TALQ_SELFTEST in CMakeLists.txt). Answer here instead of falling
            // through: a fall-through would start a full TalQ or, with one already
            // running, forward to it and raise its window.
            std::fputs("--selftest-call: not built into this talq.exe "
                       "(configure with -DTALQ_SELFTEST=ON)\n", stderr);
            return 64;
#endif
        }
    }

    // Single-instance detection — MUST run before any logging side effects.
    // The log setup below archives + truncates (freopen "w") the shared
    // talq_debug.log. A *second* launch (e.g. clicking the taskbar icon while
    // TalQ is already running) used to do that too and only THEN discover it
    // should exit — corrupting the PRIMARY's in-progress log: the primary keeps
    // writing at its old file offset, so the truncated file is re-extended with
    // a multi-MB NUL gap that destroys an active call's diagnostics. So decide
    // primary-vs-secondary HERE; only the primary owns (archives/truncates) the
    // log file. The secondary still signals the primary to surface its window,
    // but later — after QApplication exists (QLocalSocket needs it) — at the
    // guard below. The lock must outlive the whole run, so it is declared in
    // main()'s scope.
    QSharedMemory singleInstance(talq::profile::singleInstanceLock());
    singleInstance.attach();
    singleInstance.detach();
    const bool isPrimary = singleInstance.create(1);

    QString logPath;
    {
        qputenv("QT_FORCE_STDERR_LOGGING", "1");
        // Heavy GStreamer tracing is the floody one (per-element categories at
        // level 4-6) — keep it OPT-IN via `--debug` / QT_DEBUG, even when
        // detailedLogging is on. Detailed-logging-on alone gives full app
        // qDebug + GST_DEBUG=2 (info), which is enough to diagnose negotiation
        // failures / screen-share start issues without a log-size explosion.
        const bool heavyGst = debugRequested;
#ifdef QT_DEBUG
        const bool heavyGstQtDebug = true;
#else
        const bool heavyGstQtDebug = false;
#endif
        if (heavyGst || heavyGstQtDebug) {
            qputenv("GST_DEBUG",
                    "2,mfvideosrc:6,ksvideosrc:6,videoconvert:5,"
                    "capsfilter:5,GST_CAPS:5,GST_PADS:4,webrtcsrc:5,webrtcbin:4");
        } else if (verbose) {
            // Detailed (default): info-level GST + app qDebug, lean enough to
            // run continuously yet rich enough to diagnose a screen-share or
            // call failure from the log alone.
            qputenv("GST_DEBUG", "2");
        } else {
            // User opted out (Settings → Diagnostics → off): ERR/WARN only.
            qputenv("GST_DEBUG", "1");
        }
        // TALQ_GST_DEBUG=<spec> hands a GStreamer debug spec through unchanged. The block above
        // OVERWRITES any GST_DEBUG the caller set, so a category such as webrtcdsp:5 (the
        // echo probe's "latency of .. and delay of .." line) could never be switched on in the
        // app. A diagnosis aid for one machine; unset, behaviour is exactly as before.
        if (qEnvironmentVariableIsSet("TALQ_GST_DEBUG"))
            qputenv("GST_DEBUG", qgetenv("TALQ_GST_DEBUG"));
        logPath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                  + (talq::profile::kSideBySide ? "/TalQ-SideBySide" : "") + "/talq_debug.log";
        QDir().mkpath(QFileInfo(logPath).absolutePath());
        // Publish the resolved path so Settings can offer "Save a copy" / "Open
        // log folder" without recomputing it (this runs before the app/org name
        // is set, so the path differs from a naive AppDataLocation lookup).
        TalqLog::g_logPath = logPath;
        // Preserve previous sessions' logs before this one truncates the live
        // file. A crash usually takes the app down without a clean diagnosis,
        // and the old "w" truncate destroyed the crashed session's log on the
        // next launch (e.g. the callee hang-up freeze). A single ".prev" wasn't
        // enough — a SECOND restart would purge it. So ARCHIVE each previous
        // session under a timestamped name (never overwritten by later
        // restarts) and keep the most recent N. The live log stays at the fixed
        // talq_debug.log name (the crash backstop + in-app viewer read it).
        // PRIMARY-only: a secondary instance must never archive/truncate the
        // primary's live log (see the single-instance note above).
        // When the live log is held open by another process (the installer of
        // an automatic update inherits it), the rename fails and the log is
        // COPIED instead (LogArchive.h); what happened is said in the new log
        // and in talq_update.log, which is never truncated (UpdateLog.h).
        QString archiveNote;
        if (isPrimary) {
            const talq::logarchive::Result archived = talq::logarchive::archivePrevious(logPath);
            archiveNote = talq::logarchive::describe(archived);
            // Keep the most recent N sessions.
            constexpr int kKeepSessions = 12;
            talq::logarchive::pruneArchives(logPath, kKeepSessions);
            talq::updatelog::g_path = talq::updatelog::pathBeside(logPath);
            talq::updatelog::g_version = QString::fromLatin1(talq::appVersion());
            talq::updatelog::note(QStringLiteral("TalQ started; previous log: ")
                                  + talq::logarchive::summary(archived));
        }
        // Redirect C stderr so GStreamer / any fprintf output is captured
        // (Release builds have no attached console). If freopen fails, stderr
        // is now closed per POSIX — skip installing our handler so subsequent
        // writes don't go to a dead FD, and let Qt's default handler remain.
        // A secondary instance must NOT open (truncate) the shared log file.
        FILE *fp = isPrimary ? freopen(logPath.toUtf8().constData(), "w", stderr)
                             : nullptr;
        if (fp) {
            qInstallMessageHandler([](QtMsgType t, const QMessageLogContext &, const QString &msg) {
                // Non-verbose: drop qDebug() noise, keep info/warn/critical
                // so the always-on log stays lean but still diagnostic.
                if (!TalqLog::g_verbose && t == QtDebugMsg) return;
                const QByteArray line = (QTime::currentTime().toString("HH:mm:ss.zzz") + " " + msg + "\n").toUtf8();
                // D11: mask URI userinfo / Authorization values on EVERY line —
                // per-call-site masking missed third-party output. The shared
                // sink serialises this with the GLib and GStreamer writers.
                const std::string safe = LogRedaction::redact(
                    std::string_view(line.constData(), static_cast<size_t>(line.size())));
                TalqLogSink::writeLine(safe.data(), safe.size());
                // A warning/error is often the last thing logged before a hard
                // freeze (e.g. a camera/encoder fault on the weak-iGPU box). flush
                // alone only reaches the OS cache, which a power-reset loses — so
                // force these lines to physical disk so the freeze precursor
                // actually survives. (Periodic 2s sync handles the steady state.)
                if (t == QtFatalMsg)
                    TalqLog::syncToDisk();           // last line before abort — always
                else if (t == QtWarningMsg || t == QtCriticalMsg)
                    TalqLog::syncToDiskThrottled();  // rate-limited against a warning burst
            });
            // Disk logging is now live — allow syncToDisk()/syncToDiskThrottled()
            // to actually _commit (they no-op until this is set, so a logless
            // primary / secondary never flushes a closed handle).
            TalqLog::g_diskLogActive = true;
            // Physical-disk flushing runs on a dedicated background thread so a
            // slow FlushFileBuffers never stalls the GUI thread (the Settings-
            // open freeze). Callers only requestSync(); this thread performs it.
            TalqLog::startBackgroundFlusher();
#ifdef Q_OS_WIN
            // Crash backstop — ALWAYS armed (release included): a native
            // fault / abort / Rust panic now leaves a minidump next to the
            // log instead of TalQ vanishing without a trace.
            {
                // Strip only the trailing extension. replace(".log") also hit
                // the profile folder (C:/Users/sales.logistics -> salesistics), so the
                // dump pointed into a directory that does not exist.
                QString dump = logPath;
                if (dump.endsWith(QLatin1String(".log")))
                    dump.chop(4);
                dump += QStringLiteral(".crash.dmp");
                const std::wstring w = dump.toStdWString();
                // A dump left by a build before 2026-09-16 copied heap pages:
                // the shared one held the app password, session cookies and
                // TURN credentials, and "Open log folder" offers it to anyone
                // asked for logs. Delete it once. A kTalqMiniDumpType dump (the
                // last crash of this build) is kept for the report.
                if (talqDumpCopiesHeap(w.c_str())) {
                    if (DeleteFileW(w.c_str()))
                        qInfo().noquote() << "[TalQ] deleted a crash dump from an older build"
                                             " (it held heap memory, which can include credentials)";
                    else
                        qWarning().noquote() << "[TalQ] could not delete an older build's crash dump"
                                                " (it can hold credentials; delete it before sharing"
                                                " the log folder), error" << GetLastError();
                }
                wcsncpy(g_crashDumpPath, w.c_str(), MAX_PATH - 1);
                talqArmCrashWatchdog();
                SetUnhandledExceptionFilter(talqCrashFilter);
                // abort()/SIGABRT and unhandled C++ exceptions bypass the
                // SEH filter. A Rust panic in gstrswebrtc or a GLib
                // assertion takes this path — capture it too.
                signal(SIGABRT, talqAbortHandler);
                std::set_terminate(talqTerminateHandler);
            }
#endif
            qInfo().noquote() << "[TalQ]"
                              << (verbose ? (debugRequested ? "verbose (heavy GST trace)" : "detailed")
                                          : "minimal (Settings opted out)")
                              << "logging enabled; log at" << logPath;
            if (!archiveNote.isEmpty())
                qWarning().noquote() << "[TalQ] Log:" << archiveNote;
        } else if (isPrimary) {
            // PRIMARY-only: fp==nullptr here means freopen genuinely FAILED.
            // (A secondary instance has fp==nullptr by design — it skipped
            // freopen — so it must NOT take this error path / show the modal.)
            const int savedErrno = errno;
#ifdef Q_OS_WIN
            // Only nag with a modal if the user explicitly asked for
            // --debug; a normal run continues silently without a log.
            if (debugRequested) {
                const QString msg = QStringLiteral(
                    "TalQ couldn't open the log at:\n\n%1\n\nerrno=%2.\n\n"
                    "This usually means AppData is on an unreachable network "
                    "share, or antivirus/policy is blocking writes. The app "
                    "will continue without a log file.").arg(logPath).arg(savedErrno);
                MessageBoxW(nullptr,
                    reinterpret_cast<const wchar_t*>(msg.utf16()),
                    L"TalQ — diagnostic log setup failed",
                    MB_OK | MB_ICONWARNING);
            }
#endif
            logPath.clear();
        }
    }

    // D11 — GStreamer's default log function wrote element messages verbatim,
    // including webrtcnice's "Could not set TURN server turn://user:pass@host".
    // Swap it for the redacting one BEFORE gst_init (that is what stops init
    // adding the default). Same line layout; GST_DEBUG above still sets levels.
    TalqGstLog::install();

    // 0.62.3 — ONE-TIME video quality-defaults migration.
    //
    // 0.62.2 lowered the screen-share default to 1080p and confirmed the camera
    // default at 720p. But a QSettings default only reaches users who never
    // stored a value, and anyone who had ever touched the quality dropdown had
    // one — so the people who reported the problem were exactly the people the
    // fix could not reach. The maintainer's own machine still held
    // screenShareQuality=3 (Native/4K) and maxSendHeight=1080, which is precisely
    // why a 2K share smeared while scrolling and an HD call wobbled.
    //
    // Reset both ONCE, then never again: the flag means a user who deliberately
    // re-picks a high value keeps it forever after. Nothing is taken away — the
    // per-share Presentation toggle covers the high-quality case, and both
    // settings remain editable.
    {
        QSettings s("TalQ", "TalQ");
        s.beginGroup("Video");
        if (!s.value("qualityDefaultsMigrated", false).toBool()) {
            const int oldShare = s.value("screenShareQuality", 1).toInt();
            const int oldCam   = s.value("maxSendHeight", 720).toInt();
            s.setValue("screenShareQuality", 1);   // 1=1080p
            s.setValue("maxSendHeight", 720);
            s.setValue("qualityDefaultsMigrated", true);
            if (oldShare != 1 || oldCam != 720)
                qInfo().nospace() << "main: one-time quality-defaults migration — share level "
                                  << oldShare << " -> 1 (1080p), camera " << oldCam
                                  << " -> 720. Change either in Settings or the share picker; "
                                     "this runs once and never overrides you again.";
        }
        s.endGroup();
    }

    QApplication app(argc, argv);
    // Interface zoom (Ctrl+= / Ctrl+-, Settings > Appearance), before any window.
    if (const double z = talq::zoom::stored(); std::fabs(z - 1.0) > 0.01)
        talq::zoom::apply(z);



    // Single-instance guard (detection ran earlier, before any log setup, so a
    // secondary never archives/truncates the primary's live log).
    // TALQ_TEST_QUIT bypasses the forward-and-exit so a diag build can run a
    // full standalone second instance (to exercise the shutdown path) without
    // disturbing the primary — it stays non-primary, so it never truncates the
    // shared log. TEMP diag, paired with the TALQ_TEST_QUIT hook below.
    if (!isPrimary && !qEnvironmentVariableIsSet("TALQ_TEST_QUIT")) {
        // Another instance holds the lock. Ask it to surface its window —
        // this is the path hit when the user clicks the pinned taskbar
        // icon while TalQ is hidden in the tray (Windows launches a fresh
        // process instead of activating the hidden one). Without this the
        // running instance stays hidden and only the tray icon can restore it.
        qWarning() << "TalQ is already running — signaling it to show.";
        QLocalSocket sock;
        sock.connectToServer(talq::profile::singleInstancePipe());
        if (sock.waitForConnected(800)) {
            sock.write("SHOW");
            sock.flush();
            sock.waitForBytesWritten(800);
            sock.disconnectFromServer();
        }
        return 0;
    }
    app.setApplicationName("TalQ");
    app.setOrganizationName(talq::profile::organizationName());
    app.setWindowIcon(QIcon(":/logo.png"));

    // Organisation mode: read before the splash so the first frame shows the organisation.
    Organisation organisation(new QNetworkAccessManager(&app));
    organisation.loadAtStart();
    organisation.adoptFromHandoff();
    // An earlier per-organisation install's settings and data, copied in before any service reads them.
    talq::takeover::runAtStart(organisation);

    // 0.48.0 -- one-time: force auto-install of updates ON for ALL existing
    // users (including anyone who had explicitly disabled it), so the whole
    // base lands on current builds. `updates/autoInstall` already defaults to
    // true, so this only flips the explicit-false users. Guarded by a
    // version-stamped flag so it runs EXACTLY once; users may still turn it
    // off again afterwards (we do not re-force it on every launch).
    {
        QSettings s;
        if (!s.value(QStringLiteral("updates/forcedAutoInstall_v0480"), false).toBool()) {
            s.setValue(QStringLiteral("updates/autoInstall"), true);
            s.setValue(QStringLiteral("updates/forcedAutoInstall_v0480"), true);
        }
    }

    // 1.0.13 -- one-time again: automatic updates back ON for everyone, both the
    // check and the install, including anyone who switched either off, so the
    // whole base takes later fixes by itself. A version-stamped flag, so it runs
    // once; the switches in Settings work as before afterwards.
    {
        QSettings s;
        if (!s.value(QStringLiteral("updates/forcedAutoUpdate_v1013"), false).toBool()) {
            s.setValue(QStringLiteral("updates/autoCheck"), true);
            s.setValue(QStringLiteral("updates/autoInstall"), true);
            s.setValue(QStringLiteral("updates/forcedAutoUpdate_v1013"), true);
        }
    }

    // EmojiData reads/writes recents via QSettings — must run after
    // setApplicationName/setOrganizationName so the right storage is used.
    EmojiData::initialize();

    // "Keep full frame rate in dim light": a session that did not end cleanly
    // may have left a camera's auto-exposure priority off. Put it back before any
    // camera can be used. One settings read here; the camera work, if there is
    // any, runs on its own thread. Primary instance only: a second instance would
    // undo the setting under the running one's call.
    if (isPrimary)
        CameraExposurePriority::recoverAtStartup();

    // Probe AppData writability. Corporate Windows profiles sometimes
    // redirect Roaming to a network share that's unreachable (or read-only
    // from sandboxed apps) — silently failing to write the message cache
    // would make the app feel broken. Surface it once at startup.
    {
        QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        QDir().mkpath(dir);
        QFile probe(dir + QStringLiteral("/.talq-writeprobe"));
        if (!probe.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            QMessageBox::warning(nullptr, QObject::tr("TalQ — storage warning"),
                QObject::tr("TalQ couldn't write to its data folder:\n\n%1\n\n"
                            "Message cache and local state won't persist across restarts. "
                            "This usually means your Windows profile is on a network share "
                            "that's currently unreachable, or group policy is blocking the app. "
                            "Contact your IT admin if this keeps happening.").arg(dir));
        } else {
            probe.close();
            probe.remove();
        }
    }

    // Bundled body font — Inter (SIL OFL). Registered once for the whole
    // app so every widget inherits a consistent, screen-optimised type.
    {
        int id = QFontDatabase::addApplicationFont(QStringLiteral(":/fonts/Inter.ttf"));
        if (id >= 0) {
            const auto families = QFontDatabase::applicationFontFamilies(id);
            if (!families.isEmpty()) {
                QFont inter(families.first());
                inter.setPixelSize(13);
                inter.setHintingPreference(QFont::PreferFullHinting);
                QApplication::setFont(inter);
            }
        }
    }

    // The build stamp (month, day, time of the build) only where it tells builds of one version
    // apart: a pre-release or a debug build. A stable release says its plain version, in the window
    // title, Settings and the sign-in page; "1.2.1-1210-1305" read as a dev build.
#if defined(TALQ_PRERELEASE) || !defined(NDEBUG)
    app.setApplicationVersion(QString::fromLatin1(talq::appVersion()) + QLatin1Char('-')
                              + QString::fromLatin1(talq::buildStamp()));
#else
    app.setApplicationVersion(QString::fromLatin1(talq::appVersion()));
#endif

    // Splash screen — dark themed, centered logo, smooth rendering.
    // Kept alive past this block (pointer hoisted to main's scope) so the warm-
    // up phase can post progress on it and it is dismissed only when the main
    // window is ready — not on a fixed timer.
    QSplashScreen *splashKeep = nullptr;
    {
        QPixmap logoPix = organisation.logo();
        // Create a dark splash canvas, drawn at the screen's pixel ratio so the
        // picture and the text stay sharp on a high-DPI display.
        const qreal splashDpr = qMax(1.0, app.primaryScreen() ? app.primaryScreen()->devicePixelRatio() : 1.0);
        QPixmap splashCanvas = talq::splashArt(logoPix, "v" + app.applicationVersion(), splashDpr);
        // Under the version: the moving waveform AnimatedSplash draws (no text).

        static AnimatedSplash splash(splashCanvas);
        splash.show();
        splashKeep = &splash;
        app.processEvents();   // paint the splash before we block the GUI thread

        // ── Warm Qt's DirectWrite font-fallback DB (GUI thread, behind splash) ──
        // The FIRST text-shaping that needs a fallback glyph (a glyph the app
        // font lacks) makes Qt enumerate + load installed font families via
        // DirectWrite (QWindowsDirectWriteFontDatabase::fallbacksForFamily →
        // populateFamily) — a one-time, multi-second cost on Windows. Left lazy
        // it lands on the first Settings-dialog layout and freezes the UI for
        // ~3–5 s (captured stack: QPushButton::sizeHint → QFontMetrics →
        // QTextEngine::shapeText → …DWrite enumeration — NOT the mic/camera,
        // which were red herrings). Qt caches this per
        // (family, QFont::Style, StyleHint, ExtendedScript) — note the key is
        // STYLE (italic) and SCRIPT, NOT weight — so a warm must cover every
        // SCRIPT the UI can shape into a fallback, or the first un-warmed script
        // re-freezes. We force the whole set HERE, behind the already-painted
        // splash, by shaping one probe that spans every script/symbol range the
        // UI can touch (Latin+diacritics, Cyrillic, Greek, CJK/Kana/Hangul,
        // Arabic/Hebrew/Thai/Devanagari, arrows/checks/bullets/dropdown/math/
        // currency symbols, and emoji) in both upright and italic styles. After
        // this every later layout — Settings included — hits the cache and is
        // instant.
        {
            const QString probe = QStringLiteral(
                "Ag éŁ Дт Ω "          // Latin+ext, Cyrillic, Greek
                "中 あア 한 "                     // Han, Kana, Hangul
                "ع א ก क ա ა "      // Arabic,Hebrew,Thai,Deva,Armn,Geor
                "→←↑↓ ✓✔✗ "    // arrows, checks
                "⚙★☆•▾▸● "     // gear,stars,bullet,triangles,disc
                "■◆…‹›«» "     // square,diamond,ellipsis,guillemets
                "—–×÷±∞ "           // dashes, math signs
                "€£¥₽ 、！ "          // currency, CJK punct
                "\U0001F389\U0001F600\U0001F514"                 // emoji: party, grin, bell
                "\U0001F4F7\U0001F3A4\U0001F527\U0001F6A8");     // camera, mic, wrench, siren
            // Warm the fallback DB for EVERY font family the UI shapes with —
            // the cache is per-family, so one missed family re-freezes on first
            // use. That is exactly the Settings-dialog bug: it renders its
            // diagnostics rows in "Cascadia Mono"/"Consolas" (not the Inter app
            // font), so an Inter-only warm left those cold. These three are the
            // ONLY explicit families in the whole UI (grep-verified); the app
            // font (Inter) covers every other widget.
            QList<QFont> warmFonts = {
                QApplication::font(),          // Inter — every normal widget
                QFont(QStringLiteral("Cascadia Mono")),  // diagnostics rows
                QFont(QStringLiteral("Consolas")),       // its fallback
            };
            for (QFont warmFont : warmFonts) {
                for (QFont::Style st : {QFont::StyleNormal, QFont::StyleItalic}) {
                    warmFont.setStyle(st);
                    QFontMetricsF fm(warmFont);
                    (void)fm.size(0, probe);   // shapeText → fallback query (warms DB)
                }
            }
        }

        // NOTE: the splash is intentionally NOT closed on a timer here — it is
        // dismissed via splashKeep->finish(&window) once the warm-up phase and
        // the main window are ready (see below), so the user never reaches an
        // interactive UI that then freezes on a cold device/DLL open.
    }

    // ── GStreamer, behind the splash ────────────────────────────────────
    // The first start after an install or an update scans every plugin: about 10 s, 40 s on a
    // slow PC. It runs on a worker while this thread keeps the splash alive; before 1.9.5 it ran
    // ahead of the splash, and a start looked as if nothing happened.
    {
        QElapsedTimer took; took.start();
        std::atomic<bool> ready{false};
        QThread *scan = QThread::create([&argc, &argv, &ready]() {
            gst_init(&argc, &argv);
            ready.store(true, std::memory_order_release);
        });
        scan->start();
        bool said = false;
        while (!ready.load(std::memory_order_acquire)) {
            if (!said && splashKeep && took.elapsed() > 1500) {
                said = true;
                splashKeep->showMessage(QStringLiteral("Getting sound and video ready…"),
                                        Qt::AlignBottom | Qt::AlignHCenter, QColor("#f2efe9"));
            }
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(10);
        }
        scan->wait();
        delete scan;
        qInfo() << "[TalQ] media plugins ready in" << took.elapsed() << "ms";
    }

    // B1/B4 (0.53.x robustness) — software-DECODE fallback.
    // (a) Restore a persisted "this box's HW decoder is broken" latch and demote
    //     the HW decoder ranks BEFORE any pipeline so decodebin re-plugs software
    //     from the very first subscriber.
    {
        QSettings s("TalQ", "TalQ");
        if (s.value("Video/forceSoftwareDecode", false).toBool()) {
            talqForceSoftwareDecode().store(true);
            talqDemoteHwVideoDecoders();
            qWarning() << "main: restored Video/forceSoftwareDecode latch -> software video decode";
        }
    }
    // (b) 0.60.2 — the live "d3d11 fault" auto-detect is GONE. It hooked the GStreamer
    //     log stream and treated a WARNING from gst_d3d11_device_get_video_device_handle
    //     (E_NOINTERFACE) as proof that hardware decode was broken. That warning is a
    //     NORMAL adapter-probe result — GStreamer registers a decoder per adapter and
    //     gates each on that QueryInterface, so a WARP / Basic-Display / virtual adapter
    //     warns once and is skipped while a real GPU decoder binds and works. Measured
    //     on the field hardware: the warning fires AND d3d11h264dec decodes 120/120 on
    //     the RTX 3070. Latching a permanent fault off it forced SOFTWARE decode, which
    //     burned CPU and made the receive-load governor collapse call quality — the app
    //     was crippling itself. See the long note above talqGstDecodeFaultProbe's old
    //     home for the full experiment. A REAL decoder failure still arrives as a hard
    //     bus ERROR and is handled on the pipeline error path.

    // ── Hard dependency gate ────────────────────────────────────────────
    // TalQ links GStreamer directly and webrtcsrc (Rust) will __fastfail-
    // abort the ENTIRE process — uncatchable by SEH/SIGABRT/std::terminate
    // — the instant it cannot find an element it needs (this is exactly
    // how 0.29.5 killed the called party: `decodebin3` was not deployed).
    // So a missing media plugin must be caught HERE, before any call is
    // possible, and TalQ must refuse to run with a clear message rather
    // than appear to work and then vanish mid-call.
    {
        auto have = [](const char *f) {
            GstElementFactory *e = gst_element_factory_find(f);
            if (e) { gst_object_unref(e); return true; }
            return false;
        };
        // Every one of these must exist (one representative element per
        // plugin TalQ's publish/subscribe/audio pipelines depend on).
        const char *required[] = {
            "tee","queue","capsfilter","valve","fakesink","funnel",   // coreelements
            "appsrc","appsink",                                       // app
            "decodebin3","uridecodebin3",                             // playback (THE 0.29.5 killer)
            "webrtcbin",                                              // webrtc (publish)
            "webrtcsrc",                                              // rswebrtc (subscribe)
            "rtpbin","rtpjitterbuffer",                               // rtpmanager
            "rtph264pay","rtph264depay","rtpopuspay","rtpopusdepay",  // rtp
            "dtlssrtpenc","dtlssrtpdec",                              // dtls
            "nicesrc","nicesink",                                     // nice
            "srtpenc","srtpdec",                                      // srtp
            "opusenc","opusdec","opusparse",                          // opus + audioparsers
            "audioconvert","audioresample","videoconvert","videorate", // conv/resample/CFR
            "h264parse","jpegdec","level","webrtcdsp",                // parsers/jpeg/meter/aec
        };
        // Hardware-optional capabilities: at least one provider must exist.
        struct Group { const char *label; QStringList alts; };
        const Group groups[] = {
            { "camera capture",       {"mfvideosrc","ksvideosrc"} },
            { "microphone capture",   {"wasapi2src","wasapisrc"} },
            { "speaker output",       {"wasapi2sink","wasapisink","autoaudiosink"} },
            { "H.264 encoder",        {"nvh264enc","qsvh264enc","mfh264enc","x264enc","openh264enc"} },
            { "H.264 decoder",        {"avdec_h264","nvh264dec","qsvh264dec","d3d11h264dec","openh264dec"} },
            { "VP8/VP9 decoder",      {"vp8dec","vp9dec"} },
        };
        QStringList missing;
        for (const char *f : required)
            if (!have(f)) missing << QString::fromLatin1(f);
        for (const Group &g : groups) {
            bool any = false;
            for (const QString &a : g.alts) if (have(a.toLatin1().constData())) { any = true; break; }
            if (!any) missing << (QString::fromLatin1(g.label) + " (need one of: " + g.alts.join(", ") + ")");
        }
        if (!missing.isEmpty()) {
            if (splashKeep) splashKeep->hide();
            const QString body = QStringLiteral(
                "TalQ cannot start: required media components are missing "
                "from this installation.\n\nMissing:\n  • %1\n\n"
                "This means the installer or update did not deliver the "
                "complete GStreamer plugin set. Reinstall TalQ using the "
                "full installer. (Calls would otherwise crash the app and "
                "the person you are calling.)")
                .arg(missing.join("\n  • "));
            qCritical().noquote() << "[TalQ] DEPENDENCY GATE FAILED — missing:" << missing.join(", ");
#ifdef Q_OS_WIN
            MessageBoxW(nullptr,
                reinterpret_cast<const wchar_t*>(body.utf16()),
                L"TalQ — missing media components",
                MB_OK | MB_ICONERROR);
#else
            QMessageBox::critical(nullptr, "TalQ — missing media components", body);
#endif
            return 2;
        }
        qInfo() << "[TalQ] dependency gate passed —"
                << (int(sizeof(required)/sizeof(required[0])) + int(sizeof(groups)/sizeof(groups[0])))
                << "media checks OK";
    }

    // #74 — kick off the background hardware-encoder probe (async, detached).
    // It narrows the live encoder ladder to what actually works on this GPU so the
    // hot path never eats a hardware encoder's 30-60s init hang / rapid-reshare
    // collision. Fail-open: until it completes (or if it never does) encoder
    // selection uses the full nv → qsv → mf → x264 ladder exactly as before, and
    // it is a no-op when a fresh cache already exists for this GPU. Primary
    // instance only (a secondary already returned above).
    talqMaybeLaunchHwEncoderProbe();

    // Core services
    ApiClient api;
    AuthManager auth(&api);
    ConversationListModel conversations(&api);
    MessageCache cache;
    MessageListModel messages(&api, &cache);
    ThreadListModel threads(&api);
    // Another account on screen (core/Accounts.h): its unsent messages have a file of their own, and nothing
    // of the last account's chat list is compared with the next one's.
    const auto applyAccount = [&auth, &messages, &threads, &cache]() {
        messages.setOutboxDir(auth.slot().isEmpty() ? QString() : talq::accounts::dataDir(auth.slot()));
        threads.setAccount(auth.slot());
        cache.setAccount(auth.slot());
    };
    QObject::connect(&auth, &AuthManager::accountRemoved, &cache, [&cache](const QString &slot) {
        cache.forgetAccount(slot);
        if (slot.isEmpty()) {            // which topics it hid and read stays, as always: room and message numbers only
            talq::outboxstore::remove(talq::outboxstore::defaultPath());
            return;
        }
        QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
        s.remove(QStringLiteral("Topics/seen/") + slot);
        s.remove(QStringLiteral("Topics/hidden/") + slot);
    });
    QObject::connect(&auth, &AuthManager::accountRefused, &cache, &MessageCache::forgetAccount);
    applyAccount();
    QObject::connect(&auth, &AuthManager::accountChanged, &messages, applyAccount);
    QObject::connect(&auth, &AuthManager::loggedInChanged, &conversations, [&auth, &conversations]() {
        if (!auth.isLoggedIn()) conversations.forgetAccount();
    });
    threads.setCache(&cache);
    threads.setConversations(&conversations);  // pull the room read marker for per-topic unread counts
    messages.setThreadListModel(&threads);     // seen points per topic cap the room's read marker
    // The topics' seen points shared with the user's other devices, when the server has the app
    // for it (models/TopicSeenSync.h); switched on from the capabilities below.
    TopicSeenSync seenSync(&api, &threads, &conversations);
    QObject::connect(&threads, &ThreadListModel::seenSaved, &seenSync, &TopicSeenSync::onSeenSaved);
    QObject::connect(&conversations, &ConversationListModel::listRefreshed, &seenSync,
                     &TopicSeenSync::onListRefreshed);
    {
        auto applySeenSync = [&auth, &seenSync]() {
            seenSync.setEnabled(auth.isLoggedIn() && auth.supportsThreadReadSync());
        };
        QObject::connect(&auth, &AuthManager::serverInfoChanged, &seenSync, applySeenSync);
        QObject::connect(&auth, &AuthManager::loggedInChanged, &seenSync, applySeenSync);
    }
    NotificationManager notifications;
    PushClient push(&api);
    SignalingClient signaling(&api);
    MediaDeviceManager deviceManager;
    CallManager callManager(&api, &signaling, &deviceManager);
    // 0.41.5-beta — let CallManager look up the room type when picking
    // P2P vs MCU for a call (forces P2P for 1:1 even with HPB present).
    callManager.setConversations(&conversations);

    // Ways in to the account's server (#185, core/EntryController.h): home plus the
    // organisation's accepted doors. With none (every account outside such an
    // organisation) it does nothing. Declared after the call manager and the
    // models it reads, so it goes first at exit and never reads a destroyed one.
    EntryController entryPoints(&api);
    auth.setEntryController(&entryPoints);
    entryPoints.setSwitchGates([&callManager, &messages]() {
        talq::entry::SwitchGates g;
        // D9: a call ringing, connecting or running (Connecting covers the room join
        // before the call join: startCall and acceptCall set it first).
        g.callBusy = callManager.state() != CallManager::Idle;
        // In flight = started and not ended (spec 5.15 rule 22): uploading or sharing
        // (uploadProgress >= 0 from the name check to the end of the share step), or a
        // download running. A file still queued behind it is not: a switch between two
        // files of a batch cuts nothing off.
        g.transferInFlight = messages.uploadProgress() >= 0.0 || messages.hasDownloadsInFlight();
        return g;
    });
    QObject::connect(&callManager, &CallManager::stateChanged, &entryPoints, &EntryController::onGatesChanged);
    QObject::connect(&messages, &MessageListModel::uploadProgressChanged, &entryPoints,
                     &EntryController::onGatesChanged);
    QObject::connect(&messages, &MessageListModel::downloadsInFlightChanged, &entryPoints,
                     &EntryController::onGatesChanged);
    // After a switch, what the app does when the server answers again (spec 5.6 step
    // 2): reload the list and the open room, and let an unsent message try now. The
    // open room's long-poll starts again through the new entry when that reload
    // lands (refreshLatest ends in startPoller, whose start() aborts the poll in
    // flight). notify_push reconnects by itself (PushClient). Nothing else changes:
    // the account, its caches and the Nextcloud session (cookies) stay as they were.
    const auto serverAnswersAgain = [&api, &auth, &conversations, &messages]() {
        // A restore still deciding: the services start when it ends. Signing out: the
        // entry list empties with the credentials, before loggedIn goes false, and
        // nothing may be asked for the account that is leaving. A switch made while a
        // door's 401 is being confirmed: everything would be held, and doorAuthSettled
        // reloads when it ends.
        if (!auth.isLoggedIn() || !api.isAuthenticated() || api.doorAuthHold())
            return;
        conversations.refresh();
        messages.refresh();
        messages.kickOutbox();
    };
    QObject::connect(&api, &ApiClient::activeEntryChanged, &conversations, serverAnswersAgain);
    // A door's 401 cleared, even through that same door with no switch (spec 5.15 rule
    // 8): authenticated traffic waited meanwhile, so the same reload. Lifting the stop
    // also flips the server back to reachable, which kicks the folder and settings
    // syncs (MainWindow::onServerReachabilityChanged). Confirmed is AuthManager's.
    QObject::connect(&entryPoints, &EntryController::doorAuthSettled, &conversations,
                     [serverAnswersAgain](bool confirmed) {
                         if (!confirmed)
                             serverAnswersAgain();
                     });

    UserStatusManager userStatus(&api, &auth);
    DebugMonitor debug;
    AppSettings appSettings;
    appSettings.restoreAutoStartChoiceOnce();

    // ── Warm-up phase (behind the splash) ──────────────────────────────────
    // Kalin's request: pay the cold, one-time device cost HERE, with the splash
    // showing progress, and reveal the main window only when it is done — so the
    // first Settings-open (and first call) never freezes on a cold camera/audio
    // device open. That open drags in the MediaFoundation Frame-Server + camera-
    // driver DLLs (ControlLib / MFSENSORGROUP / FrameServerClient / Intel igd*)
    // and powers on the sensor — ~4–5 s cold — and it was happening on the first
    // Settings open, freezing the UI. We run the REAL device enumeration (which
    // opens + probes the camera, warming exactly that path) on a worker thread
    // while the GUI thread pumps the splash, so progress stays live and there is
    // no loader-lock contention (main-window construction hasn't started yet).
    if (splashKeep) {
        splashKeep->showMessage(
            QStringLiteral("Detecting camera and microphone…"),
            Qt::AlignBottom | Qt::AlignHCenter, QColor("#f2efe9"));
        app.processEvents();
        std::atomic<bool> warmDone{false};
        QThread *warm = QThread::create([&deviceManager, &warmDone]() {
            deviceManager.refresh();   // sync enumerate: opens/probes camera + warms DLLs
            // TLS/cert warm — the first HTTPS request (the update check fires
            // ~3 s after startup, right when Settings is first opened) makes Qt
            // load the schannel backend and enumerate the Windows CA certificate
            // store SYNCHRONOUSLY on the calling thread — a multi-second cold
            // cost (the schannel/cryptnet/ncrypt/crypt32 DLL cluster) that was
            // freezing the first Settings-open. Do it HERE, off the main thread,
            // behind the splash, so the real check finds the cert cache warm.
            if (QSslSocket::supportsSsl())
                (void)QSslConfiguration::systemCaCertificates();
            warmDone.store(true, std::memory_order_relaxed);
        });
        warm->start();
        QElapsedTimer to; to.start();
        while (!warmDone.load(std::memory_order_relaxed) && to.elapsed() < 20000) {
            app.processEvents(QEventLoop::AllEvents, 40);
            QThread::msleep(30);
        }
        warm->wait();
        delete warm;
        splashKeep->showMessage(
            QStringLiteral("Starting TalQ…"),
            Qt::AlignBottom | Qt::AlignHCenter, QColor("#f2efe9"));
        app.processEvents();
    }

    MainWindow window(
        &api, &auth, &conversations, &messages, &threads,
        &notifications, &push, &signaling, &deviceManager,
        &callManager, &userStatus, &debug, &appSettings
    );
    // The ways in shown to the user (#185, spec 5.12): Settings' "Connected through"
    // line and the Home screen's SERVER tile. entryPoints is declared earlier, so it
    // outlives the window.
    window.setEntryController(&entryPoints);

    // Dismiss the splash now that the window exists and all cold device/DLL/font
    // costs are paid — finish() ties the close to the window's first show.
    if (splashKeep) splashKeep->finish(&window);

    // A [HANG] line in the log whenever the GUI thread stops answering for more
    // than 1.5 s, with what it and the machine were doing (core/HangWatch.h).
    // Started only now: the warm-up above blocks the GUI thread on purpose.
    HangWatch hangWatch;
    hangWatch.start();

    // Single-instance IPC: a second launch (notably clicking the pinned
    // taskbar icon while we're hidden in the tray) connects here; we then
    // surface via openConversation("") which un-hides, restores the prior
    // fullscreen/maximized state, raises, and does the Windows
    // SetForegroundWindow focus-steal bypass.
    QLocalServer::removeServer(talq::profile::singleInstancePipe());
    QLocalServer ipcServer;
    if (!ipcServer.listen(talq::profile::singleInstancePipe()))
        qWarning() << "TalQ: single-instance IPC listen failed:"
                   << ipcServer.errorString();
    QObject::connect(&ipcServer, &QLocalServer::newConnection, &window, [&ipcServer, &window]() {
        while (QLocalSocket *s = ipcServer.nextPendingConnection()) {
            QObject::connect(s, &QLocalSocket::disconnected, s, &QLocalSocket::deleteLater);
            s->close();
        }
        window.openConversation(QString());
    });

    // Custom notification popup
    // Notification stack — multiple toasts stack at the bottom-right,
    // rapid repeats from the same conversation coalesce, oldest ages out
    // when a 5th arrives.
    NotificationStack notifStack;
    QObject::connect(&notifications, &NotificationManager::desktopPopupRequested,
                     &notifStack, &NotificationStack::notify);
    QObject::connect(window.incomingCallCard(), &IncomingCallCard::shown, &notifStack, &NotificationStack::setBottomInset);

    // Surface CTI (phone screen-pop) problems as an ordinary toast. The
    // service also emits these to the Settings dialog, but that is constructed
    // lazily -- so without this an agent whose device stops being authorised
    // is told nothing and simply stops seeing who is calling.
    if (CtiService *cti = window.ctiService()) {
        QObject::connect(cti, &CtiService::pairingMessage, &notifStack,
                         [&notifStack, &notifications](const QString &message, bool isError) {
            // Straight to the stack, so NotificationManager's Do Not Disturb gate
            // does not see it: apply the same rule here. It is an unprompted
            // notice from the phone service, not feedback on something the user did.
            if (isError && !notifications.isDoNotDisturb())
                notifStack.notify(QObject::tr("Phone"), message, QString());
        });
    }
    // A saved attachment says where it went. Straight to the stack, NOT via
    // NotificationManager::notify -- that gate drops any toast raised while
    // the main window is active (NotificationManager.cpp:198), and you are by
    // definition looking at TalQ at the moment you ask it to save a file, so
    // the notice would never once appear. Same reason the CTI toast above
    // takes this route.
    //
    // Only when the file was NOT opened. Announcing "saved to Downloads" over
    // a document that just opened in front of the user is noise about
    // something they can already see.
    QObject::connect(&messages, &MessageListModel::fileDownloaded, &notifStack,
                     [&notifStack](const QString &savePath, bool opened) {
        if (opened)
            return;
        notifStack.notify(QObject::tr("Saved to Downloads"),
                          QFileInfo(savePath).fileName(), QString());
    });

    // #78 (add-to-call) -- when a 2nd call arrives during an active call (#77),
    // its toast is clickable to ADD that caller into your call instead of
    // navigating to their conversation. Tracked here across the two handlers.
    QString pendingAddCallerToken, pendingAddCallerName;
    QObject::connect(&notifStack, &NotificationStack::clicked, &window,
                     [&window, &callManager, &pendingAddCallerToken, &pendingAddCallerName](const QString &token) {
        if (!token.isEmpty() && token == pendingAddCallerToken
            && (callManager.state() == CallManager::Active
                || callManager.state() == CallManager::Connecting)) {
            callManager.addPeerToActiveCall(token, pendingAddCallerName);
            pendingAddCallerToken.clear();
            return;
        }
        // "slot|token": a chat of an account that is not on screen.
        if (const qsizetype bar = token.indexOf(QLatin1Char('|')); bar >= 0) {
            window.changeAccount(token.left(bar), token.mid(bar + 1));
            return;
        }
        window.openConversation(token);
    });

    // Update conversation list preview when new messages arrive
    QObject::connect(&messages, &MessageListModel::newMessagesAtEnd, &conversations, [&messages, &conversations]() {
        int count = messages.rowCount();
        if (count == 0) return;
        // The announced message, not row 0: an unsent message pinned at the front
        // is row 0 and would put the user's OWN unsent text in the sidebar preview.
        auto idx = messages.index(messages.latestArrivedRow());
        QString author = messages.data(idx, MessageListModel::ActorNameRole).toString();
        // MessageTextRole is the stored HTML for EVERY row, an unsent temp row
        // included (tempMessageFor renders it through Message::renderBodyHtml),
        // so it always goes through the one html -> text recipe. A tag-stripping
        // regex left "&lt;", "&amp;" and "&quot;" in the preview -- the characters
        // code is made of. The sidebar paints this as plain text (one elided line).
        QString text = talq::plainTextFromBodyHtml(talq::geoLinkDropped(
            messages.data(idx, MessageListModel::MessageTextRole).toString()));
        // A poll has no text of its own; its question is what the row says.
        if (text.isEmpty()) {
            const QString question = messages.data(idx, MessageListModel::PollQuestionRole).toString();
            if (!question.isEmpty()) text = QStringLiteral("\U0001F4CA ") + question;
        }
        if (text.length() > 80) text = text.left(80) + "...";
        conversations.updateLastMessage(messages.conversationToken(), author, text);
    });

    // The one gate behind BOTH chat popups below (the open conversation, and every
    // other one). A chat or a topic the user set to "mentions only" or "never"
    // (right-click -> Notifications) must not pop up: those settings were saved
    // and shown ("Muted") but nothing here ever read them. See core/ToastGatePolicy.h.
    //
    // It is given EVERY new message of a poll batch, newest first, and raises ONE
    // popup for the newest that passes: a poll can carry several messages (two in
    // the same second, or a backlog after a reconnect), and the mention that is not
    // the last of them must still be heard.
    //
    // A message in a topic needs the TOPIC's own level, which beats the chat's, so
    // it is asked of the server first (one small GET per topic, at most
    // kMaxTopicLookups of them -- the newest topics; the rest are judged by the
    // chat's level). If a lookup fails (offline, topic deleted) the topic has no
    // level of its own, so the CHAT's level decides: a chat on "all messages" still
    // pops up, a chat on "never" stays silent.
    struct ToastItem {
        QString title;
        QString text;        // ready to show
        QString bodyHtml;    // else: the stored HTML, converted only for the ONE popup shown
        talq::toastgate::Candidate gate;
    };
    constexpr int kMaxTopicLookups = 8;
    // `chatType` (Conversation::Type) picks the popup's sound with the batch's kind (#187,
    // core/ChatSoundLogic.h): Direct when any message the gate lets through is Direct.
    // `from`: whose chat it is. An account that is not on screen (core/BackgroundAccounts.h) is named in the
    // popup, and the click finds it again by the slot in the popup's token.
    struct ToastSource {
        ApiClient *api;
        QString slot;
        QString account;     // empty: the account on screen
    };
    auto raiseToastOf = [&notifications, &messages, &window](const ToastSource &from, const QVector<ToastItem> &items,
                                                             bool alwaysSound, const QString &token,
                                                             int roomLevel, int chatType) {
        // The open chat while the window has focus: NotificationManager::deliver drops
        // that popup AND its sound whatever is decided here, so do not spend a topic
        // lookup (and a round trip) on it. Same rule as deliver(); keep them together.
        if (!alwaysSound && window.isActiveWindow())
            return;
        auto finish = [&notifications, &messages, from, items, alwaysSound, token, roomLevel, chatType](const QHash<int, int> &threadLevels) {
            // The topic lookups take a moment. A popup for ANOTHER chat (alwaysSound)
            // must not appear for one the user has opened meanwhile: with the window
            // focused on it, alwaysSound would still sound and show it.
            if (alwaysSound && from.account.isEmpty() && token == messages.conversationToken())
                return;
            QVector<talq::toastgate::Candidate> candidates;
            candidates.reserve(items.size());
            for (const ToastItem &it : items)
                candidates.append(it.gate);
            const int pick = talq::toastgate::firstAllowed(roomLevel, candidates, threadLevels);
            if (pick < 0) {
                // No chat name in the log: who wrote where, when, is not for a log file.
                qInfo() << "NotificationManager: chat popup skipped -- notification level"
                        << roomLevel << "(" << items.size() << "new)";
                return;
            }
            const ToastItem &shown = items.at(pick);
            QString text = shown.text;
            if (text.isEmpty() && !shown.bodyHtml.isEmpty()) {
                // Stored HTML -> plain text, for a PlainText popup label
                // (NotificationPopup): decoded here, and NOT escaped again, or the
                // toast would show the entities themselves. Only for the message
                // actually shown: a reconnect backlog can be 100 of them.
                text = talq::plainTextFromBodyHtml(talq::geoLinkDropped(shown.bodyHtml));
                if (text.length() > 100) text = text.left(100) + "...";
            }
            // The popup text is the newest message that passes; its SOUND is the whole batch's: a
            // mention of you that is not the newest still plays the Direct sound.
            const bool direct = talq::chatsound::batchIsDirect(chatType, roomLevel, candidates, threadLevels);
            if (from.account.isEmpty())
                notifications.notify(shown.title, text, alwaysSound, token,
                                     notifications.soundForChat(token, chatType, direct));
            else
                notifications.notifyOtherAccount(shown.title + QStringLiteral("  \u00B7  ") + from.account, text,
                                                 from.slot + QLatin1Char('|') + token,
                                                 notifications.soundForChat(QString(), chatType, direct));
        };

        QVector<int> topics;     // distinct, newest first
        for (const ToastItem &it : items) {
            const int t = it.gate.threadId;
            if (talq::toastgate::needsThreadLevel(t) && !topics.contains(t))
                topics.append(t);
        }
        if (topics.size() > kMaxTopicLookups) {
            qInfo() << "NotificationManager:" << topics.size() << "topics in one batch, looking up the newest"
                    << kMaxTopicLookups;
            topics.resize(kMaxTopicLookups);
        }
        if (topics.isEmpty()) {
            finish({});
            return;
        }
        auto levels = std::make_shared<QHash<int, int>>();
        auto pending = std::make_shared<int>(topics.size());
        for (int threadId : topics) {
            from.api->fetchThread(token, threadId, [finish, levels, pending, threadId](bool ok, const QJsonObject &data, int) {
                if (ok)
                    levels->insert(threadId, data.value(QStringLiteral("attendee")).toObject()
                                                 .value(QStringLiteral("notificationLevel")).toInt(0));
                if (--*pending == 0)
                    finish(*levels);
            });
        }
    };

    auto raiseChatToast = [&api, raiseToastOf](const QVector<ToastItem> &items, bool alwaysSound, const QString &token,
                                               int roomLevel, int chatType) {
        raiseToastOf({&api, {}, {}}, items, alwaysSound, token, roomLevel, chatType);
    };

    // Notify on new polled messages in active conversation
    QObject::connect(&messages, &MessageListModel::newMessagesAtEnd, &notifications, [&messages, &notifications, &auth, &callManager, &conversations, raiseChatToast]() {
        int count = messages.rowCount();
        if (count == 0) return;
        // EVERY message the poll just added, not only the newest: see raiseChatToast.
        // (Empty when this announcement is our own send; then the announced row is
        // judged alone, and is filtered out below as ours.)
        // Row 0 is the newest message only while no unsent message of ours is pinned
        // in front of it -- one there made this handler read OUR text, see our own
        // id, and swallow the peer's toast and sound (and the busy signal below).
        QVector<int> rows = messages.latestBatchRows();
        if (rows.isEmpty())
            rows.append(messages.latestArrivedRow());
        const QString token = messages.conversationToken();
        const QString me = auth.userId();
        // A sensitive room (and every classified one): the toast says who wrote,
        // not what. The text of a message the user has asked to hide would
        // otherwise surface on whatever is sharing the screen.
        const bool sensitive = conversations.isSensitiveForToken(token);
        QVector<ToastItem> items;
        for (int row : rows) {
            auto idx = messages.index(row);
            // #80 -- TalQ-exclusive busy signal: the peer we're ringing auto-replied
            // with the "talq/busy" marker. If we're still ringing THIS conversation,
            // play the busy tone + popup; swallow it so it isn't also toasted.
            if (messages.data(idx, MessageListModel::ReferenceIdRole).toString() == QStringLiteral("talq/busy")) {
                if (callManager.state() == CallManager::Outgoing
                    && callManager.callToken() == token)
                    callManager.onPeerBusy(messages.data(idx, MessageListModel::ActorNameRole).toString());
                continue;
            }
            // Ours (this device or another one of the account): never a popup or a sound. Judged by
            // actor type and id, so a guest or a bot with the same id is still someone else.
            if (talq::isOwnActor(messages.data(idx, MessageListModel::ActorTypeRole).toString(),
                                 messages.data(idx, MessageListModel::ActorIdRole).toString(), me))
                continue;
            // Honor the sender's "Send silently" choice — same wire flag the
            // web client checks. Without this, a scheduled-silent or right-click
            // silent message would still pop a desktop toast on the recipient.
            if (messages.data(idx, MessageListModel::SilentRole).toBool()) continue;
            ToastItem it;
            it.title = messages.data(idx, MessageListModel::ActorNameRole).toString();
            // The text is converted to plain text only if THIS message is the one
            // shown (see raiseChatToast); a sensitive room never carries it at all.
            if (sensitive)
                it.text = QObject::tr("New message");
            else
                it.bodyHtml = messages.data(idx, MessageListModel::MessageTextRole).toString();
            it.gate.threadId = messages.data(idx, MessageListModel::ThreadIdRole).toInt();
            const MessageListModel::ToastFacts facts = messages.toastFactsAt(row);
            // "Mentions me": named, @all or a group -- or a reply to one of OUR
            // messages, which Talk treats as a mention too.
            it.gate.mentionsMe = talq::toastgate::mentionsUser(facts.messageParameters, me)
                || talq::toastgate::isReplyToUser(facts.replyToActorId, facts.replyToId,
                                                  it.gate.threadId, me);
            // The sound's kind (#187): named by name or answered, not @all or a group.
            it.gate.namesMe = talq::toastgate::namesUser(facts.messageParameters, me)
                || talq::toastgate::isReplyToUser(facts.replyToActorId, facts.replyToId,
                                                  it.gate.threadId, me);
            items.append(it);
        }
        if (items.isEmpty()) return;
        raiseChatToast(items, false, token, conversations.notificationLevelForToken(token),
                       conversations.conversationTypeForToken(token));
    });

    // Per chat: the newest message a catch-up has judged, so that the next look starts above
    // it (a sensitive room has no last message to anchor on). In memory only; it is a
    // floor, and losing it at restart just means the first look uses the unread count.
    auto catchUpSeen = std::make_shared<QHash<QString, int>>();

    // Notify on new messages in OTHER conversations
    auto announceUnread = [&messages, raiseToastOf, catchUpSeen](const ToastSource &from, const QString &me,
                                                                 const NewUnreadInfo &info) {
        const QString token = info.token;
        if (from.account.isEmpty() && token == messages.conversationToken()) return;
        // `info.lastMessage` is the server's own lastMessage.message for a room that is
        // not open (ConversationListModel::refresh <- Conversation::fromJson),
        // so it is what the sender TYPED: not HTML, not escaped. Stripping tags
        // here deleted whatever they had written between a "<" and a ">", and
        // running it through the HTML recipe would decode an "&amp;" they typed
        // literally. It goes to a PlainText popup label, so it is used as is.
        // (A {mention-...} / {file} placeholder still shows raw here; the catch-up
        // below, which reads the real messages, writes mentions as @name.)
        auto shortText = [](QString t) {
            if (t.length() > 80) t = t.left(80) + "...";
            return t;
        };
        // A sensitive room has no text to show (the model has already dropped
        // it): say that something arrived. `sensitive` comes from the room as
        // the server has just described it, not from a lookup in the old list.
        ToastItem cheap;
        cheap.title = info.name;
        cheap.text = info.sensitive ? QObject::tr("New message") : shortText(info.lastMessage);
        cheap.gate.threadId = info.threadId;
        // The room list shows only the LAST message, so a mention (or a reply to us)
        // that is not the last one is caught by the room's own unread-mention flag
        // turning on since the previous look.
        cheap.gate.mentionsMe = info.newUnreadMention
            || talq::toastgate::mentionsUser(info.messageParameters, me);
        // The sound's kind (#187): the direct-only flag turning on (a mention by name or an answer,
        // not @all), or the last message naming us.
        cheap.gate.namesMe = talq::chatsound::cheapNamesMe(info.newUnreadMentionDirect,
                                                          info.messageParameters, me);

        const int newUnread = info.unreadMessages - info.previousUnread;
        // The room list's last message is the user's own, written on another device (Talk counts it
        // as unread while the read marker is held behind it). It is never a popup: with nothing else
        // new there is nothing to say, and otherwise only the chat's real messages can tell what
        // else arrived. A chat on Never would judge the last message alone, so it stays quiet too.
        if (info.lastMessageOwn
            && (newUnread <= 1 || info.notificationLevel == talq::toastgate::Never)) {
            qInfo() << "NotificationManager: chat popup skipped -- the new message is our own";
            return;
        }
        if (!info.lastMessageOwn
            && !talq::toastgate::needsCatchUp(info.notificationLevel, info.sensitive,
                                              cheap.gate.mentionsMe,
                                              info.unreadMention && !info.newUnreadMention,
                                              newUnread, info.threadId)) {
            raiseToastOf(from, QVector<ToastItem>{cheap}, true, token, info.notificationLevel, info.type);
            return;
        }

        // The last message alone cannot decide this popup (see needsCatchUp): read the
        // room's newest messages -- without marking anything read -- and judge each.
        //
        // WHICH messages are new: Talk's unread count is the number of comment rows
        // after the read marker, so the new ones are the newest `newUnread` comments
        // from other people. Two anchors keep successive looks apart: a floor (the
        // newest message seen before -- the room list's previous last message, or
        // for a room that has none, the newest one an earlier look judged) and an
        // upper bound (the room list we are judging; a later message is the next look's).
        // A look that may have missed new messages (a full page that reached neither
        // the floor nor the count) falls back to what the room list said, as does a
        // failed read; a read that worked and found nothing worth a popup shows none.
        constexpr int kCatchUpMax = 50;
        const int wanted = qMin(newUnread, kCatchUpMax);
        if (newUnread > kCatchUpMax)
            qInfo() << "NotificationManager:" << newUnread << "new messages in one chat, judging the newest"
                    << kCatchUpMax;
        // Room for the system rows, reactions and our own messages that sit between them.
        const int limit = qBound(20, wanted * 2 + 10, 100);
        const QString seenKey = from.slot + QLatin1Char('|') + token;    // two accounts can be in the same chat
        const int floor = qMax(info.previousLastMessageId, catchUpSeen->value(seenKey, 0));
        from.api->fetchLatestMessages(token, limit,
            [from, raiseToastOf, catchUpSeen, seenKey, cheap, info, me, token, shortText, wanted, limit, floor]
            (bool ok, const QJsonArray &page, int) {
            if (!ok && from.api->property("talqClosing").toBool())
                return;      // cut off because its account comes on screen, which shows the message itself
            QVector<ToastItem> items;
            bool useCheap = !ok;
            if (ok) {
                // The read marker bounds the look: what is at or below it is read, and our own
                // messages after it (in the server's count) use up the count without a popup.
                const talq::toastgate::CatchUpResult r = talq::toastgate::catchUpMessages(
                    page, me, floor, info.lastMessageId, wanted, limit, info.lastReadMessage);
                if (r.highestId > 0)
                    catchUpSeen->insert(seenKey, qMax(catchUpSeen->value(seenKey, 0), r.highestId));
                for (const talq::toastgate::CatchUpMessage &m : r.messages) {
                    ToastItem it;
                    it.title = info.name;
                    it.text = info.sensitive ? QObject::tr("New message") : shortText(m.text);
                    it.gate = m.gate;
                    items.append(it);
                }
                if (!r.complete) {
                    qInfo() << "NotificationManager: chat page did not reach the previous message, "
                               "also judging by the room list";
                    useCheap = true;
                }
            }
            // The newest message, as the room list saw it -- never when it is our own: then only
            // what the read found is shown, and a failed read shows nothing (the number still does).
            if (useCheap && !info.lastMessageOwn)
                items.prepend(cheap);
            if (items.isEmpty()) {
                qInfo() << "NotificationManager: chat popup skipped -- nothing new worth a popup";
                return;
            }
            raiseToastOf(from, items, true, token, info.notificationLevel, info.type);
        });
    };
    QObject::connect(&conversations, &ConversationListModel::newUnreadMessage, &notifications,
                     [&api, &auth, announceUnread](const NewUnreadInfo &info) {
        announceUnread({&api, auth.slot(), {}}, auth.userId(), info);
    });

    // The accounts that are not on screen: their messages are announced as well, their calls ring, and their
    // unread numbers count.
    BackgroundAccounts otherAccounts(&auth);
    otherAccounts.setHideRule(&DebugLogSender::hideRuleFor);
    otherAccounts.setCountMutedChats(notifications.countMutedChats());
    window.setBackgroundAccounts(&otherAccounts);
    QObject::connect(&otherAccounts, &BackgroundAccounts::newUnread, &notifications,
                     [announceUnread](ApiClient *from, const QString &slot, const QString &account,
                                      const QString &userId, const NewUnreadInfo &info) {
        announceUnread({from, slot, account}, userId, info);
    });
    // Not on screen, so nothing else would tell of it before the account is opened.
    QObject::connect(&otherAccounts, &BackgroundAccounts::callMissed, &notifications,
                     [&notifications](const QString &slot, const QString &account, const QString &token,
                                      const QString &name, bool group) {
        notifications.notifyOtherAccount(name, (group ? QObject::tr("Missed group call on %1") : QObject::tr("Missed call on %1")).arg(account),
                                         slot + QLatin1Char('|') + token);
    });
    QObject::connect(&otherAccounts, &BackgroundAccounts::cameOnScreen, &conversations,
                     &ConversationListModel::takeAccount);
    const auto showUnread = [&conversations, &otherAccounts, &notifications]() {
        notifications.updateUnreadCount(conversations.totalUnread() + otherAccounts.totalUnread());
    };
    QObject::connect(&otherAccounts, &BackgroundAccounts::changed, &notifications, showUnread);

    // Incoming call detection
    QObject::connect(&conversations, &ConversationListModel::incomingCallDetected,
                     &callManager, [&callManager](const QString &name, const QString &token, int callFlag) {
        callManager.onIncomingCallDetected(name, token, callFlag);
    });

    // #77 -- a second call arriving while we're already in a call used to be
    // silently dropped. Now CallManager fires these: a "called while you were
    // busy" desktop toast for us, and a request to auto-reply "on another call"
    // to the caller (1:1 only) so they get a busy signal Talk otherwise lacks.
    QObject::connect(&callManager, &CallManager::busyIncomingCall, &notifications,
                     [&notifications, &pendingAddCallerToken, &pendingAddCallerName](const QString &name, const QString &token) {
        // #78 -- remember this caller so clicking the toast adds them to the call.
        pendingAddCallerToken = token;
        pendingAddCallerName = name;
        notifications.notify(name, QObject::tr("is calling — click to add them to your call"), true, token);
    });
    // #78 -- add-to-call outcome feedback.
    QObject::connect(&callManager, &CallManager::addToCallResult, &notifications,
                     [&notifications](bool ok, const QString &message) {
        // Feedback on the click the user just made, so DND still shows it.
        notifications.notifyFeedback(ok ? QObject::tr("Add to call") : QObject::tr("Add to call — failed"),
                                     message, false);
    });
    QObject::connect(&callManager, &CallManager::busyAutoReply, &api,
                     [&api, &callManager, &messages, &conversations, &window]
                     (const QString &token, const QString &text) {
        // The reply moves the read marker of the caller's room to it, past whatever is not
        // seen yet in its topics: it goes back below that, as after any own post.
        int markerBefore = 0;
        const quint64 ticket = messages.beginOwnPost(token, &markerBefore);
        // #80 -- tag the busy reply with the "talq/busy" marker so a TalQ caller
        // still ringing us recognises it (locale-independent) and plays the busy
        // tone; non-TalQ callers just see the text.
        api.sendChatMessage(token, text, &callManager,
                            [&messages, &conversations, win = QPointer<MainWindow>(&window),
                             token, ticket, markerBefore]
                            (bool ok, int messageId, const QString &) {
                                messages.ownPostDone(token, ticket);
                                if (ok) {
                                    messages.holdBackAfterOwnPost(token, 0, markerBefore, messageId);
                                    return;
                                }
                                // Not retried (a late busy reply is worse than none), but never
                                // silent: the caller was told nothing. Quiet, never a sound; the
                                // in-window toast when the notification is not shown (Do Not
                                // Disturb, notifications off), as MainWindow does.
                                QString room = conversations.displayNameForToken(token);
                                if (room.isEmpty()) room = token;
                                if (win)
                                    win->quietNotice(QObject::tr("Busy reply not sent"),
                                        QObject::tr("The automatic busy reply to %1 could not be sent.").arg(room));
                            },
                            QString() /*threadTitle*/, QStringLiteral("talq/busy"));
    });
    // #80 -- caller-side popup when the peer we're ringing is on another call.
    QObject::connect(&callManager, &CallManager::peerBusy, &notifications,
                     [&notifications](const QString &peerName) {
        // About the call the user is placing right now (the busy tone plays too).
        notifications.notifyFeedback(peerName, QObject::tr("is on another call"), true);
    });

    // "Call ended" desktop notification. callEnded fires once per terminal
    // teardown. Skip the user's OWN hang-up (they just clicked it); notify when
    // the call ends for another reason — peer left, connection lost after the
    // reconnect retries gave nothing, declined, no answer — so the call window
    // vanishing is never silent/confusing. alwaysSound=true shows it even if the
    // call window had focus; empty token keeps it a non-interactive toast.
    QObject::connect(&callManager, &CallManager::callEnded, &notifications,
                     [&notifications](const QString &reason) {
        const QString r = reason.toLower();
        if (r.contains("hung up") || r.contains("cancel")) return;
        QString msg;
        bool ownCall = true;
        if (r.contains("declined"))        msg = QObject::tr("Call declined.");
        else if (r.contains("no answer"))  msg = QObject::tr("No answer.");
        else if (r.contains("failed") || r.contains("ice")
                 || r.contains("pipeline") || r.contains("start"))
            msg = QObject::tr("Connection lost.");
        else {
            // Generic ending: an incoming ring nobody answered (ring timeout) or
            // the other side leaving. That arrives from outside, so it follows
            // Do Not Disturb like any other notification.
            msg = QObject::tr("The call ended.");
            ownCall = false;
        }
        // Declined / no answer / lost are feedback on a call the user placed or
        // was in, so DND still shows them (silently).
        if (ownCall)
            notifications.notifyFeedback(QObject::tr("Call ended"), msg, /*alwaysSound=*/true, QString());
        else
            notifications.notify(QObject::tr("Call ended"), msg, /*alwaysSound=*/true, QString());
    });

    // Screen-share reliability — surface the auto-retry + the give-up to the
    // user instead of a silent dead share (a field tester's report: "I clicked share
    // and nothing happened for ~30 s"). screenShareRetrying fires per bounded
    // auto-retry (so the user sees TalQ is working on it, not frozen);
    // screenShareFailed fires once after the retry budget is exhausted, with a
    // ready-to-show reason. Both are non-interactive toasts (empty token).
    QObject::connect(&callManager, &CallManager::screenShareRetrying, &notifications,
                     [&notifications]() {
        notifications.notifyFeedback(QObject::tr("Screen sharing"),
                                     QObject::tr("Still starting your screen share…"),
                                     /*alwaysSound=*/false, QString());
    });
    QObject::connect(&callManager, &CallManager::screenShareFailed, &notifications,
                     [&notifications](const QString &reason) {
        notifications.notifyFeedback(QObject::tr("Screen sharing"), reason,
                                     /*alwaysSound=*/true, QString());
    });
    // Camera fell back to the software (x264) encoder — let the user know once
    // why CPU may be higher (no usable hardware video encoder on this machine).
    QObject::connect(&callManager, &CallManager::softwareVideoEncoderNotice, &notifications,
                     [&notifications]() {
        // An automatic advisory, not a reply to anything the user did, so it
        // follows Do Not Disturb. The call surface keeps a persistent chip with
        // the same information.
        notifications.notify(QObject::tr("Video encoding"),
                             QObject::tr("Using software video encoding — your graphics "
                                         "encoder is unavailable; this may use more CPU."),
                             /*alwaysSound=*/false, QString());
    });

    // A call the SERVER rejected (e.g. HTTP 5xx on POST call/{token}) must never
    // be a silent drop. CallManager intercepts it and emits callFailed with a
    // plain-language title + message; show it as a prominent, must-dismiss
    // dialog so a non-technical user knows exactly what happened and what to do.
    QObject::connect(&callManager, &CallManager::callFailed, &window,
                     [&window](const QString &title, const QString &message) {
        QMessageBox::warning(&window, title, message);
    });

    // Tray unread count
    // "Count muted chats" (Settings > Notifications): whether a chat set to Never adds to
    // the unread numbers. Off by default. Set before the first refresh lands, and kept
    // in step when the user flips it.
    conversations.setCountMutedChats(notifications.countMutedChats());
    // Our own Nextcloud user id, for telling our messages from others' when working out how much of a
    // chat's unread number is in silenced topics (the login name ApiClient holds can differ).
    conversations.setSelfUserId(auth.userId());
    QObject::connect(&auth, &AuthManager::userInfoChanged, &conversations,
                     [&conversations, &auth]() { conversations.setSelfUserId(auth.userId()); });
    QObject::connect(&notifications, &NotificationManager::countMutedChatsChanged, &conversations,
                     [&conversations, &otherAccounts, &notifications]() {
        conversations.setCountMutedChats(notifications.countMutedChats());
        otherAccounts.setCountMutedChats(notifications.countMutedChats());
    });
    QObject::connect(&conversations, &ConversationListModel::totalUnreadChanged,
                     &notifications, showUnread);

    // bug 9 — a topic (thread) created by another member must appear LIVE in
    // the open room's TopicTabBar, not only after a manual room switch. The
    // thread list (ThreadListModel) was refreshed nowhere on incoming
    // activity. Refresh it on the same push/signaling signals as messages,
    // scoped to the OPEN room and rate-limited so a busy room doesn't spam
    // GET /chat/{token}. ThreadListModel persists its selected chip across the
    // model reset, so a live refresh won't drop the active topic.
    auto refreshOpenRoomThreads = [&threads](const QString &roomToken) {
        if (threads.conversationToken().isEmpty()) return;                       // no room open
        if (!roomToken.isEmpty() && threads.conversationToken() != roomToken)    // not the open room
            return;
        static qint64 lastThreadRefreshMs = 0;
        static bool trailingPending = false;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const qint64 wait = 4000 - (now - lastThreadRefreshMs);
        if (wait > 0) {                                                         // rate-limit
            // Defer instead of dropping: the event that is rate-limited away
            // is often the reply itself (it follows the push for the message
            // before it), and nothing else would refresh the chips until the
            // room's next activity.
            if (!trailingPending) {
                trailingPending = true;
                QTimer::singleShot(int(wait), &threads, [&threads]() {
                    trailingPending = false;
                    lastThreadRefreshMs = QDateTime::currentMSecsSinceEpoch();
                    if (!threads.conversationToken().isEmpty())
                        threads.refresh();
                });
            }
            return;
        }
        lastThreadRefreshMs = now;
        threads.refresh();
    };

    // Push events -> refresh
    QObject::connect(&push, &PushClient::pushReceived, &conversations, [&conversations, &messages, &seenSync, refreshOpenRoomThreads](const QString &type) {
        // A topic's seen point moved on another device: only that room's seen map is read again.
        if (seenSync.handlePush(type))
            return;
        qDebug() << "Push event received:" << type << "-- refreshing conversations + messages";
        conversations.refresh();
        messages.refresh();  // instant read status + new message pickup
        refreshOpenRoomThreads(QString());  // bug 9: open room's topic list (push carries no room token)
    });

    // HPB signaling chat events -> refresh. This is the channel the official
    // NC Talk client uses for instant chat updates (including read receipts).
    // On servers where notify_push is silent for chat (no events fire on the
    // /push/ws WebSocket), this is the only mechanism that delivers read-
    // marker advances without a follow-up message from the other party.
    QObject::connect(&signaling, &SignalingClient::chatRefreshNeeded,
                     &messages, [&messages, &conversations, refreshOpenRoomThreads](const QString &roomToken) {
        conversations.refresh();
        // Only refresh the open chat if the event is for that room — refreshing
        // a different room would just fetch+discard 50 messages of someone
        // else's conversation.
        if (messages.conversationToken() == roomToken) {
            messages.refresh();
            refreshOpenRoomThreads(roomToken);  // bug 9: open room's topic list
        }
    });

    // Start push + signaling after login (both fresh login AND session restore)
    auto startServices = [&auth, &conversations, &push, &signaling]() {
        if (auth.isLoggedIn()) {
            push.start();
            signaling.start();
            conversations.startAutoRefresh();
        } else {
            push.stop();
            signaling.stop();
            conversations.stopAutoRefresh();
        }
    };
    QObject::connect(&auth, &AuthManager::loggedInChanged, &conversations, startServices);
    QObject::connect(&auth, &AuthManager::restoringChanged, &conversations, [&auth, startServices]() {
        if (!auth.isRestoringSession() && auth.isLoggedIn())
            startServices();
    });

    // User status: UserStatusManager owns presence + heartbeat and, on
    // login, reverts a crash-stuck Talk 'call' status. Wired on both fresh
    // login and session restore (mirrors the push/signaling start path).
    QObject::connect(&auth, &AuthManager::loggedInChanged, &userStatus, [&auth, &userStatus]() {
        if (auth.isLoggedIn()) userStatus.onLoggedIn();
        else                   userStatus.onLoggedOut();
    });
    QObject::connect(&auth, &AuthManager::restoringChanged, &userStatus, [&auth, &userStatus]() {
        if (!auth.isRestoringSession() && auth.isLoggedIn())
            userStatus.onLoggedIn();
    });

    // Do Not Disturb stops everything that arrives from outside: no popups, no
    // chime, no incoming-call ring or call window, no phone caller card. Feedback
    // about what the user is doing right now (notifyFeedback) still shows, and
    // silently. Away deliberately does not do any of this.
    CtiService *ctiForDnd = window.ctiService();
    auto applyDnd = [&userStatus, &notifications, &callManager, ctiForDnd]() {
        // isDoNotDisturb(), not status() == Dnd: for the first ~20 s after launch
        // the status is still unknown (it reads Offline), and this answers with
        // what the last run knew, so a relaunch starts out quiet.
        const bool dnd = userStatus.isDoNotDisturb();
        notifications.setDoNotDisturb(dnd);
        callManager.setDoNotDisturb(dnd);
        if (ctiForDnd) ctiForDnd->setDoNotDisturb(dnd);
    };
    QObject::connect(&userStatus, &UserStatusManager::statusChanged, &notifications, applyDnd);
    applyDnd();
    // The Do Not Disturb we believe in can be stale: remembered from the last run
    // until the first status answer, or switched off on another device since the
    // 20 s status poll (the server cannot push a status change). Before
    // CallManager DROPS a call because of it, it re-reads the status here
    // (UserStatusManager::refreshThen: skipped if read moments ago, capped at a few
    // seconds). The answer lands in applyDnd via statusChanged first.
    callManager.setFreshStatusHook([&userStatus](std::function<void()> proceed) {
        userStatus.refreshThen(std::move(proceed));
    });

    // Free the server-side call participant on every clean exit so a
    // closed/quit/logged-out client never leaves "in a call" lingering.
    QObject::connect(&auth, &AuthManager::loggedInChanged, &callManager, [&auth, &callManager]() {
        if (!auth.isLoggedIn()) callManager.leaveCallBeacon();
    });
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &callManager, [&callManager]() {
        callManager.leaveCallBeacon();
    });
    // Put back a camera setting "Keep full frame rate in dim light" changed: the
    // camera keeps it after TalQ exits. Waits at most 2 s; if that runs out the
    // restore journal makes the next start do it.
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, []() {
        CameraExposurePriority::shutdown(2000);
    });

    // Restore session
    auth.tryRestore();

    // Debug monitor feed — pull cache stats from the real painters so the
    // [MEM-DETAIL] line in talq_debug.log reflects what's actually growing.
    QObject::connect(&debug, &DebugMonitor::updated, [&]() {
        debug.setMessageCount(messages.rowCount());
        debug.setConversationCount(conversations.rowCount());
        debug.setPendingRequests(api.pendingCount());
        debug.setEmojiCacheStats(EmojiData::pixmapCacheCount(),
                                 EmojiData::pixmapCacheBytes());
        if (auto *cp = window.chatPainter()) {
            debug.setChatAvatarStats(cp->avatarCacheCount(), cp->avatarCacheBytes());
            debug.setPreviewCacheCount(cp->previewCacheCount());
            debug.setPreviewCacheBytes(cp->previewCacheBytes());
            debug.setLayoutCacheStats(cp->layoutCacheCount(), cp->layoutCacheBytes());
            // Aggregate avatar count for the top-row UI shows chat-side cache.
            debug.setAvatarCacheCount(cp->avatarCacheCount());
        }
        if (auto *sb = window.sidebar()) {
            debug.setSidebarAvatarStats(sb->avatarCacheCount(), sb->avatarCacheBytes());
        }
    });

    // 0.51.15 TEMP shutdown diagnostics — reproduce the "process won't close on
    // Quit / blocks auto-update" hang headlessly: TALQ_TEST_QUIT=<seconds> fires
    // the same qApp->quit() the tray Quit does, and the [SHUTDOWN] trace brackets
    // teardown so we see whether exec() returns and the process then hangs in a
    // stack destructor. Remove once the hang is fixed.
    if (qEnvironmentVariableIsSet("TALQ_TEST_QUIT")) {
        const int s = qEnvironmentVariableIntValue("TALQ_TEST_QUIT");
        qInfo() << "[SHUTDOWN] TALQ_TEST_QUIT set — quitting in" << s << "s";
        QTimer::singleShot(s * 1000, qApp, []() {
            talq::armShutdownWatchdog(6);   // arm at the TRIGGER, before quit()
            qApp->quit();
        });
    }
    // Backstop: if some quit path reaches aboutToQuit without having armed the
    // watchdog at its trigger, arm it here so a wedged teardown still can't
    // keep the process alive. (Idempotent — a no-op if already armed.)
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, []() {
        talq::g_aboutToQuitSeen.store(true);
        qInfo() << "[SHUTDOWN] aboutToQuit — entering teardown";
        talq::armShutdownWatchdog(6);
    });

    // Housekeeping, a minute after startup and off the GUI thread: temp files an earlier session
    // left in %TEMP% -- a pasted image, a voice note, a copy of a file made for an upload. A normal
    // session removes its own once the share succeeded; this is what a crash, a refused upload or
    // a quit mid-upload leaves. By exact name shape and by age on BOTH clocks; TempFileLogic.h
    // lists what it never touches (the update installer above all; MainWindow sweeps spent
    // installers separately, InstallerSweep.h).
    QTimer::singleShot(60'000, &app, []() {
        (void)QtConcurrent::run([]() {
            const talq::TempSweepResult r = talq::sweepStaleTempFiles(
                QStandardPaths::writableLocation(QStandardPaths::TempLocation),
                QDateTime::currentSecsSinceEpoch());
            if (r.removed || r.failed)
                qInfo().noquote() << "TempSweep: removed" << r.removed << "stale temp file(s),"
                                  << (r.bytes / 1024) << "KiB;" << r.failed << "could not be removed";
        });
    });

    const int rc = app.exec();
    qInfo() << "[SHUTDOWN] app.exec() returned" << rc
            << "— running stack destructors (if the process hangs past here,"
               " a destructor is blocking)";
    TalqLog::syncToDisk();
    return rc;
}
