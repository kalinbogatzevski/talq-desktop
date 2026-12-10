#include "core/ScreenSharePipeline.h"
#include "core/MediaProxy.h"
#include "core/TurnList.h"
#include "core/VideoEncoderUtil.h"
#include "core/WebrtcbinInputSync.h"
#include "core/KeyframePolicy.h"
#include <gst/rtp/rtp.h>
#include <gst/app/app.h>
#include <cstring>      // memcpy (WGC frame copy)
#include <thread>
#include <chrono>
#include <QPointer>
#include <QApplication>
#include <QDebug>
#include <QPointer>
#include <QRegularExpression>
#include <QScreen>
#include <QUrl>

#ifdef Q_OS_WIN
#include <windows.h>   // MonitorFromPoint / HMONITOR / HWND

// --- Windows Graphics Capture bridge (talq_wgc.dll) ---------------------
// Single-window capture needs WGC, whose WinRT headers ship only with the
// MSVC/Win11-SDK toolchain — the MinGW GStreamer TalQ links against has no
// WGC, so d3d11screencapturesrc can't honour a window-handle. talq_wgc.dll
// is built separately with MSVC (native/wgc/) and loaded HERE at runtime.
// Only this plain-C boundary crosses the MSVC<->MinGW line; frame bytes are
// copied inside the callback, so no heap object is owned across it.
namespace {
extern "C" {
    typedef void (*talq_wgc_frame_cb)(void *user, const unsigned char *bgra,
                                      int width, int height, int stride);
    typedef int   (*pfn_wgc_available)(void);
    typedef void *(*pfn_wgc_start_window)(HWND hwnd, talq_wgc_frame_cb cb,
                                          void *user, int show_border);
    typedef void *(*pfn_wgc_start_monitor)(HMONITOR mon, talq_wgc_frame_cb cb,
                                           void *user, int show_border);
    typedef void  (*pfn_wgc_stop)(void *s);
}
pfn_wgc_available     g_wgc_available    = nullptr;
pfn_wgc_start_window  g_wgc_start        = nullptr;
pfn_wgc_start_monitor g_wgc_start_monitor= nullptr;   // null on older DLLs → DXGI fallback
pfn_wgc_stop          g_wgc_stop         = nullptr;

// Load + resolve talq_wgc.dll once. Returns true iff window capture is usable
// (DLL present, all three entry points resolved, WGC supported by the OS).
bool ensureWgcLoaded()
{
    static bool tried = false;
    static bool ok    = false;
    if (tried) return ok;
    tried = true;
    HMODULE h = LoadLibraryW(L"talq_wgc.dll");
    if (!h) {
        qWarning() << "ScreenSharePipeline: talq_wgc.dll not found — single-"
                      "window capture unavailable (monitor share still works)";
        return false;
    }
    g_wgc_available = reinterpret_cast<pfn_wgc_available>(
        reinterpret_cast<void *>(GetProcAddress(h, "talq_wgc_available")));
    g_wgc_start = reinterpret_cast<pfn_wgc_start_window>(
        reinterpret_cast<void *>(GetProcAddress(h, "talq_wgc_start_window")));
    // Monitor capture is OPTIONAL (added later) — resolve but don't require it,
    // so an older talq_wgc.dll still gives window capture and falls back to DXGI
    // for monitors.
    g_wgc_start_monitor = reinterpret_cast<pfn_wgc_start_monitor>(
        reinterpret_cast<void *>(GetProcAddress(h, "talq_wgc_start_monitor")));
    g_wgc_stop = reinterpret_cast<pfn_wgc_stop>(
        reinterpret_cast<void *>(GetProcAddress(h, "talq_wgc_stop")));
    if (!g_wgc_available || !g_wgc_start || !g_wgc_stop) {
        qWarning() << "ScreenSharePipeline: talq_wgc.dll missing entry points";
        return false;
    }
    if (!g_wgc_available()) {
        qWarning() << "ScreenSharePipeline: WGC not supported on this OS";
        return false;
    }
    ok = true;
    qInfo() << "ScreenSharePipeline: talq_wgc.dll loaded — WGC window capture ready";
    return true;
}
}  // namespace
#endif

ScreenSharePipeline::ScreenSharePipeline(QObject *parent)
    : QObject(parent)
    , m_previewProvider(new VideoFrameProvider(this))
{
    // Negotiation watchdog — 10 s from start() to "subscriber-side ICE
    // connected". If we don't get there the share has silently failed
    // (#134 "stream doesn't always start" pattern: SDP exchanged but the
    // wire never carries decodable frames). Surface a clear error so the
    // UI shows a failure instead of an apparently-active share that's
    // dead on the wire.
    m_startWatchdog.setSingleShot(true);
    m_startWatchdog.setInterval(10000);
    connect(&m_startWatchdog, &QTimer::timeout, this, [this]() {
        if (m_iceReachedConnected) return;
        qWarning() << "ScreenSharePipeline: start watchdog fired — "
                      "ICE didn't reach connected within 10 s. "
                      "Emitting error so CallManager tears down + the UI "
                      "shows a clear failure.";
        emit error(QStringLiteral(
            "Screen sharing didn't start (ICE never connected). "
            "Try sharing again."));
    });

    // Capture-frame watchdog (#2): 6 s from start() to the first captured
    // frame. d3d11screencapturesrc (WGC) can connect ICE but never emit a
    // buffer if it failed to attach to the window; this catches that
    // distinct failure mode (silent "Starting remote screen share…"
    // forever on the receiver). Cleared on the first frame via the pad
    // probe below.
    m_frameWatchdog.setSingleShot(true);
    m_frameWatchdog.setInterval(6000);
    connect(&m_frameWatchdog, &QTimer::timeout, this, [this]() {
        if (m_firstFrameSeen.load()) return;
        qWarning() << "ScreenSharePipeline: capture produced NO frames within "
                      "6 s — the capture source failed to attach to the "
                      "target. Surfacing error for retry.";
        emit error(QStringLiteral(
            "Screen sharing didn't start (no frames captured). "
            "Try sharing again, or pick a different window/screen."));
    });

    // Outbound-RTP confirmation poller. Frames reaching the encoder
    // (m_frameWatchdog) only proves CAPTURE works; it does NOT prove anything
    // left the machine. webrtcbin's outbound-rtp "packets-sent" is the
    // publisher-observable proof that media is actually on the wire to the MCU
    // — the SDP answer alone is not (verified vs the spreed client + Janus
    // docs). Poll every 500 ms; two consecutive rises → emit mediaFlowing().
    m_statsTimer.setInterval(500);
    connect(&m_statsTimer, &QTimer::timeout, this,
            &ScreenSharePipeline::pollOutboundRtp);

    // WGC emits on screen damage, so a still image can leave the encoder idle.
    // Repeat its most recent frame at 5 fps without waiting for another WGC
    // callback. The timer only runs for WGC (window or monitor), not DXGI.
    m_wgcRepeatTimer.setInterval(200);
    connect(&m_wgcRepeatTimer, &QTimer::timeout, this, [this]() {
        if (!m_wgcAppsrc || m_shuttingDown.load()) return;
        std::lock_guard<std::mutex> lock(m_wgcFrameMutex);
        if (!m_wgcLastFrame ||
            g_get_monotonic_time() - m_wgcLastPushUs < 200000) return;
        GstBuffer *copy = gst_buffer_copy(m_wgcLastFrame);
        if (!copy) return;
        // appsrc timestamps at push time; a saved frame's old timestamp must
        // not make the duplicate late or reorder it behind a fresh callback.
        GST_BUFFER_PTS(copy) = GST_CLOCK_TIME_NONE;
        GST_BUFFER_DTS(copy) = GST_CLOCK_TIME_NONE;
        gst_app_src_push_buffer(GST_APP_SRC(m_wgcAppsrc), copy);
        m_wgcLastPushUs = g_get_monotonic_time();
    });
}

GstPadProbeReturn ScreenSharePipeline::onCaptureBuffer(GstPad *, GstPadProbeInfo *,
                                                       gpointer userData)
{
    auto *self = static_cast<ScreenSharePipeline *>(userData);
    if (self && !self->m_firstFrameSeen.exchange(true)) {
        qInfo() << "ScreenSharePipeline: first captured frame seen — "
                   "capture source attached OK";
    }
    return GST_PAD_PROBE_OK;
}

ScreenSharePipeline::~ScreenSharePipeline()
{
    // Mark dead BEFORE teardown so any in-flight get-stats promise callback
    // that hops to the main thread after us sees the token false and bails
    // instead of touching freed members (destruction is main-thread, same as
    // the token check, so the two are serialized).
    if (m_alive) m_alive->store(false);
    stop();
}

bool ScreenSharePipeline::start(const QString &stunServer, const QList<TurnServer> &turnServers,
                                int monitorIndex, quintptr windowHandle)
{
    if (m_running) return false;

    m_pipeline = gst_pipeline_new(nullptr);
    m_webrtcbin = gst_element_factory_make("webrtcbin", nullptr);
    // 1.2.1 -- its input clocksync off, as for the camera publisher (see the header).
    talq::disableWebrtcbinInputClocksync(m_webrtcbin, "ScreenSharePipeline");

    if (!m_pipeline || !m_webrtcbin) {
        // m_webrtcbin (if created — created at :162) isn't bin-added until
        // the gst_bin_add_many below (:605/:612), after this check, so it's
        // still a floating ref here whenever m_pipeline itself failed to
        // construct. cleanup() only nulls m_webrtcbin (:957) without
        // unreffing it — it assumes the pipeline already owns it — so drop
        // it here or it leaks. Nulled, not just unreffed: cleanup() also
        // calls g_signal_handlers_disconnect_by_data(m_webrtcbin, this)
        // (:867) first, which would touch a freed element if we merely
        // unreffed. Same rationale as the element-construction bail-out at
        // :437-471 and the !screenSrc bail-out below.
        if (m_webrtcbin) { gst_object_unref(m_webrtcbin); m_webrtcbin = nullptr; }
        emit error("Failed to create screen share pipeline elements");
        cleanup();
        return false;
    }

    if (!stunServer.isEmpty()) {
        QString gstStun = stunServer;
        if (gstStun.startsWith("stun:") && !gstStun.startsWith("stun://"))
            gstStun.replace("stun:", "stun://");
        g_object_set(m_webrtcbin, "stun-server", gstStun.toUtf8().constData(), nullptr);
    }
    g_object_set(m_webrtcbin, "bundle-policy",
                 GST_WEBRTC_BUNDLE_POLICY_MAX_BUNDLE, nullptr);

    // Point media at the machine's HTTP proxy, if it has one. webrtcbin hands
    // this to libnice, where it has exactly ONE consumer: the TURN-over-TCP
    // socket (agent_create_tcp_turn_socket). So it is purely ADDITIVE -- it
    // makes a TURN/TCP relay candidate reachable on a network that blocks UDP,
    // and touches nothing about the UDP candidates, so ICE still takes the
    // cheaper direct path wherever one still works.
    //
    // Deliberately NOT paired with ice-transport-policy=relay: libnice's
    // force-relay is fail-closed, so on a machine where UDP was working that
    // would throw away every working candidate and leave the call with none if
    // the proxy refused the CONNECT.
    //
    // Set BEFORE add-turn-server and before gathering starts: gstwebrtc
    // resolves the proxy host asynchronously, and a TURN/TCP socket created
    // before that resolution lands would be built without the proxy.
    {
        QStringList allTurnUrls;
        for (const auto &t : turnServers)
            allTurnUrls += t.urls;
        const QString mediaProxy = talq::mediaHttpProxyUrlForTurn(allTurnUrls);
        if (!mediaProxy.isEmpty()) {
            qDebug() << "ScreenSharePipeline: media HTTP proxy:"
                     << talq::maskProxyCredentials(mediaProxy);
            g_object_set(m_webrtcbin, "http-proxy",
                         mediaProxy.toUtf8().constData(), nullptr);
        }
    }

    // Disable ICE-TCP gathering -- see PublishPipeline.cpp's ice-agent block
    // for the full rationale (Janus runs ICE-TCP disabled cluster-wide;
    // libnice unconditionally rejects TCP-transport remote candidates either
    // way, so gathering them here is guaranteed-useless dead weight).
    {
        GObject *iceAgent = nullptr;
        g_object_get(m_webrtcbin, "ice-agent", &iceAgent, nullptr);
        if (iceAgent) {
            g_object_set(iceAgent, "ice-tcp", FALSE, nullptr);
            g_object_unref(iceAgent);
        }
    }

    // TURN relays: the shared budgeted plan -- see PublishPipeline.cpp's TURN
    // block and TurnListPolicy.h (at most 8 libnice relays, every POP kept).
    const talq::GstTurnList turnList = talq::gstTurnList(turnServers);
    for (qsizetype i = 0; i < turnList.uris.size(); ++i) {
        gboolean ret = FALSE;
        g_signal_emit_by_name(m_webrtcbin, "add-turn-server", turnList.uris.at(i).constData(), &ret);
        if (!ret)
            qWarning() << "ScreenSharePipeline: webrtcbin rejected TURN relay" << turnList.logUris.at(i);
    }

    // Screen capture source. Two real Windows bugs the previous wiring hit:
    //
    //  - Window capture: `d3d11screencapturesrc` only honors `window-handle`
    //    when `capture-api=1` (Windows Graphics Capture). In the default
    //    DXGI mode it captures a monitor and silently ignores the HWND →
    //    the picker said "this window", the peer saw a monitor.
    //
    //  - Monitor capture: `dx9screencapsrc`'s `monitor` is the DXGI output
    //    index, which does NOT match `QApplication::screens()` order on
    //    multi-monitor Windows → picking "Screen 2" could share Screen 1.
    //    Target by HMONITOR instead (stable physical identifier), derived
    //    from the chosen Qt screen's geometry via `MonitorFromPoint`.
    GstElement *screenSrc = nullptr;

    // Harness override: synthetic capture for talq-call-test (no real desktop
    // session, no HWND). videotestsrc emits a bouncing-ball pattern that
    // changes frame-to-frame, so the wire payload is encodable, decodable,
    // and visually distinct from a frozen black frame on the receiver side.
    // The pipeline graph downstream of the source is identical to a real
    // desktop capture.
    if (qEnvironmentVariableIsSet("TALQ_SS_TESTSRC")) {
        screenSrc = gst_element_factory_make("videotestsrc", nullptr);
        if (screenSrc) {
            g_object_set(screenSrc,
                         "is-live", TRUE,
                         "pattern", 18 /* ball — moves frame-to-frame */,
                         nullptr);
            qInfo() << "ScreenSharePipeline: TALQ_SS_TESTSRC=1 — synthetic "
                       "videotestsrc replacing desktop capture";
        }
    }

#ifdef Q_OS_WIN
    if (!screenSrc && windowHandle != 0 && ensureWgcLoaded()) {
        // Single-WINDOW capture via WGC (talq_wgc.dll). The DLL delivers BGRA
        // frames on its own capture thread; onWgcFrame() pumps them into this
        // appsrc, which then feeds the SAME convert/scale/encode/webrtc chain
        // as a monitor capture. The capture SESSION is started after the
        // pipeline reaches PLAYING (below), so the first frames have a live
        // pipeline to flow into. This replaces the old d3d11screencapturesrc
        // window-handle path, which on MinGW gstd3d11 (no WGC) silently
        // captured a whole monitor — the "window share shows full screen" bug.
        m_wgcAppsrc = gst_element_factory_make("appsrc", "wgc-appsrc");
        if (m_wgcAppsrc) {
            g_object_set(m_wgcAppsrc,
                         "is-live",      TRUE,
                         "do-timestamp", TRUE,
                         "format",       GST_FORMAT_TIME,
                         "max-bytes",    (guint64)(16 * 1024 * 1024),
                         "block",        FALSE,   // never stall the WGC thread
                         nullptr);
            gst_util_set_object_arg(G_OBJECT(m_wgcAppsrc), "stream-type", "stream");
            screenSrc = m_wgcAppsrc;
            qInfo().nospace() << "ScreenSharePipeline: window capture via WGC "
                              << "(talq_wgc.dll) hwnd=" << (quintptr)windowHandle;
        }
    }

    // A monitor share targets a screen by HMONITOR. Guarded to windowHandle==0
    // so a window share whose WGC path failed above does NOT silently fall back
    // to capturing a monitor (it hits the clear "window capture unavailable"
    // error below instead — never the wrong-surface bug).
    if (!screenSrc && windowHandle == 0) {
        const auto screens = QApplication::screens();
        HMONITOR hMon = nullptr;
        if (monitorIndex >= 0 && monitorIndex < screens.size()) {
            const QPoint tl = screens[monitorIndex]->geometry().topLeft();
            // +1,+1 to avoid the edge case where a top-left pixel sits on
            // the boundary between two monitors.
            POINT p{ tl.x() + 1, tl.y() + 1 };
            hMon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);
        }
        if (hMon) {
            // Prefer WGC for monitor capture too: it is adapter-AGNOSTIC, so it
            // works on hybrid-GPU laptops where DXGI Desktop Duplication
            // (d3d11screencapturesrc) fails with DXGI_ERROR_UNSUPPORTED because
            // the monitor is driven by a different GPU than the one TalQ runs on
            // (field-confirmed 2026-06-04, 2-GPU laptop). Fall back to DXGI when
            // WGC or the monitor entry point is unavailable (older OS / DLL).
            if (ensureWgcLoaded() && g_wgc_start_monitor) {
                m_wgcAppsrc = gst_element_factory_make("appsrc", "wgc-appsrc");
                if (m_wgcAppsrc) {
                    g_object_set(m_wgcAppsrc,
                                 "is-live",      TRUE,
                                 "do-timestamp", TRUE,
                                 "format",       GST_FORMAT_TIME,
                                 "max-bytes",    (guint64)(16 * 1024 * 1024),
                                 "block",        FALSE,
                                 nullptr);
                    gst_util_set_object_arg(G_OBJECT(m_wgcAppsrc), "stream-type", "stream");
                    screenSrc = m_wgcAppsrc;
                    m_wgcMonitor = (quintptr)hMon;   // capture started post-PLAYING
                    qInfo().nospace() << "ScreenSharePipeline: monitor capture via WGC "
                                      << "(talq_wgc.dll) hMon=" << (quintptr)hMon
                                      << " (Qt screen index " << monitorIndex << ")";
                }
            }
            if (!screenSrc) {
                // DXGI Desktop Duplication fallback (single-GPU / pre-WGC OS).
                screenSrc = gst_element_factory_make("d3d11screencapturesrc", nullptr);
                if (screenSrc) {
                    g_object_set(screenSrc,
                                 "monitor-handle",
                                 (guint64)(quintptr)hMon,
                                 "show-cursor", TRUE, nullptr);
                    qInfo() << "ScreenSharePipeline: monitor capture via DXGI HMONITOR"
                            << (quintptr)hMon
                            << "(Qt screen index" << monitorIndex << ")";
                }
            }
        }
    }
#endif

    if (!screenSrc) {
        // d3d11screencapturesrc unavailable / refused to construct. The
        // older fallbacks (dx9screencapsrc, gdiscreencapsrc) interpret
        // `monitor` as a DXGI index that does NOT match QApplication
        // ordering, and neither of them can honor a window-handle — so
        // a window-share request would silently turn into a monitor
        // capture of the wrong screen (a field report: "sharing one and the
        // same display no matter what is selected", #134). We surface
        // a clear error instead. If d3d11screencapturesrc is the only
        // path that reliably honors the user's pick, missing it is a
        // deploy problem we need to know about.
        // Reworded 2026-06-04: the talq_wgc.dll ships in the build, so a failure
        // here is the OS lacking Windows Graphics Capture (old Win10 / LTSC), not
        // a missing component — don't blame "this build". Monitor capture now
        // tries WGC then DXGI, so reaching here means both failed.
        const QString why = (windowHandle != 0)
            ? "Single-window sharing needs Windows Graphics Capture, which this "
              "version of Windows doesn't support. Update Windows, or share your "
              "whole screen instead."
            : "Couldn't start screen capture on this system. Try sharing a single "
              "window instead, or update your graphics drivers.";
        qWarning() << "ScreenSharePipeline:" << why;
        // m_webrtcbin (created at :162) isn't bin-added until the
        // gst_bin_add_many further down (:605/:612) — nothing constructed
        // between here and there (capQueue et al. are built AFTER this
        // check) is bin-added yet either, but nothing else exists yet at
        // this point in start() to leak: screenSrc is null by construction
        // of this branch, and on the WGC paths m_wgcAppsrc only aliases a
        // non-null screenSrc, so it's null here too. m_webrtcbin is
        // therefore the only floating ref to drop. cleanup() only nulls it
        // (:957) without unreffing, and disconnects its signal handlers
        // (:867) before that null runs, so it must be nulled here too, not
        // just unreffed, or cleanup() would touch a freed pointer. Same
        // rationale as the element-construction bail-out at :437-471 above.
        if (m_webrtcbin) { gst_object_unref(m_webrtcbin); m_webrtcbin = nullptr; }
        emit error(why);
        cleanup();
        return false;
    }
    // Remember the capture source so cleanup() can halt it before releasing the
    // webrtcbin request pad (borrowed pointer — the pipeline owns it).
    m_screenSrc = screenSrc;

    // Chain: screenSrc -> queue(leaky) -> videoconvert -> videoscale ->
    //        scaleCaps(<= m_capW x m_capH) -> encoder -> [h264parse] ->
    //        pay -> capsfilter(ssrc). Capture is downscaled to a cap
    //        (default 1080p) BEFORE encode: a native 4K raw frame is
    //        ~38 MB and the unbounded native-res capture/convert/encoder
    //        pools ballooned RAM ~400 MB the instant sharing started (and
    //        forced real-time 4K H264). The cap is settable via
    //        setQualityCap() so the quality switch can stop()->start() at
    //        a higher resolution on demand. The leaky queue bounds the
    //        raw-frame backlog. Hardware H264 preferred, software VP8
    //        last-resort fallback.
    GstElement *capQueue     = gst_element_factory_make("queue", nullptr);
    GstElement *vscale       = gst_element_factory_make("videoscale", nullptr);
    GstElement *scaleCaps    = gst_element_factory_make("capsfilter", nullptr);
    GstElement *videoConvert = gst_element_factory_make("videoconvert", nullptr);
    GstElement *ssrcFilter   = gst_element_factory_make("capsfilter", nullptr);
    // 0.41.1-beta — self-preview tee. After the encode-side downscale
    // (scaleCaps) we split into the encoder branch (existing) + a
    // preview branch (queue→convert→appsink). The preview frames feed
    // m_previewProvider so the user sees a live thumbnail of what
    // they're actually broadcasting. Construct-tolerant: if any of
    // these factory_make() returns nullptr the share still works,
    // just without the self-preview tile.
    GstElement *previewTee     = gst_element_factory_make("tee",          nullptr);
    GstElement *previewQueue   = gst_element_factory_make("queue",        nullptr);
    GstElement *previewConvert = gst_element_factory_make("videoconvert", nullptr);
    m_previewAppsink           = gst_element_factory_make("appsink",      "share-preview-sink");
    bool useH264 = false;
    // m_forceSwEncoder (set by CallManager pre-start) skips the HW ladder for
    // THIS share: a re-share inside the HW-session release window / a confirm-
    // timeout retry must not re-open the still-freeing qsv/mf session — it
    // accepts frames but encodes nothing (packets-sent pinned in the RTP
    // confirm poll below). m_encoderDesc then reads "… x264enc · sw" so the
    // field log shows the fallback fired.
    GstElement *venc = makeWebrtcVideoEncoder(/*screen=*/true, m_initBitrate,
                                              &useH264, &m_videoParser,
                                              &m_encoderDesc, nullptr,
                                              /*forceSoftware=*/m_forceSwEncoder);
    GstElement *pay = venc ? gst_element_factory_make(
                                 useH264 ? "rtph264pay" : "rtpvp8pay", nullptr)
                           : nullptr;
    // H264: pin the encoder output to Constrained Baseline, same as the camera
    // path (PublishPipeline) and for the same reason — the HW encoders
    // (qsv/nv/mf) default to High/Main, which a strict receiver can't decode.
    // ScreenSharePipeline never did this (unlike the camera path), so a
    // screen-share to a strict receiver risks a black/undecodable stream.
    GstElement *profileCaps = (venc && useH264) ? gst_element_factory_make(
                                 "capsfilter", nullptr) : nullptr;
    if (profileCaps) {
        GstCaps *pc = gst_caps_from_string("video/x-h264,profile=constrained-baseline");
        g_object_set(profileCaps, "caps", pc, nullptr);
        gst_caps_unref(pc);
    }

    if (!videoConvert || !venc || !pay || !ssrcFilter
        || !capQueue || !vscale || !scaleCaps || (useH264 && !profileCaps)) {
        // Not bin-added yet (that happens below) → drop floating refs BEFORE
        // emit error(...) (reordered from emit-then-unref): error is
        // connected non-queued to a lambda that calls stopScreenShare(), so
        // unreffing first avoids exposing any reentrancy window to a
        // half-torn-down block. Matches the unref-then-emit ordering already
        // used at the three PublishPipeline sites.
        // cleanup() deliberately never unrefs m_screenSrc, m_previewAppsink,
        // or m_webrtcbin — it assumes all three are already pipeline-owned by
        // the time it runs, which holds on every OTHER path but not this one.
        for (GstElement *e : { capQueue, vscale, scaleCaps, videoConvert,
                               venc, m_videoParser, profileCaps, pay, ssrcFilter,
                               previewTee, previewQueue, previewConvert })
            if (e) gst_object_unref(e);
        m_videoParser = nullptr;
        if (m_previewAppsink) { gst_object_unref(m_previewAppsink); m_previewAppsink = nullptr; }
        // screenSrc, m_screenSrc, and (on the WGC paths) m_wgcAppsrc all alias
        // the SAME element (assigned at :357 and, for WGC, :267/:305) — only
        // one floating ref exists regardless of which capture path built it.
        // Unref once, then null every handle so none dangles.
        if (screenSrc) gst_object_unref(screenSrc);
        screenSrc = nullptr;
        m_screenSrc = nullptr;
        m_wgcAppsrc = nullptr;
        // m_webrtcbin (created at :162) isn't bin-added until :570/:577,
        // after this check. cleanup() only nulls it (:922) without
        // unreffing, and disconnects its signal handlers (:831) before that
        // null runs — so it MUST be nulled here too, not just unreffed, or
        // cleanup() would dereference a freed pointer.
        if (m_webrtcbin) { gst_object_unref(m_webrtcbin); m_webrtcbin = nullptr; }
        emit error("Failed to create screen share encoding elements");
        cleanup();
        return false;
    }
    // Bound the raw-frame backlog (4K BGRA ≈ 38 MB/buffer) and cap the
    // capture resolution before encode. Range caps + fixed PAR let a
    // smaller screen pass through untouched while a 4K screen scales down
    // to fit the cap, aspect preserved.
    g_object_set(capQueue, "leaky", 2 /* downstream */,
                 "max-size-buffers", 3, "max-size-bytes", (guint)0,
                 "max-size-time", (guint64)0, nullptr);
    // Screen TEXT survives a downscale only with a proper multi-tap filter:
    // videoscale's default bilinear (2-tap) decimator effectively drops /
    // pair-averages rows, which field-reads as "interlaced" / vertical detail
    // missing / unreadable fonts whenever a hi-DPI monitor share is scaled to
    // the quality cap (Kalin→a tester 2026-07-08). Lanczos is the community-proven
    // quality scaler for screen content; a frame already within the cap
    // (native share) passes through untouched either way.
    gst_util_set_object_arg(G_OBJECT(vscale), "method", "lanczos");
    {
        const QString capStr = QStringLiteral(
            // width/height stepped by 2 (EVEN only): an app WINDOW is an
            // arbitrary native size, and an ODD dimension is invalid H.264 4:2:0
            // — Intel QSV rejects it (MFXVideoENCODE_Query ->
            // MFX_WRN_INCOMPATIBLE_VIDEO_PARAM) and the REMOTE decoder can't
            // render it (Kalin's Intel-QSV app-share showed NOTHING on a tester's
            // AMD receiver while full-screen worked — field 2026-06-18).
            // videoscale negotiates to the nearest even size, so the encoder
            // always gets a valid frame regardless of the window's real size.
            // interlace-mode pinned progressive: capture frames ARE progressive
            // (WGC/DXGI), but making it contractual on the encoder input means
            // the H264 stream can never be flagged interlaced downstream — a
            // deinterlacing receiver would halve vertical detail (the exact
            // "interlace-look" failure class).
            "video/x-raw,width=(int)[2,%1,2],height=(int)[2,%2,2],"
            "pixel-aspect-ratio=1/1,interlace-mode=(string)progressive")
            .arg(m_capW).arg(m_capH);
        GstCaps *cap = gst_caps_from_string(capStr.toUtf8().constData());
        g_object_set(scaleCaps, "caps", cap, nullptr);
        gst_caps_unref(cap);
        m_scaleCaps = scaleCaps;   // borrowed ref for LIVE setQualityCap()
        qInfo().nospace() << "ScreenSharePipeline: capture capped to "
                          << m_capW << "x" << m_capH << " before encode";
    }

    qDebug().nospace() << "ScreenSharePipeline: encoder = " << m_encoderDesc;
    m_videoEncoder = venc;     // for rtpgccbwe live bitrate
    m_useH264 = useH264;
    // Lift the encoder's peak ceiling to the server screen cap (m_maxBitrate,
    // ~12 Mbps). The factory sets max-bitrate = the START bitrate (8 Mbps),
    // but onGccBitrate() drives `bitrate` up to m_maxBitrate — a VBR target
    // ABOVE the configured max is an invalid encoder state (Intel VPL rejects
    // the reconfigure), so the live raise could silently fail to stick.
    // Guarded: x264enc has no max-bitrate property (its VBV handles bursts).
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(venc), "max-bitrate"))
        g_object_set(venc, "max-bitrate", (guint)(m_maxBitrate / 1000), nullptr);

    // Periodic IDR backstop (see KeyframePolicy.h). A shared screen that lost a
    // packet stayed corrupted indefinitely while the screen was STATIC: the
    // picture is only resent when it changes, so nothing ever repaired the
    // damaged reference. The receiver already asks — SubscribePipeline sends a
    // PLI at 0.5/1.5/3 s then every 5 s — but there is NO GstForceKeyUnit
    // handler anywhere in this pipeline, so an inbound request has no path to
    // this encoder. The sender must therefore guarantee the repair itself.
    //
    // The GOP property name is NOT portable: x264enc exposes `key-int-max`,
    // nvh264enc and qsvh264enc expose `gop-size`. A blind g_object_set would
    // silently no-op on whichever encoder we cannot test locally — i.e.
    // reproduce this very bug on someone else's machine — so probe for each
    // name and log which one bound.
    {
        const int gop = talq::keyframeIntervalFrames(m_shareFps, 3);
        if (gop > 0) {
            GObjectClass *k = G_OBJECT_GET_CLASS(venc);
            const char *prop = nullptr;
            if (g_object_class_find_property(k, "key-int-max"))   prop = "key-int-max";
            else if (g_object_class_find_property(k, "gop-size")) prop = "gop-size";
            if (prop) {
                g_object_set(venc, prop, (gint)gop, nullptr);
                qInfo().nospace() << "ScreenSharePipeline: periodic IDR every "
                                  << gop << " frames (~3 s at " << m_shareFps
                                  << " fps) via " << prop;
            } else {
                qWarning() << "ScreenSharePipeline: encoder exposes neither "
                              "key-int-max nor gop-size — NO periodic IDR backstop; "
                              "a corrupted static share cannot self-repair";
            }
        }
    }

    if (useH264) {
        // Repeat SPS/PPS before every IDR so subscribers that join the SFU
        // after the first keyframe still decode; zero-latency aggregation.
        g_object_set(m_videoParser, "config-interval", -1, nullptr);
        g_object_set(pay, "aggregate-mode", 1 /* zero-latency */,
                     "config-interval", -1, nullptr);
    }

    // SSRC capsfilter
    guint32 videoSsrc = g_random_int();
    g_object_set(pay, "ssrc", videoSsrc, "pt", 96, nullptr);
    // TWCC seq numbers on the wire, same id as codec-preferences below.
    // Only advertise extmap in SDP if this actually succeeds (SDP/wire
    // must agree or GCC starves).
    bool twccActive = false;
    {
        GstRTPHeaderExtension *twcc =
            gst_rtp_header_extension_create_from_uri(kTwccUri);
        if (twcc) {
            gst_rtp_header_extension_set_id(twcc, kTwccExtId);
            g_signal_emit_by_name(pay, "add-extension", twcc);
            gst_object_unref(twcc);
            twccActive = true;
            qDebug() << "ScreenSharePipeline: TWCC ext id" << kTwccExtId
                     << "added to payloader";
        } else {
            qWarning() << "ScreenSharePipeline: rtphdrexttwcc unavailable — "
                          "send-side adaptive bitrate disabled";
        }
    }
    {
        GstCaps *ssrcCaps = gst_caps_from_string("application/x-rtp");
        gst_caps_set_simple(ssrcCaps, "ssrc", G_TYPE_UINT, videoSsrc, nullptr);
        g_object_set(ssrcFilter, "caps", ssrcCaps, nullptr);
        gst_caps_unref(ssrcCaps);
    }

    // 0.41.1-beta — preview branch is best-effort. Construct only if all
    // four factories succeeded; otherwise fall back to the un-teed chain
    // so the share itself never regresses on a missing-element install.
    const bool previewOK = (previewTee && previewQueue
                             && previewConvert && m_previewAppsink);

    if (previewOK) {
        gst_bin_add_many(GST_BIN(m_pipeline), screenSrc, capQueue, videoConvert,
                         vscale, scaleCaps, previewTee,
                         previewQueue, previewConvert, m_previewAppsink,
                         venc, pay, ssrcFilter, m_webrtcbin, nullptr);
    } else {
        if (previewTee)     gst_object_unref(previewTee);
        if (previewQueue)   gst_object_unref(previewQueue);
        if (previewConvert) gst_object_unref(previewConvert);
        if (m_previewAppsink) { gst_object_unref(m_previewAppsink); m_previewAppsink = nullptr; }
        gst_bin_add_many(GST_BIN(m_pipeline), screenSrc, capQueue, videoConvert,
                         vscale, scaleCaps, venc, pay, ssrcFilter, m_webrtcbin,
                         nullptr);
    }
    if (profileCaps)
        gst_bin_add(GST_BIN(m_pipeline), profileCaps);
    if (m_videoParser)
        gst_bin_add(GST_BIN(m_pipeline), m_videoParser);

    qDebug() << "ScreenSharePipeline: elements added to pipeline (preview="
             << (previewOK ? "ON" : "OFF") << ")";

    gboolean linked;
    if (previewOK) {
        // BGRx on the preview branch — same format VideoFrameProvider
        // consumes elsewhere; sync=FALSE so the share isn't gated on
        // the preview branch keeping up.
        {
            GstCaps *bgrx = gst_caps_from_string("video/x-raw,format=BGRx");
            g_object_set(m_previewAppsink,
                         "caps",          bgrx,
                         "emit-signals",  TRUE,
                         "sync",          FALSE,
                         "max-buffers",   (guint)2,
                         "drop",          TRUE,
                         nullptr);
            gst_caps_unref(bgrx);
        }
        g_object_set(previewQueue,
                     "leaky", 2 /* downstream */,
                     "max-size-buffers", 2u,
                     "max-size-bytes",   (guint)0,
                     "max-size-time",    (guint64)0,
                     nullptr);
        g_signal_connect(m_previewAppsink, "new-sample",
                         G_CALLBACK(onPreviewSample), this);
        linked = gst_element_link_many(screenSrc, capQueue, videoConvert,
                                       vscale, scaleCaps, previewTee, nullptr);
        linked = linked && gst_element_link(previewTee, venc);
        linked = linked && gst_element_link_many(
                                previewTee, previewQueue,
                                previewConvert, m_previewAppsink, nullptr);
    } else {
        linked = gst_element_link_many(screenSrc, capQueue, videoConvert,
                                       vscale, scaleCaps, venc, nullptr);
    }
    // encoder -> [profileCaps=constrained-baseline] -> parser -> payloader
    GstElement *afterEncoder = profileCaps ? profileCaps : venc;
    if (profileCaps)
        linked = linked && gst_element_link(venc, profileCaps);
    if (m_videoParser)
        linked = linked && gst_element_link_many(afterEncoder, m_videoParser, pay,
                                                 ssrcFilter, nullptr);
    else
        linked = linked && gst_element_link_many(afterEncoder, pay,
                                                 ssrcFilter, nullptr);
    if (!linked) {
        emit error("Failed to link screen share chain");
        cleanup();
        return false;
    }

    qDebug() << "ScreenSharePipeline: chain linked";

    // Frame-counter probe on the capture src's output pad (#2). Fires the
    // first time a buffer leaves the screen capture element — clears the
    // frame watchdog. If no buffer ever flows (WGC failed to attach), the
    // watchdog fires instead.
    {
        GstPad *srcPad = gst_element_get_static_pad(screenSrc, "src");
        if (srcPad) {
            gst_pad_add_probe(srcPad, GST_PAD_PROBE_TYPE_BUFFER,
                              &ScreenSharePipeline::onCaptureBuffer, this, nullptr);
            gst_object_unref(srcPad);
        }
    }

    // Link to webrtcbin. KEEP the request pad in m_ssrcSinkPad and release it
    // properly in cleanup() (gst_element_release_request_pad) — a bare unref
    // here leaks it and pins the encoder's MF/AMF session open (AMD re-share
    // bug). The local `sinkPad` is just an alias used below.
    GstPad *ssrcSrcPad = gst_element_get_static_pad(ssrcFilter, "src");
    GstPad *sinkPad = gst_element_request_pad_simple(m_webrtcbin, "sink_%u");
    m_ssrcSinkPad = sinkPad;
    gst_pad_link(ssrcSrcPad, sinkPad);

    // Set transceiver sendonly, codec matching the chosen encoder
    GstWebRTCRTPTransceiver *vt = nullptr;
    g_object_get(sinkPad, "transceiver", &vt, nullptr);
    if (vt) {
        GstCaps *vc = gst_caps_from_string(
            useH264
              ? "application/x-rtp,media=video,encoding-name=H264,"
                "clock-rate=90000,payload=96"
              : "application/x-rtp,media=video,encoding-name=VP8,"
                "clock-rate=90000,payload=96");
        // H264 fmtp: strict libwebrtc receivers (Android) assume packetization-mode 0
        // without it, cannot unpack our FU-A packets and show an empty tile.
        // NO profile-level-id here, unlike the camera (PublishPipeline): rtph264pay
        // turns its level into the encoder's allowed levels AND then needs the
        // encoder's SPS to match it. The camera's 42e01f (level 3.1, at most 720p)
        // made every share of 1080p or more fail (1.0.2/1.0.3: x264enc "Frame size
        // larger than level 31 allows", nvh264enc and qsvh264enc not-negotiated), and
        // a higher fixed level fails too ("failed to set sps/pps": the encoder writes
        // the level it needs, x264 with constraint flags c0, not the declared one).
        // The profile stays pinned to constrained-baseline by profileCaps above.
        // The OFFER SENT to the server still gets profile-level-id=42e01f, in its text
        // only (withScreenProfileLevelId, onOfferCreated): Janus writes no fmtp at all
        // for viewers without it, and Android viewers then reject the video.
        // level-asymmetry-allowed lets a viewer take the higher level we actually send.
        if (useH264)
            gst_caps_set_simple(vc,
                "packetization-mode",      G_TYPE_STRING, "1",
                "level-asymmetry-allowed", G_TYPE_STRING, "1",
                nullptr);
        // webrtcbin builds a=extmap from these caps, not the payloader —
        // put TWCC here so Janus negotiates transport-wide-cc and feeds
        // GCC. Only if the payloader actually writes it (twccActive).
        if (twccActive) {
            char extField[16];
            g_snprintf(extField, sizeof(extField), "extmap-%d", kTwccExtId);
            gst_caps_set_simple(vc, extField, G_TYPE_STRING, kTwccUri, nullptr);
        }
        g_object_set(vt, "direction", GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY,
                     "codec-preferences", vc, nullptr);
        gst_caps_unref(vc);
        gst_object_unref(vt);
    }
    gst_object_unref(ssrcSrcPad);
    // NOTE: do NOT unref sinkPad here — m_ssrcSinkPad owns this ref now and
    // cleanup() releases it via gst_element_release_request_pad().

    // Data channel — Janus requires at least one for publisher registration
    {
        GstWebRTCDataChannel *dc = nullptr;
        g_signal_emit_by_name(m_webrtcbin, "create-data-channel", "status", nullptr, &dc);
        if (dc) {
            qDebug() << "ScreenSharePipeline: created data channel 'status'";
            g_object_unref(dc);
        }
    }

    // Signals
    g_signal_connect(m_webrtcbin, "on-negotiation-needed",
                     G_CALLBACK(onNegotiationNeeded), this);
    g_signal_connect(m_webrtcbin, "on-ice-candidate",
                     G_CALLBACK(onIceCandidate), this);
    g_signal_connect(m_webrtcbin, "notify::ice-connection-state",
                     G_CALLBACK(onIceStateChanged), this);
    g_signal_connect(m_webrtcbin, "notify::ice-gathering-state",
                     G_CALLBACK(onIceGatheringStateChanged), this);
    g_signal_connect(m_webrtcbin, "request-aux-sender",
                     G_CALLBACK(onRequestAuxSender), this);

    qDebug() << "ScreenSharePipeline: setting pipeline to PLAYING...";
    GstStateChangeReturn ret = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    qDebug() << "ScreenSharePipeline: set_state returned" << ret;
    if (ret == GST_STATE_CHANGE_FAILURE) {
        emit error("Failed to start screen share pipeline");
        cleanup();
        return false;
    }

#ifdef Q_OS_WIN
    // Pipeline is PLAYING — now start the WGC capture session feeding the
    // appsrc. Started post-PLAYING so pushed frames have a live graph to flow
    // into. show_border=0 hides the Win11 yellow capture frame (window shares
    // don't get the monitor overlay either). A NULL session means the window
    // closed / is capture-protected: surface a clear error + retry, never a
    // silent black share.
    if (m_wgcAppsrc && windowHandle != 0) {
        m_wgcSession = g_wgc_start(reinterpret_cast<HWND>(windowHandle),
                                   &ScreenSharePipeline::onWgcFrame, this,
                                   /*show_border=*/0);
        if (!m_wgcSession) {
            qWarning() << "ScreenSharePipeline: talq_wgc_start_window failed for hwnd"
                       << (quintptr)windowHandle << "— window gone / protected";
            emit error(QStringLiteral(
                "Couldn't capture that window (it may have closed or be "
                "protected). Try again, or share the whole screen."));
            cleanup();
            return false;
        }
        qInfo() << "ScreenSharePipeline: WGC capture session live for hwnd"
                << (quintptr)windowHandle;
    } else if (m_wgcAppsrc && m_wgcMonitor && g_wgc_start_monitor) {
        // Full-display capture via WGC (hybrid-GPU-safe; chosen above).
        m_wgcSession = g_wgc_start_monitor(reinterpret_cast<HMONITOR>(m_wgcMonitor),
                                           &ScreenSharePipeline::onWgcFrame, this,
                                           /*show_border=*/0);
        if (!m_wgcSession) {
            qWarning() << "ScreenSharePipeline: talq_wgc_start_monitor failed for hMon"
                       << m_wgcMonitor;
            emit error(QStringLiteral(
                "Couldn't start full-display sharing. Please try again."));
            cleanup();
            return false;
        }
        qInfo() << "ScreenSharePipeline: WGC monitor capture session live for hMon"
                << m_wgcMonitor;
    }
#endif

    m_running = true;
    m_iceReachedConnected = false;
    m_firstFrameSeen.store(false);
    m_lastPacketsSent = 0;
    m_firstPacketsSent = 0;
    m_mediaFlowingEmitted = false;
    if (m_wgcAppsrc) {
        m_wgcRepeatTimer.start();
        qInfo() << "ScreenSharePipeline: WGC still-frame repeat armed at 5 fps";
    }
    m_startWatchdog.start();
    m_frameWatchdog.start();
    m_statsTimer.start();
    qDebug() << "ScreenSharePipeline: started, capturing primary monitor "
                "(10 s ICE + 6 s frame watchdogs + RTP confirm poller armed)";
    return true;
}

void ScreenSharePipeline::setQualityCap(int maxW, int maxH)
{
    m_capW = maxW;
    m_capH = maxH;
    // While the share is LIVE, re-set the downscale capsfilter so the encoder
    // reconfigures to the new resolution IN PLACE. Resolution is not carried in
    // the SDP, so this needs NO renegotiation / new offer -- which is exactly
    // what avoids the stale-MCU-screen-handle confirm failure the old
    // stop()->start() re-share hit (ICE reconnected but RTP never confirmed ->
    // retry churn -> drop). The H264 encoder emits a fresh SPS/PPS+IDR on the
    // resolution change (config-interval=-1 repeats them) so the peer re-syncs
    // at the new size. Before start() (m_scaleCaps null) this only stores the
    // cap for the build.
    if (m_scaleCaps && m_running && !m_shuttingDown.load()) {
        const QString capStr = QStringLiteral(
            "video/x-raw,width=(int)[2,%1,2],height=(int)[2,%2,2],"   // EVEN only — see start()
            "pixel-aspect-ratio=1/1,interlace-mode=(string)progressive"  // lockstep with start()
            ).arg(maxW).arg(maxH);
        GstCaps *cap = gst_caps_from_string(capStr.toUtf8().constData());
        g_object_set(m_scaleCaps, "caps", cap, nullptr);
        gst_caps_unref(cap);
        qInfo().nospace() << "ScreenSharePipeline: LIVE quality cap -> "
                          << maxW << "x" << maxH << " (in-place, no re-offer)";
    }
}

void ScreenSharePipeline::stop()
{
    if (!m_running) return;
    m_startWatchdog.stop();
    m_frameWatchdog.stop();
    m_statsTimer.stop();
    cleanup();
    m_running = false;
    qDebug() << "ScreenSharePipeline: stopped";
}

void ScreenSharePipeline::cleanup()
{
    m_shuttingDown.store(true);
    m_wgcRepeatTimer.stop();
#ifdef Q_OS_WIN
    // Stop the WGC capture session BEFORE the pipeline goes to NULL. g_wgc_stop
    // blocks until the capture pool drains, so no onWgcFrame() callback can fire
    // into the appsrc after this returns — making the appsrc/pipeline teardown
    // below race-free. The appsrc is owned by the pipeline (freed by its NULL
    // transition); we only drop our pointer + session handle here.
    if (m_wgcSession) {
        if (g_wgc_stop) g_wgc_stop(m_wgcSession);
        m_wgcSession = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(m_wgcFrameMutex);
        if (m_wgcLastFrame) gst_buffer_unref(m_wgcLastFrame);
        m_wgcLastFrame = nullptr;
        m_wgcLastPushUs = 0;
    }
    m_wgcAppsrc = nullptr;
    m_wgcMonitor = 0;
    m_wgcW = m_wgcH = 0;
#endif
    m_startWatchdog.stop();
    m_frameWatchdog.stop();
    m_statsTimer.stop();
    if (m_webrtcbin)
        g_signal_handlers_disconnect_by_data(m_webrtcbin, this);
    if (m_gccbwe)  // notify::estimated-bitrate is on the gcc element
        g_signal_handlers_disconnect_by_data(m_gccbwe, this);
    // 0.41.1-beta — disconnect preview appsink callback before pipeline
    // goes to NULL so a streaming-thread sample can't race the teardown.
    if (m_previewAppsink)
        g_signal_handlers_disconnect_by_data(m_previewAppsink, this);
    // 0.52.8 — release the webrtcbin REQUEST pad BEFORE the pipeline goes to
    // NULL, while m_webrtcbin is still valid. A bare unref at link time leaked
    // it; the leaked pad pinned the transceiver/codec-bin → the mfh264enc
    // element → its IMFTransform/AMF session, so on AMD the session lingered
    // ~60s and a quick re-share failed ("couldn't start"). Releasing it here
    // frees the session on THIS teardown.
    //
    // Mirror PeerPipeline::cleanup() so the release is race-free: (1) HALT the
    // capture source first — WGC is already drained above, but the DXGI
    // d3d11screencapturesrc fallback's streaming thread is still live and would
    // otherwise push a buffer into the pad we're releasing; (2) UNLINK the
    // upstream src pad before releasing, so no buffer is mid-push when the pad
    // goes away.
    if (m_screenSrc) {
        gst_element_set_state(m_screenSrc, GST_STATE_NULL);
        m_screenSrc = nullptr;  // borrowed (pipeline-owned); don't unref
    }
    if (m_ssrcSinkPad) {
        GstPad *peer = gst_pad_get_peer(m_ssrcSinkPad);  // ssrcFilter src pad
        if (peer) {
            gst_pad_unlink(peer, m_ssrcSinkPad);
            gst_object_unref(peer);
        }
        if (m_webrtcbin)
            gst_element_release_request_pad(m_webrtcbin, m_ssrcSinkPad);
        gst_object_unref(m_ssrcSinkPad);
        m_ssrcSinkPad = nullptr;
    }
    if (m_pipeline) {
        // 0.43.0 — detach the NULL transition (same fix as PeerPipeline/
        // PublishPipeline). A HW-encoder screen pipeline's synchronous
        // set_state(NULL) can block the Qt main thread / wedge the GPU during
        // teardown. Null the pointer first so re-entrant callers see none.
        //
        // When the NULL transition completes the d3d11 capture device is truly
        // released; post released() back to the main thread so the owner can
        // safely start a NEW share without colliding with a still-held device
        // (the back-to-back "wait several seconds between shares" fix). The
        // worker captures only `pipe` (not `this`) for the GStreamer teardown;
        // the QPointer guard makes the released() post a no-op if we've since
        // been destroyed.
        GstElement *pipe = m_pipeline;
        m_pipeline = nullptr;
        QPointer<ScreenSharePipeline> guard(this);
        std::thread([pipe, guard]() {
            auto t0 = std::chrono::steady_clock::now();
            GstStateChangeReturn setRet = gst_element_set_state(pipe, GST_STATE_NULL);
            // released() must mean the encoder's MF/AMF session (and any capture
            // device) is actually FREED, not just that NULL was requested.
            // set_state(NULL) on the AMD mfh264enc returns GST_STATE_CHANGE_ASYNC
            // — the async MFT shuts the AMF session down on a COM-MTA worker that
            // can take several seconds. The OLD 3 s cap aborted that mid-shutdown
            // and unreffed while the AMF session was still alive, so a quick
            // re-share collided with the dying session and "couldn't start" until
            // it eventually freed (~60 s). BLOCK (bounded 10 s) until the NULL
            // transition genuinely settles. Bounded so a wedged element can't
            // hang us (cf. the 0.51.15 Quit-hang work). Runs on a detached worker,
            // never the Qt main thread. Instrumented so the AMD box reveals the
            // real teardown time (the decisive measurement).
            GstState st = GST_STATE_VOID_PENDING;
            GstStateChangeReturn getRet =
                gst_element_get_state(pipe, &st, nullptr, 10 * GST_SECOND);
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0).count();
            qInfo().nospace() << "ScreenSharePipeline: NULL teardown set="
                              << gst_element_state_change_return_get_name(setRet)
                              << " get=" << gst_element_state_change_return_get_name(getRet)
                              << " final=" << gst_element_state_get_name(st)
                              << " in " << ms << "ms";
            gst_object_unref(pipe);
            QMetaObject::invokeMethod(qApp, [guard]() {
                if (guard) emit guard->released();
            }, Qt::QueuedConnection);
        }).detach();
    } else {
        // No pipeline to tear down (e.g. a failed/partial start). Still post
        // released() so an owner awaiting it to fire a queued retry/start is
        // never stranded waiting on a teardown that won't happen.
        QPointer<ScreenSharePipeline> guard(this);
        QMetaObject::invokeMethod(qApp, [guard]() {
            if (guard) emit guard->released();
        }, Qt::QueuedConnection);
    }
    m_webrtcbin = nullptr;
    m_videoEncoder = nullptr;  // owned by the (now-freed) pipeline
    m_scaleCaps = nullptr;     // borrowed ref into the now-freed pipeline
    m_gccbwe = nullptr;        // owned by webrtcbin (now-freed)
    m_videoParser = nullptr;   // owned by the (now-freed) pipeline
    m_previewAppsink = nullptr;
    m_useH264 = false;
    m_remoteDescSet = false;
    m_pendingCandidates.clear();
}

#ifdef Q_OS_WIN
void ScreenSharePipeline::onWgcFrame(void *user, const unsigned char *bgra,
                                     int width, int height, int stride)
{
    auto *self = static_cast<ScreenSharePipeline *>(user);
    if (!self) return;
    // Valid for the whole callback: g_wgc_stop() drains the pool before
    // cleanup() nulls m_wgcAppsrc, so no callback runs past a live appsrc.
    GstElement *src = self->m_wgcAppsrc;
    if (!src || width <= 0 || height <= 0 || stride < width * 4) return;
    std::lock_guard<std::mutex> lock(self->m_wgcFrameMutex);

    // (Re)negotiate appsrc caps on the first frame and whenever the captured
    // window changes size (WGC recreates its pool on resize). videoscale
    // downstream absorbs the change; the scaleCaps range cap keeps the encoder
    // input within the quality bound.
    if (width != self->m_wgcW || height != self->m_wgcH) {
        self->m_wgcW = width;
        self->m_wgcH = height;
        GstCaps *caps = gst_caps_new_simple(
            "video/x-raw",
            "format",    G_TYPE_STRING,     "BGRA",
            "width",     G_TYPE_INT,        width,
            "height",    G_TYPE_INT,        height,
            "framerate", GST_TYPE_FRACTION, self->m_shareFps, 1,
            nullptr);
        gst_app_src_set_caps(GST_APP_SRC(src), caps);
        gst_caps_unref(caps);
    }

    // Copy the BGRA rows tightly-packed (the WGC staging texture's RowPitch is
    // often > width*4). A tightly-packed buffer needs no GstVideoMeta for the
    // downstream videoconvert to interpret it correctly.
    const int   rowBytes = width * 4;
    const gsize size     = (gsize)rowBytes * (gsize)height;
    GstBuffer  *buf      = gst_buffer_new_allocate(nullptr, size, nullptr);
    if (!buf) return;
    GstMapInfo mi;
    if (gst_buffer_map(buf, &mi, GST_MAP_WRITE)) {
        for (int y = 0; y < height; ++y)
            memcpy(mi.data + (gsize)y * rowBytes,
                   bgra   + (gsize)y * stride, rowBytes);
        gst_buffer_unmap(buf, &mi);
        if (self->m_wgcLastFrame) gst_buffer_unref(self->m_wgcLastFrame);
        self->m_wgcLastFrame = gst_buffer_ref(buf);
        self->m_wgcLastPushUs = g_get_monotonic_time();
        gst_app_src_push_buffer(GST_APP_SRC(src), buf);  // takes ownership
    } else {
        gst_buffer_unref(buf);
    }
}
#endif

GstFlowReturn ScreenSharePipeline::onPreviewSample(GstAppSink *sink, gpointer userData)
{
    auto *self = static_cast<ScreenSharePipeline *>(userData);
    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;
    // Bounded hand-off — see FrameHandoff.h. Same pattern as
    // PublishPipeline::onPreviewSample, which this comment used to claim before
    // that path acquired a gate in 0.62.1 and this one did not. Previewing our
    // own share is the second producer named in the 2026-07-27 OOM report, so
    // it needs the same bound: a main thread that falls behind must drop stale
    // frames rather than queue one full GstSample per frame until the process
    // dies.
    if (!self->m_previewHandoff.tryAcquire()) {
        gst_sample_unref(sample);
        const long long d = self->m_previewHandoff.dropped();
        if (talq::FrameHandoffGate::isLogWorthy(d))
            qWarning().nospace() << "ScreenSharePipeline: main thread behind — "
                                 << "dropped " << d
                                 << " share-preview frame(s) to bound memory";
        return GST_FLOW_OK;
    }
    QPointer<ScreenSharePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, sample]() {
        if (guard) {
            if (guard->m_previewProvider)
                guard->m_previewProvider->feedFrame(sample);
            // Release only while the object is alive; if it was destroyed the
            // gate died with it and there is nothing to unblock.
            guard->m_previewHandoff.release();
        }
        gst_sample_unref(sample);
    }, Qt::QueuedConnection);
    return GST_FLOW_OK;
}

void ScreenSharePipeline::setRemoteAnswer(const QString &sdp)
{
    if (!m_webrtcbin) return;

    QByteArray sdpUtf8 = sdp.toUtf8();
    GstSDPMessage *sdpMsg;
    gst_sdp_message_new(&sdpMsg);
    gst_sdp_message_parse_buffer((const guint8 *)sdpUtf8.constData(), sdpUtf8.size(), sdpMsg);

    GstWebRTCSessionDescription *desc = gst_webrtc_session_description_new(
        GST_WEBRTC_SDP_TYPE_ANSWER, sdpMsg);
    g_signal_emit_by_name(m_webrtcbin, "set-remote-description", desc, nullptr);
    gst_webrtc_session_description_free(desc);

    m_remoteDescSet = true;
    for (const auto &c : m_pendingCandidates)
        g_signal_emit_by_name(m_webrtcbin, "add-ice-candidate", c.first, c.second.toUtf8().constData());
    m_pendingCandidates.clear();
    qDebug() << "ScreenSharePipeline: set remote answer";
}

void ScreenSharePipeline::addIceCandidate(const QString &candidate, int sdpMLineIndex, const QString &sdpMid)
{
    Q_UNUSED(sdpMid)
    if (!m_webrtcbin) return;
    if (!m_remoteDescSet) {
        m_pendingCandidates.append({sdpMLineIndex, candidate});
        return;
    }
    g_signal_emit_by_name(m_webrtcbin, "add-ice-candidate",
                          sdpMLineIndex, candidate.toUtf8().constData());
}

void ScreenSharePipeline::pollBus()
{
    if (!m_pipeline) return;
    GstBus *bus = gst_element_get_bus(m_pipeline);
    GstMessage *msg;
    while ((msg = gst_bus_pop(bus)) != nullptr) {
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
            GError *err = nullptr; gchar *dbg = nullptr;
            gst_message_parse_error(msg, &err, &dbg);
            qWarning() << "ScreenSharePipeline ERROR:" << err->message;
            g_clear_error(&err); g_free(dbg);
        }
        gst_message_unref(msg);
    }
    gst_object_unref(bus);
    // NOTE: a bus ERROR is deliberately NOT escalated to error()/stopScreenShare
    // here. A transient d3d11 capture-init error (the DXGI rebuild race this
    // patch targets) is recovered by the confirm-timeout RETRY path (which now
    // settles the capture device before re-acquiring); hard-failing here would
    // bypass that retry budget and turn a recoverable blip into a dead share.
}

namespace {
// Heap context handed to the get-stats promise: a raw self pointer (only
// dereferenced on the main thread after the alive-token is checked) plus a copy
// of the pipeline's lifetime token. Freed by the promise's GDestroyNotify.
struct StatsCtx {
    ScreenSharePipeline *self;
    std::shared_ptr<std::atomic<bool>> alive;
};
void statsCtxFree(gpointer p) { delete static_cast<StatsCtx *>(p); }
} // namespace

void ScreenSharePipeline::pollOutboundRtp()
{
    if (!m_webrtcbin || m_mediaFlowingEmitted) return;
    // webrtcbin "get-stats" is async: it replies via a GstPromise carrying a
    // GstStructure of all RTC stats. Ask for the whole report (pad = NULL) and
    // parse it in onStatsReady on a GStreamer thread, hopping back to the Qt
    // main thread (guarded by the alive token) to touch our members / emit.
    auto *ctx = new StatsCtx{ this, m_alive };
    GstPromise *promise =
        gst_promise_new_with_change_func(onStatsReady, ctx, statsCtxFree);
    g_signal_emit_by_name(m_webrtcbin, "get-stats", nullptr, promise);
}

void ScreenSharePipeline::onStatsReady(GstPromise *promise, gpointer userData)
{
    // Copy self + the alive token out of ctx BEFORE unref'ing the promise:
    // the unref may run the GDestroyNotify that frees ctx. We do NOT touch
    // `self` here (GStreamer thread) -- only on the main-thread hop below.
    auto *ctx = static_cast<StatsCtx *>(userData);
    ScreenSharePipeline *self = ctx->self;
    std::shared_ptr<std::atomic<bool>> alive = ctx->alive;

    const GstStructure *reply = gst_promise_get_reply(promise);
    guint64 packetsSent = 0;
    bool found = false;
    if (reply) {
        // The report is a flat structure whose fields are themselves
        // GstStructures, one per stat object. Find the outbound-rtp entry and
        // read its packets-sent counter.
        const int n = gst_structure_n_fields(reply);
        for (int i = 0; i < n && !found; ++i) {
            const gchar *name = gst_structure_nth_field_name(reply, i);
            const GValue *val = gst_structure_get_value(reply, name);
            if (!val || !GST_VALUE_HOLDS_STRUCTURE(val)) continue;
            const GstStructure *s = static_cast<const GstStructure *>(
                g_value_get_boxed(val));
            if (!s) continue;
            GstWebRTCStatsType type;
            if (gst_structure_get(s, "type", GST_TYPE_WEBRTC_STATS_TYPE, &type, nullptr)
                && type == GST_WEBRTC_STATS_OUTBOUND_RTP) {
                guint64 ps = 0;
                if (gst_structure_get_uint64(s, "packets-sent", &ps)) {
                    packetsSent = ps;
                    found = true;
                }
            }
        }
    }
    gst_promise_unref(promise);

    QPointer<ScreenSharePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, packetsSent, found]() {
        if (!guard || guard->m_mediaFlowingEmitted) return;
        // 0.51.14 #share-reliability diag — log EVERY poll until the share is
        // confirmed. A stalled start where outbound RTP never climbs (packets-
        // sent stuck at 0 = the HW encoder produced NO output, the back-to-back
        // re-share failure) is otherwise invisible until the 8 s timeout fires.
        // This pins down whether the encoder produced bytes at all vs. a capture
        // stall (rises once then plateaus).
        if (!found) {
            qInfo() << "ScreenSharePipeline: RTP confirm poll — no outbound-rtp "
                       "stat yet (encoder not producing / transceiver not ready)";
            return;
        }
        qInfo().nospace() << "ScreenSharePipeline: RTP confirm poll — packets-sent="
                          << packetsSent << " prev=" << guard->m_lastPacketsSent
                          << " first=" << guard->m_firstPacketsSent;
        // Confirm on CUMULATIVE progress, not two CONSECUTIVE rises. Screen RTP
        // is BURSTY — WGC capture is damage-driven and static content emits ~1 Hz
        // packet bursts with flat gaps — so the old "streak >= 2 consecutive
        // 500 ms rises" rule oscillated 1→0→1→0 and NEVER confirmed a perfectly
        // live static share: packets-sent climbed 105→767 (the SFU ACKing them
        // via TWCC, GCC rising to 11 Mbps) yet the 8 s timeout fired "not
        // confirmed", tearing down a WORKING hardware share — and the destructive
        // retry is what actually collided the encoder session (field 2026-07-08).
        // Media is genuinely on the wire once the counter has climbed a clear
        // margin past its first non-zero reading; a real HW-session collision
        // stays pinned (1→1, delta 0) and correctly still fails into the retry.
        if (packetsSent > 0 && guard->m_firstPacketsSent == 0)
            guard->m_firstPacketsSent = packetsSent;
        const guint64 delta = guard->m_firstPacketsSent
                                  ? packetsSent - guard->m_firstPacketsSent : 0;
        if (guard->m_firstPacketsSent != 0 && delta >= 30) {
            guard->m_mediaFlowingEmitted = true;
            guard->m_statsTimer.stop();
            qInfo() << "ScreenSharePipeline: outbound RTP confirmed flowing "
                       "(packets-sent=" << packetsSent << " delta=" << delta
                    << ") — share is live";
            emit guard->mediaFlowing();
        }
        guard->m_lastPacketsSent = packetsSent;
    }, Qt::QueuedConnection);
}

// --- Static callbacks ---

void ScreenSharePipeline::onNegotiationNeeded(GstElement *webrtc, gpointer userData)
{
    auto *self = static_cast<ScreenSharePipeline *>(userData);
    GstPromise *promise = gst_promise_new_with_change_func(onOfferCreated, self, nullptr);
    g_signal_emit_by_name(webrtc, "create-offer", nullptr, promise);
}

// The SIGNALED offer carries profile-level-id; webrtcbin's own description does not.
// Janus writes the H264 fmtp of every viewer's offer from the publisher's
// profile-level-id alone ("profile-level-id=X;packetization-mode=1", janus-gateway
// 1.4.1 src/sdp-utils.c:1824): without one the viewers get NO fmtp line, which means
// packetization-mode 0, and libwebrtc on Android (hardware H264 decoders take mode 1
// only) answers m=video 0. The share then never connects and the phone shows black.
// In GStreamer's caps it must stay out (see the codec preferences in start()), so it
// is added to the text only, the way the camera's simulcast group is
// (PublishPipeline, mungeOfferForSimulcast). 42e01f is what libwebrtc assumed for
// the missing value, and what the camera sends.
static QString withScreenProfileLevelId(const QString &sdp)
{
    static const QRegularExpression rtpmapH264(QStringLiteral("^a=rtpmap:(\\d+) H264/"),
                                               QRegularExpression::CaseInsensitiveOption);
    QStringList lines = sdp.split(QStringLiteral("\r\n"));
    QStringList h264Pts;
    for (const QString &l : lines) {
        const QRegularExpressionMatch m = rtpmapH264.match(l);
        if (m.hasMatch()) h264Pts << m.captured(1);
    }
    if (h264Pts.isEmpty()) return sdp;
    QStringList withFmtp;
    for (QString &l : lines) {
        if (!l.startsWith(QLatin1String("a=fmtp:"))) continue;
        const int sp = l.indexOf(QLatin1Char(' '));
        if (sp < 0) continue;
        const QString pt = l.mid(7, sp - 7);
        if (!h264Pts.contains(pt)) continue;
        withFmtp << pt;
        if (!l.contains(QLatin1String("profile-level-id"), Qt::CaseInsensitive))
            l += QStringLiteral(";profile-level-id=42e01f");
    }
    // An H264 payload type with no fmtp line at all gets one after its rtpmap.
    for (int i = 0; i < lines.size(); ++i) {
        const QRegularExpressionMatch m = rtpmapH264.match(lines.at(i));
        if (!m.hasMatch() || withFmtp.contains(m.captured(1))) continue;
        lines.insert(i + 1, QStringLiteral("a=fmtp:%1 packetization-mode=1;level-asymmetry-allowed=1;profile-level-id=42e01f")
                                .arg(m.captured(1)));
        withFmtp << m.captured(1);
        ++i;
    }
    return lines.join(QStringLiteral("\r\n"));
}

void ScreenSharePipeline::onOfferCreated(GstPromise *promise, gpointer userData)
{
    auto *self = static_cast<ScreenSharePipeline *>(userData);
    const GstStructure *reply = gst_promise_get_reply(promise);
    GstWebRTCSessionDescription *offer = nullptr;
    gst_structure_get(reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &offer, nullptr);

    if (!offer || !self->m_webrtcbin) {
        if (offer) gst_webrtc_session_description_free(offer);
        gst_promise_unref(promise);
        return;
    }

    g_signal_emit_by_name(self->m_webrtcbin, "set-local-description", offer, nullptr);

    gchar *sdpText = gst_sdp_message_as_text(offer->sdp);
    QString sdp = withScreenProfileLevelId(QString::fromUtf8(sdpText));
    g_free(sdpText);
    gst_webrtc_session_description_free(offer);
    gst_promise_unref(promise);
    // The fmtp is what a receiver depacketizes and decodes by (an Android viewer
    // rejects the video without packetization-mode=1): keep the SIGNALED one in the log.
    for (const QString &line : sdp.split(QStringLiteral("\r\n")))
        if (line.startsWith(QLatin1String("a=fmtp:")))
            qInfo().noquote() << "ScreenSharePipeline: offer (signaled)" << line;

    QPointer<ScreenSharePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, sdp]() {
        if (!guard) return;
        emit guard->localOfferReady(sdp);
    }, Qt::QueuedConnection);
}

void ScreenSharePipeline::onIceCandidate(GstElement *, guint mlineIndex, gchar *candidate, gpointer userData)
{
    auto *self = static_cast<ScreenSharePipeline *>(userData);
    QString c = QString::fromUtf8(candidate);
    int ml = static_cast<int>(mlineIndex);
    QPointer<ScreenSharePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, c, ml]() {
        if (!guard) return;
        emit guard->iceCandidateReady(c, ml, QString("0"));
    }, Qt::QueuedConnection);
}

void ScreenSharePipeline::onIceStateChanged(GObject *obj, GParamSpec *, gpointer userData)
{
    auto *self = static_cast<ScreenSharePipeline *>(userData);
    GstWebRTCICEConnectionState state;
    g_object_get(obj, "ice-connection-state", &state, nullptr);
    const char *names[] = {"new", "checking", "connected", "completed", "failed", "disconnected", "closed"};
    int idx = static_cast<int>(state);
    QString stateName = (idx < 7) ? names[idx] : "unknown";
    // Always log the ICE transition — #10 debug: when screen-share "doesn't
    // always start", the smoking-gun is which ICE state never advances.
    qInfo().nospace() << "ScreenSharePipeline: ICE state -> " << stateName;
    QPointer<ScreenSharePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, stateName]() {
        if (!guard) return;
        if (stateName == QLatin1String("connected") ||
            stateName == QLatin1String("completed")) {
            guard->m_iceReachedConnected = true;
            guard->m_startWatchdog.stop();
        }
        emit guard->iceStateChanged(stateName);
    }, Qt::QueuedConnection);
}

void ScreenSharePipeline::onIceGatheringStateChanged(GObject *obj, GParamSpec *, gpointer userData)
{
    auto *self = static_cast<ScreenSharePipeline *>(userData);
    GstWebRTCICEGatheringState state;
    g_object_get(obj, "ice-gathering-state", &state, nullptr);
    if (state != GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE) return;
    QPointer<ScreenSharePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard]() {
        if (!guard) return;
        qDebug() << "ScreenSharePipeline: ICE gathering complete";
        emit guard->iceGatheringComplete();
    }, Qt::QueuedConnection);
}

GstElement *ScreenSharePipeline::onRequestAuxSender(GstElement *, GObject *,
                                                    gpointer userData)
{
    auto *self = static_cast<ScreenSharePipeline *>(userData);
    if (self->m_shuttingDown.load()) return nullptr;
    GstElement *gcc = gst_element_factory_make("rtpgccbwe", nullptr);
    if (!gcc) {
        qWarning() << "ScreenSharePipeline: rtpgccbwe unavailable — encoder "
                      "stays at fixed bitrate";
        return nullptr;
    }
    // Screen is VBR: GCC moves the sustained average; the encoder keeps its
    // configured peak headroom for bursts (scrolling, motion). Floor low so
    // a near-static screen costs almost nothing; ceiling = server screen cap.
    g_object_set(gcc,
                 "min-bitrate", (guint)500000,
                 "max-bitrate", (guint)self->m_maxBitrate,
                 "estimated-bitrate", (guint)self->m_initBitrate,
                 nullptr);
    g_signal_connect(gcc, "notify::estimated-bitrate",
                     G_CALLBACK(onGccBitrate), self);
    self->m_gccbwe = gcc;
    qInfo().nospace() << "ScreenSharePipeline: rtpgccbwe attached (min 500k, "
                         "max " << self->m_maxBitrate << ", start "
                      << self->m_initBitrate << ")";
    return gcc;  // webrtcbin takes ownership
}

void ScreenSharePipeline::onGccBitrate(GObject *gcc, GParamSpec *,
                                       gpointer userData)
{
    auto *self = static_cast<ScreenSharePipeline *>(userData);
    if (self->m_shuttingDown.load() || !self->m_videoEncoder) return;
    guint est = 0;
    g_object_get(gcc, "estimated-bitrate", &est, nullptr);
    if (est == 0) return;
    if (est > (guint)self->m_maxBitrate) est = (guint)self->m_maxBitrate;
    // Deadband (see PublishPipeline::onGccBitrate) — spare the hardware
    // encoder a reconfigure storm it mostly rejects.
    const int last = self->m_lastAppliedBitrate;
    if (last != 0) {
        const guint delta = est > (guint)last ? est - last : (guint)last - est;
        if (delta * 100u < (guint)last * 15u) return;
    }
    self->m_lastAppliedBitrate = (int)est;
    setWebrtcVideoEncoderBitrate(self->m_videoEncoder, self->m_useH264, est);
    qInfo().nospace() << "ScreenSharePipeline: GCC -> encoder "
                      << (est / 1000) << " kbps";
}
