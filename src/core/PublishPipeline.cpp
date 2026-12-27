#include <vector>
#include "core/PublishPipeline.h"
#include "core/MediaProxy.h"
#include "core/TurnList.h"
#include "core/IceStats.h"
#include "core/CameraExposurePriority.h"   // "Keep full frame rate in dim light"
#include <QCoreApplication>
#include <QDir>
#include <memory>
#include "core/BackgroundEngine.h"
#include "core/LeakStats.h"
#include <QDebug>
#include <QElapsedTimer>
#include <QPointer>
#include <QRegularExpression>
#include <QSettings>
#include <QSet>
#include <QUrl>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include "CommsCaptureSource.h"
#include <gst/rtp/rtp.h>
#include <gst/sdp/sdp.h>
#include <thread>
#include <atomic>
#include <chrono>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "core/VideoEncoderUtil.h"
#include "core/WebrtcbinInputSync.h"
#include "core/CaptureDsp.h"
#include "core/EncodeTier.h"
#include "core/FpsMeter.h"

namespace {
enum VidqPoint { CameraSrc, RateIn, RateOut, TeeSink, QueueIn, QueueOut,
                 EncoderL, EncoderM, EncoderH, FunnelOut, WireL, WireM, WireH };
}

// "AEC align" (see AecAlignCell in PublishPipeline.h): the two helpers every part of it shares,
// defined up here because the reference re-open (far above the controller) feeds it too.
namespace {
using AlignCell = PublishPipeline::AecAlignCell;

// One monotonic millisecond clock for every timestamp the controller exchanges between threads.
inline qint64 alignNowMs() { return static_cast<qint64>(g_get_monotonic_time() / 1000); }

// Ask the reference probe to move the shift to `ns`. The probe applies it at the first quiet
// buffer, after 4 s, or at once when urgent. The whole request is ONE atomic word, so the
// probe (a streaming thread) can never combine the shift of one request with the urgency
// of another when the worker and the re-open callback (a pool thread) ask at the same time.
inline void alignRequestShift(AlignCell &c, qint64 ns, bool urgent)
{
    c.pendingReq.store(talq::alignPackRequest(ns, urgent, alignNowMs()), std::memory_order_release);
}

// Does a reset to 0 have anything to undo: a shift in effect, or a raise still waiting for
// its quiet buffer (which would otherwise land on a timeline it was not measured on)?
inline bool alignHasShiftToUndo(const AlignCell &c)
{
    if (c.shiftNs.load(std::memory_order_relaxed) != 0) return true;
    const quint64 w = c.pendingReq.load(std::memory_order_acquire);
    return w != 0 && talq::alignUnpackRequest(w).shiftNs != 0;
}
}

// C2/#29 — send-FPS adaptation. OFF by default; set TALQ_FPS_ADAPT=1 to enable.
// When ON, the framerate caps below are a permissive RANGE (so the shared
// videorate's max-rate can DROP the send framerate under network load — degrade,
// don't stop) instead of a fixed 30/1. Default-off because relaxing 4 framerate
// capsfilters to ranges needs a live congested-call soak to rule out a
// renegotiation wedge (the historic NOT_NEGOTIATED-4); shipping it dormant lets
// it be field-validated (TALQ_FPS_ADAPT=1) before it becomes default-on.
// 0.62.2 — now default-ON for every tier; TALQ_FPS_ADAPT=0 is the kill switch.
// The comment above describes why it shipped dormant: relaxing the framerate
// capsfilters to ranges risked the historic NOT_NEGOTIATED-4 wedge. That risk
// is now MEASURED rather than assumed — the same path ran live on a weak-tier
// field machine on 2026-07-27 and moved max-rate five times (10->15->20->15->10)
// across one call with zero NOT_NEGOTIATED. Adaptive beats a static low cap: a
// fixed 20 fps would pay the cost of a bad link on every call, including the
// healthy majority, whereas this holds 30 while the link is fine and sheds only
// when it is not.
static bool talqFpsAdaptOn()
{
    static const bool on = qEnvironmentVariableIntValue("TALQ_FPS_ADAPT") != 0
                           || !qEnvironmentVariableIsSet("TALQ_FPS_ADAPT");
    return on;
}
PublishPipeline::PublishPipeline(QObject *parent)
    : QObject(parent)
{
    m_localVideoProvider = new VideoFrameProvider(this);
    m_vidqTimer.setInterval(1000);
    connect(&m_vidqTimer, &QTimer::timeout, this, &PublishPipeline::logVidq);

    // 0.52.13 — STALL-AWARE camera self-heal (replaces the single-shot "no first
    // frame" watchdog). A repeating tick watches frame PROGRESS; if frames stop
    // advancing — which covers zero-frame AND the one-frame-then-stall that the
    // Intel MF/D3D concurrency race produces (esp. while a screen-share is on the
    // encoder) — it re-negotiates the camera at permissive ≤720p caps, i.e.
    // automates the manual off/on that recovers it. Armed for EVERY enable (forced
    // OR Auto — the old one never armed on Auto). Debounced past mfvideosrc's ~1 s
    // COM init, capped at 2 rebuilds, reset after sustained healthy frames.
    m_camStartWatchdog.setSingleShot(false);
    m_camStartWatchdog.setInterval(2000);
    connect(&m_camStartWatchdog, &QTimer::timeout, this, [this]() {
        if (!m_cameraEnabled) { m_camStartWatchdog.stop(); return; }
        if (m_camRebuildInFlight) return;             // a re-arm is settling — wait it out
        const quint64 cur = m_camFrameCount.load(std::memory_order_relaxed);
        if (cur != m_camLastSeenCount) {              // frames advancing → healthy
            m_camLastSeenCount = cur;
            m_camStallTicks = 0;
            if (++m_camHealthyTicks >= 3) m_camRecoveryAttempts = 0;  // sustained → re-allow recovery
            return;
        }
        m_camHealthyTicks = 0;
        if (++m_camStallTicks < 2) return;            // ~4 s of no new frames (debounce COM init)
        m_camStallTicks = 0;
        if (m_camRecoveryAttempts >= 2) {             // gave it 2 goes → surface the failure
            qWarning() << "PublishPipeline: camera stalled after 2 recovery attempts — giving up";
            // If a forced Settings pick could be the culprit (not just the
            // concurrency race), drop it to Auto so the NEXT enable negotiates
            // permissive ≤720p — the old watchdog's behaviour, kept as a fallback.
            if (m_camForcedCapsActive) {
                m_camForcedCapsActive = false;
                QSettings s("TalQ", "TalQ"); s.beginGroup("Video");
                s.setValue("cameraQuality", QStringLiteral("auto"));
                s.setValue("cameraSrcCaps", QString()); s.endGroup();
                emit cameraNegotiationFailed();
            }
            emit cameraError(tr("Camera stopped delivering frames"));
            return;   // cameraError → CallManager stops the watchdog via disableCamera
        }
        ++m_camRecoveryAttempts;
        qWarning() << "PublishPipeline: camera frames STALLED ~4s — re-arming the MF source "
                      "(attempt" << m_camRecoveryAttempts << "of 2)";
        reArmCameraSource();
    });

    // 0.79.0 — AEC reference watchdog (FarRefStallPolicy.h): a loopback reference that
    // goes quiet is re-opened, never allowed to leave the canceller blind for the rest
    // of the call. Armed by start() once the tail is up; every decision is the policy's.
    m_farRefWatchdog.setSingleShot(false);
    m_farRefWatchdog.setInterval(1000);
    connect(&m_farRefWatchdog, &QTimer::timeout, this, [this]() { onFarRefWatchdogTick(); });

    // [AUDDEV]: one line per burst of default-endpoint changes (Windows reports each change
    // once per role, console / multimedia / communications, within milliseconds).
    m_audDevDebounce.setSingleShot(true);
    m_audDevDebounce.setInterval(750);
    connect(&m_audDevDebounce, &QTimer::timeout, this, [this]() {
        const QString what = m_audDevChanges.join(QLatin1Char(','));
        const bool renderMoved = std::any_of(m_audDevChanges.cbegin(), m_audDevChanges.cend(),
            [](const QString &w) { return w.startsWith(QLatin1String("render/")); });
        m_audDevChanges.clear();
        if (m_shuttingDown.load() || !m_pipeline) return;
        logAudioDevicesAsync(QStringLiteral("default device changed (%1)").arg(what));
        if (renderMoved) followDefaultOutputChange();
    });

    // 1.0.7 -- watches an in-place microphone switch (switchMicrophoneInPlace) until it is
    // confirmed or has failed; idle otherwise (its limits: the kMicSwitch* constants).
    m_micSwitchWatch.setSingleShot(false);
    m_micSwitchWatch.setInterval(250);
    connect(&m_micSwitchWatch, &QTimer::timeout, this, [this]() { onMicSwitchWatchTick(); });

    // Upstream Talk's BlackVideoEnforcer paints the canvas for 5 s after
    // every transition to "video muted" and then disables the track so
    // RTP halts. We mirror that timing: 5 s after the pipeline enters
    // "camera off", close the dummy valve. With both valves closed no
    // frames reach the funnel → no RTP — the wire goes silent.
    m_dummyHaltTimer.setSingleShot(true);
    m_dummyHaltTimer.setInterval(5000);
    connect(&m_dummyHaltTimer, &QTimer::timeout, this, [this]() {
        if (m_cameraEnabled) return;     // camera came up during the grace window
        if (!m_dummyValve) return;       // pipeline torn down already
        g_object_set(m_dummyValve, "drop", TRUE, nullptr);
        qDebug() << "PublishPipeline: dummy halted after 5 s grace — "
                    "RTP silent until camera enable (upstream conformance)";
    });
}

PublishPipeline::~PublishPipeline()
{
    stop();
    CameraExposurePriority::release(this, "publisher destroyed");   // no-op unless still ours
    stopAlignController();   // a joinable worker thread must never be destroyed with its cell
}

QByteArray PublishPipeline::framerateCapsFrag() const
{
    return m_fpsAdaptActive ? QByteArrayLiteral("framerate=(fraction)[1/1,30/1]")
                            : QByteArrayLiteral("framerate=30/1");
}

bool PublishPipeline::start(const QString &stunServer, const QList<TurnServer> &turnServers,
                           const QString &audioDeviceId, bool withVideo,
                           int videoDeviceIndex, bool hd1080)
{
    if (m_running) return false;
    m_vidq = std::make_shared<VidqCell>();
    m_netq = std::make_shared<talq::webrtcStats::Shared>();
    m_netqPrevious = {};
    m_netqWirePrevious = {};
    m_netqElapsed.invalidate();
    m_txStatsClock.invalidate();

    // 0.41.0-beta — read the user's "Maximum send resolution" choice
    // (QSettings("TalQ","TalQ")/Video/maxSendHeight) and resize the HIGH
    // simulcast layer + the shared output caps + the GCC ceiling to
    // match. Default 720 = TalQ 0.40 behaviour. Allowed: 720, 1080,
    // 1440, 2160. Out-of-range values fall back to 720.
    {
        QSettings s("TalQ", "TalQ");
        s.beginGroup("Video");
        int h = s.value("maxSendHeight", 720).toInt();
        s.endGroup();
        if (h != 720 && h != 1080 && h != 1440 && h != 2160) h = 720;
        // Encode-load mitigation. Single source of truth = EncodeTier.h.
        const talq::EncodeTierCap tier = talq::encodeTierCap(m_gpuClass);

        // 0.61.0 "Blue Fiesta Week 2" — a weak encode tier publishes ONE
        // non-simulcast stream at 360p (480p if the user opted into HD on this
        // device) instead of three layers, so it never runs multiple encoders.
        // TALQ_TEST_FORCE_SIMULCAST re-enables simulcast for A/B testing.
        m_singleStream   = tier.singleStream
                         && !qEnvironmentVariableIsSet("TALQ_TEST_FORCE_SIMULCAST");
        m_fpsAdaptActive = talqFpsAdaptOn() || m_singleStream;
        m_sendFlooredLatch = false;

        if (m_singleStream) {
            QSettings hs("TalQ", "TalQ");
            hs.beginGroup("Video");
            const bool hd = hs.value("weakHdEnable", false).toBool();
            hs.endGroup();
            const talq::SoloVideoTarget solo = talq::soloVideoTarget(hd);
            m_layers[0].targetW        = solo.w;      // branch 0 is the single stream
            m_layers[0].targetH        = solo.h;
            m_layers[0].nominalBitrate = solo.nominalBitrate;
            m_initBitrate              = solo.initBitrate;
            m_maxBitrate               = solo.maxBitrate;
            m_originalMaxBitrate       = solo.maxBitrate;
            m_loadFps                  = solo.startFps;   // first frames at 10 fps
            m_layerFloor               = 0;               // one branch; floor is layer 0
            m_loadCapMaxLayer          = 0;
            qInfo().nospace() << "PublishPipeline: weak tier -> SINGLE stream "
                << solo.w << "x" << solo.h << " @" << solo.startFps << "->"
                << solo.maxFps << " fps, nominal=" << (solo.nominalBitrate/1000)
                << " kbps, GCC ceiling=" << (solo.maxBitrate/1000) << " kbps"
                << (hd ? " (HD)" : "");
        } else {
            if (tier.maxSendHeight > 0 && h > tier.maxSendHeight) {
                qInfo().nospace() << "PublishPipeline: GPU class "
                    << talq::gpuClassName(m_gpuClass)
                    << " -- capping camera send resolution " << h << "p -> "
                    << tier.maxSendHeight << "p";
                h = tier.maxSendHeight;
            }
            if (tier.shedHighLayer)
                m_loadCapMaxLayer = 1;   // no HW encode -> send l+m only
            const bool softwareEncode = tier.shedHighLayer
                                      || talqForceSoftwareVideo().load();
            m_layerFloor = (m_gpuClass == talq::GpuClass::Capable && !softwareEncode) ? 2 : 1;
            const int w = (h * 16) / 9 & ~1;   // 16:9, even width
            m_layers[2].targetW = w;
            m_layers[2].targetH = h;
            switch (h) {
                case 480:  m_layers[2].nominalBitrate = 1'200'000; m_initBitrate = 1'200'000; m_maxBitrate =  2'000'000; break;
                case 720:  m_layers[2].nominalBitrate = 3'500'000; m_initBitrate = 3'500'000; m_maxBitrate =  6'000'000; break;
                case 1080: m_layers[2].nominalBitrate = 6'000'000; m_initBitrate = 6'000'000; m_maxBitrate =  9'000'000; break;
                case 1440: m_layers[2].nominalBitrate = 12'000'000; m_initBitrate = 12'000'000; m_maxBitrate = 18'000'000; break;
                case 2160: m_layers[2].nominalBitrate = 22'000'000; m_initBitrate = 22'000'000; m_maxBitrate = 30'000'000; break;
            }
            qInfo().nospace() << "PublishPipeline: max send resolution "
                << w << "x" << h << ", HIGH nominal=" << (m_layers[2].nominalBitrate/1000)
                << " kbps, GCC ceiling=" << (m_maxBitrate/1000) << " kbps";
            m_originalMaxBitrate = m_maxBitrate;
        }
        m_bweAutoCap.reset();
    }

    // Audio-source resilience (0.48.x): a microphone that won't OPEN must
    // never drop the whole call. We build the pipeline and try to PLAY it; if
    // the audio source is the reason PLAYING fails, we tear down and rebuild
    // with the next, more-defensive audio tier:
    //   tier 0 — the user's SELECTED capture device (if any)
    //   tier 1 — the SYSTEM-DEFAULT device (a stale / wrong-provider /
    //            friendly-name device id that wasapi2src can't resolve into an
    //            IMMDevice is the most common open failure — 0x80070057)
    //   tier 2 — a SILENT source, so the call still connects (peer hears
    //            silence) and CallManager shows a "microphone unavailable"
    //            banner, instead of the entire call dropping.
    int audioTier = 0;
    for (;;) {
    qDebug() << "PublishPipeline::start() — creating pipeline...";
    m_pipeline = gst_pipeline_new(nullptr);
    qDebug() << "PublishPipeline::start() — pipeline created:" << (void*)m_pipeline;

    qDebug() << "PublishPipeline::start() — creating webrtcbin...";
    m_webrtcbin = gst_element_factory_make("webrtcbin", nullptr);
    qDebug() << "PublishPipeline::start() — webrtcbin created:" << (void*)m_webrtcbin;
    // 1.2.1 -- its input clocksyncs off: a camera turned on mid-call sent ~8 fps (see the header).
    talq::disableWebrtcbinInputClocksync(m_webrtcbin, "PublishPipeline");

    if (!m_pipeline || !m_webrtcbin) {
        // m_webrtcbin (if created — created at :221) isn't bin-added until the
        // audio-chain gst_bin_add_many below (:480/:489/:498), all AFTER this
        // check, so it's still a floating ref here whenever m_pipeline itself
        // failed to construct. cleanup() only nulls m_webrtcbin (:1335)
        // without unreffing it — it assumes the pipeline already owns it —
        // so drop it here or it leaks silently on every retry through this
        // audio-tier loop. Nulled, not just unreffed: cleanup() also calls
        // g_signal_handlers_disconnect_by_data(m_webrtcbin, this) (:1257)
        // first, which would touch a freed element if we merely unreffed.
        if (m_webrtcbin) { gst_object_unref(m_webrtcbin); m_webrtcbin = nullptr; }
        emit error("Failed to create publish pipeline elements");
        cleanup();
        return false;
    }

    if (!stunServer.isEmpty()) {
        // Nextcloud returns "stun:host:port" but GStreamer needs "stun://host:port"
        QString gstStun = stunServer;
        if (gstStun.startsWith("stun:") && !gstStun.startsWith("stun://"))
            gstStun.replace("stun:", "stun://");
        qDebug() << "PublishPipeline: STUN server:" << gstStun;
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
            qDebug() << "PublishPipeline: media HTTP proxy:"
                     << talq::maskProxyCredentials(mediaProxy);
            g_object_set(m_webrtcbin, "http-proxy",
                         mediaProxy.toUtf8().constData(), nullptr);
            m_mediaProxyConfigured = true;
        }
    }

    // Disable ICE-TCP candidate gathering. GStreamer's ice-agent (GstWebRTCNice)
    // defaults ice-tcp to TRUE, but Janus runs with ICE-TCP disabled cluster-wide
    // (it needs ICE-Lite pairing too, which this deployment doesn't run) --
    // libnice then rejects any TCP-transport candidate arriving from the far end
    // (agent.c's priv_add_remote_candidate), so every TCP host candidate we
    // gather and trickle is guaranteed-useless dead weight. NOTE, verified
    // against libnice 0.1.23 source: that rejection is conditional on
    // `!agent->use_ice_tcp` -- it is THIS setting that creates it, not a libnice
    // invariant. The setting still earns its place (Janus has ICE-TCP off
    // cluster-wide, so the candidates would be useless regardless), but do not
    // cite the rejection as an independent reason for it.
    //
    // This does NOT disable TURN over TCP/TLS, and so does not disable the
    // http-proxy media path set above. The single use_ice_tcp guard on the TURN
    // path (agent.c:2977) also requires reliable_tcp, which libnice sets only
    // under OC2007 compatibility; webrtcbin builds its agent with
    // NICE_COMPATIBILITY_RFC5245, so that guard is dead code here. A TURN/TCP
    // relay candidate is emitted with transport UDP, which is why Janus accepts
    // it like any other relay candidate. Usually harmless
    // (a UDP candidate still gets through), but on a cross-region pairing it eats
    // into Janus's fixed ICE/DTLS give-up budget when it's the only batch that
    // arrives -- root-caused via the "Failed to add some remote candidates
    // (added 0, expected N)" Janus log line, 2026-07-02.
    {
        GObject *iceAgent = nullptr;
        g_object_get(m_webrtcbin, "ice-agent", &iceAgent, nullptr);
        if (iceAgent) {
            g_object_set(iceAgent, "ice-tcp", FALSE, nullptr);
            g_object_unref(iceAgent);
        }
    }

    // TURN relays come from the one plan every pipeline shares (TurnList.h /
    // TurnListPolicy.h). libnice refuses a 9th relay per component with a
    // g_warning, and on 2026-09-16 many of those at once reached a fatal GLib
    // race, so the plan counts RELAYS the way webrtcnice creates them and stops
    // at 8. Every POP gets a relay before any POP gets a second one, so the cap
    // can no longer drop a whole POP (Nextcloud sends POPs in config order, not
    // nearest-first). The plan decides WHICH relays exist, not which one ICE
    // prefers: webrtcnice applies them to libnice in hash-table order.
    const talq::GstTurnList turnList = talq::gstTurnList(turnServers);
    for (qsizetype i = 0; i < turnList.uris.size(); ++i) {
        qDebug() << "PublishPipeline: adding TURN relay" << turnList.logUris.at(i);
        gboolean ret = FALSE;
        g_signal_emit_by_name(m_webrtcbin, "add-turn-server", turnList.uris.at(i).constData(), &ret);
        if (!ret)
            qWarning() << "PublishPipeline: webrtcbin rejected TURN relay" << turnList.logUris.at(i);
    }

    // Audio capture — wasapi2src (best), wasapisrc (fallback), autoaudiosrc (last resort)
    // DEBUG: set TALQ_TEST_AUDIO=1 env var to use audiotestsrc (440Hz tone) for testing
    GstElement *audiosrc = nullptr;
    // Set only when the OS comms capture path actually engaged. Load-bearing:
    // it disables OUR canceller below, because stacking two of them is worse
    // than either alone (measured — see the aecEnabled comment).
    bool osAecActive = false;
    // TALQ_MIC=comms — own the capture IAudioClient so we can request
    // AudioCategory_Communications, the ONLY way to engage the endpoint's built-in
    // AEC. Measured on the Realtek mic array: default category = 0 effects, no AEC;
    // communications = 3 effects with AEC present and ON. wasapi2src never sets a
    // category (verified across all of GStreamer), so today that canceller is simply
    // switched off for us. See src/core/CommsCaptureSource.h for the full evidence.
    //
    // OPT-IN. Default behaviour is unchanged, and any failure falls through to the
    // normal tier selection below rather than breaking capture.
#ifdef Q_OS_WIN
    if (!qEnvironmentVariableIsSet("TALQ_TEST_AUDIO") && qgetenv("TALQ_MIC") == "comms") {
        GstElement *app = gst_element_factory_make("appsrc", "pub-audiosrc");
        if (app) {
            auto *cap = new talq::CommsCaptureSource();
            if (cap->start(app, audioDeviceId)) {
                // Tie the capture's lifetime to the element: when the pipeline drops
                // the appsrc, the thread is stopped and joined before the element goes.
                g_object_set_data_full(G_OBJECT(app), "talq-comms-capture", cap,
                                       [](gpointer p) {
                                           auto *c = static_cast<talq::CommsCaptureSource *>(p);
                                           c->stop();
                                           delete c;
                                       });
                audiosrc = app;
                osAecActive = m_osAecActive = true;
                qInfo() << "PublishPipeline: mic via CommsCaptureSource "
                           "(AudioCategory_Communications — OS effect chain engaged)";
            } else {
                delete cap;
                gst_object_unref(app);
                if (m_noMicFallback) {
                    // A ring pre-build judged the endpoint THIS path opens (with no mic
                    // selected, the communications default); the normal path below may
                    // open another one (the console default). No fallback: fail the build.
                    qWarning() << "PublishPipeline: TALQ_MIC=comms unavailable and this build takes no"
                                  " microphone fallback (ring pre-build) -- failing the build";
                    // webrtcbin is not in the pipeline yet (it is added with the audio
                    // chain below): drop it as the element check at the top of the loop does.
                    if (m_webrtcbin) { gst_object_unref(m_webrtcbin); m_webrtcbin = nullptr; }
                    emit error("Ring pre-build: the communications microphone did not start");
                    cleanup();
                    return false;
                }
                qWarning() << "PublishPipeline: TALQ_MIC=comms unavailable; "
                              "using the normal capture path";
            }
        }
    }
#endif
    if (audiosrc) {
        // already built above
    } else if (qEnvironmentVariableIsSet("TALQ_TEST_AUDIO")) {
        audiosrc = gst_element_factory_make("audiotestsrc", "pub-audiosrc");
        // TALQ_TEST_AUDIO_VOL lets the AGC harness feed a known-quiet tone
        // (e.g. 0.1 ≈ -20 dBFS peak) so the gain boost is observable. Default
        // 0.8 matches audiotestsrc's own default (loud) for other scenarios.
        double testVol = 0.8;
        if (qEnvironmentVariableIsSet("TALQ_TEST_AUDIO_VOL"))
            testVol = qEnvironmentVariable("TALQ_TEST_AUDIO_VOL").toDouble();
        g_object_set(audiosrc, "is-live", TRUE, "wave", 0, "freq", 440.0,
                     "volume", testVol, nullptr);
        qDebug() << "PublishPipeline: audio source: audiotestsrc (TEST MODE) vol=" << testVol;
    } else if (audioTier >= 2) {
        // Tier 2 — every real capture device failed to OPEN. Substitute a
        // SILENT live source so the audio m-line still negotiates and the call
        // CONNECTS (peer hears silence) instead of dropping. CallManager shows
        // the "microphone unavailable" banner (audioError, emitted below).
        audiosrc = gst_element_factory_make("audiotestsrc", "pub-audiosrc");
        if (audiosrc)
            g_object_set(audiosrc, "is-live", TRUE, "wave", 4 /* silence */,
                         "volume", 0.0, nullptr);
        qWarning() << "PublishPipeline: audio tier 2 — SILENT source "
                      "(microphone could not be opened; call stays up)";
    } else {
        // Tier 0 = the user's selected device (if one is set). Tier 1 = system
        // default (drop the explicit device — the usual culprit is a device id
        // wasapi2src can't resolve into an IMMDevice).
        const bool useSelected = (audioTier == 0) && !audioDeviceId.isEmpty();
        audiosrc = gst_element_factory_make("wasapi2src", "pub-audiosrc");
        if (audiosrc) {
            // AEC reference (buildFarEndTail, "pub-aec-ref", ~line 3208) runs its
            // wasapi2src with low-latency=TRUE. This capture leg ran at default
            // buffering, so the two legs were asymmetric — the reference stayed
            // close to real time while the mic sat behind extra device buffering,
            // which inflates the capture<->reference delay AEC3 has to model (its
            // delay search window is finite). Measured overnight in a silent room:
            // only ~10.9 dB mean cancellation (healthy AEC3 is 30-40 dB) despite a
            // fully continuous reference (77/82 samples steady at -24.42..-24.43
            // dB) — ruling out a starved-reference cause and pointing at
            // delay/convergence instead. low-latency is documented by the plugin
            // itself as "Optimize all settings for lowest latency. Always safe to
            // enable." — match the reference leg's setting here.
            g_object_set(audiosrc, "low-latency", TRUE, nullptr);
            qDebug() << "PublishPipeline: audio source: wasapi2src"
                     << (useSelected ? "(selected device)" : "(system default)");
            if (useSelected)
                g_object_set(audiosrc, "device", audioDeviceId.toUtf8().constData(), nullptr);
        } else {
            audiosrc = gst_element_factory_make("wasapisrc", "pub-audiosrc");
            if (audiosrc) {
                g_object_set(audiosrc, "low-latency", FALSE, nullptr);
                qDebug() << "PublishPipeline: audio source: wasapisrc"
                         << (useSelected ? "(selected device)" : "(system default)");
                if (useSelected)
                    g_object_set(audiosrc, "device", audioDeviceId.toUtf8().constData(), nullptr);
            } else {
                audiosrc = gst_element_factory_make("autoaudiosrc", "pub-audiosrc");
                qDebug() << "PublishPipeline: audio source: autoaudiosrc";
            }
        }
        if (useSelected)
            qDebug() << "PublishPipeline: using audio input device" << audioDeviceId;
    }

    GstElement *audioconvert = gst_element_factory_make("audioconvert", nullptr);
    GstElement *audioresample = gst_element_factory_make("audioresample", nullptr);
    // Dedicated mute stage. setMuted() used to toggle the SOURCE's "mute"
    // property, but only wasapi2src exposes one — the wasapisrc and
    // autoaudiosrc fallbacks silently ignored it, so on those boxes the mic
    // kept transmitting while the UI showed muted (field 2026-07-06, Kalin↔a tester:
    // "mic didn't mute though I saw him muted"). A `volume` element ALWAYS
    // supports "mute" and sits after audioconvert (uniform format), so mute is
    // enforced regardless of which source backend was selected.
    GstElement *volume = gst_element_factory_make("volume", "pub-volume");

    // ─── TALQ_TEST_NEAREND: a SYNTHETIC NEAR-END TALKER, for double-talk ─────────
    //
    // THE MISSING TEST. Every AEC measurement in this cycle has been far-end-only
    // single talk, and on that the shipping chain suppresses echo 8-14 dB BELOW the
    // room noise floor — inaudible, and it aces every comparison. But every engine
    // measured also sits BELOW its own idle floor while the far end is active, i.e.
    // it ducks the WHOLE near-end signal rather than just the echo. That is precisely
    // what harms DOUBLE-TALK, and no rig here could produce a near-end talker, so the
    // one failure mode that matches "my voice cuts out when the other person speaks"
    // has never been measured at all.
    //
    // This mixes a synthetic talker into the capture leg AFTER pub-volume (so mute
    // still works) and BEFORE the AEC stage, so the canceller sees near-end and echo
    // together exactly as it would in a real double-talk moment.
    //
    // 660 Hz against the far end's 440 Hz: a different pitch so the two are separable
    // by ear and never mistaken for each other in a log.
    //
    // THE MEASUREMENT IT ENABLES — near-end preservation, gain-invariant:
    //     duck_db = median(near injected, far LOUD) - median(near injected, far MUTED)
    // A large negative number means the canceller is eating the near-end talker while
    // the far end speaks. THAT is the user-visible defect this whole investigation has
    // been unable to see.
    GstElement *nearMixer = nullptr, *nearSrc = nullptr;
    if (qEnvironmentVariableIsSet("TALQ_TEST_NEAREND")) {
        nearMixer = gst_element_factory_make("audiomixer", "pub-near-mixer");
        nearSrc   = gst_element_factory_make("audiotestsrc", "pub-near-talker");
        if (nearMixer && nearSrc) {
            double nearVol = 0.3;   // well below the far end, like a real talker vs echo
            if (qEnvironmentVariableIsSet("TALQ_TEST_NEAREND_VOL"))
                nearVol = qEnvironmentVariable("TALQ_TEST_NEAREND_VOL").toDouble();
            g_object_set(nearSrc, "wave", 0 /*sine*/, "freq", 660.0, "is-live", TRUE,
                         "volume", nearVol, nullptr);
            qInfo() << "PublishPipeline: TALQ_TEST_NEAREND — injecting a synthetic 660 Hz "
                       "near-end talker at vol" << nearVol
                    << "(double-talk test; the far end is 440 Hz)";
        } else {
            if (nearMixer) { gst_object_unref(nearMixer); nearMixer = nullptr; }
            if (nearSrc)   { gst_object_unref(nearSrc);   nearSrc   = nullptr; }
            qWarning() << "PublishPipeline: TALQ_TEST_NEAREND requested but audiomixer/"
                          "audiotestsrc unavailable — NO near-end talker will be injected, "
                          "so any double-talk number from this run is VOID";
        }
    }
    GstElement *level = gst_element_factory_make("level", "pub-level");
    GstElement *opusenc = gst_element_factory_make("opusenc", nullptr);
    GstElement *rtpopuspay = gst_element_factory_make("rtpopuspay", "pub-rtpopuspay");

    // 0.41.0-beta — explicit Opus voice-mode + FEC, the usual call-app recipe.
    // GStreamer default is bitrate=64000, audio-type=generic, inband-fec=false.
    // Voice mode picks the SILK-hybrid path that libwebrtc-based clients
    // use for live calls; FEC restores quietly-attenuated frames on 1-2%
    // packet loss; dtx=FALSE keeps the silence-suppression OFF so peers
    // don't read inter-sentence gaps as drop-outs. complexity=10 is the
    // best-quality setting at negligible CPU cost on modern hardware.
    if (opusenc) {
        g_object_set(opusenc,
                     "bitrate",       48000,
                     "inband-fec",    TRUE,
                     "dtx",           FALSE,
                     "complexity",    10,
                     nullptr);
        gst_util_set_object_arg(G_OBJECT(opusenc), "audio-type",   "voice");
        gst_util_set_object_arg(G_OBJECT(opusenc), "bitrate-type", "cbr");
    }

    if (!audiosrc || !audioconvert || !audioresample || !volume || !level || !opusenc || !rtpopuspay) {
        // Not yet bin-added (that happens further down), so nothing else owns
        // these floating refs and cleanup() only unrefs the pipeline. Same
        // story for m_webrtcbin (created above at :221): it isn't bin-added
        // until the branch below (:480/:489/:498), and cleanup() only nulls
        // it (:1335) without unreffing — so it must be dropped here too.
        auto freeIf = [](GstElement *&e) { if (e) { gst_object_unref(e); e = nullptr; } };
        freeIf(audiosrc); freeIf(audioconvert); freeIf(audioresample);
        freeIf(volume); freeIf(level); freeIf(opusenc); freeIf(rtpopuspay);
        freeIf(m_webrtcbin);
        emit error("Failed to create audio capture elements");
        cleanup();
        return false;
    }
    // Apply the current mute state at build time (a rebuild mid-call — e.g.
    // device switch — must not silently un-mute).
    g_object_set(volume, "mute", m_muted ? TRUE : FALSE, nullptr);

    // Configure level element: report every 100ms
    g_object_set(level, "post-messages", TRUE, "interval", (guint64)100000000, nullptr);

    // 0.51.x AEC single-pipeline fix: build the inline playout tail (probe +
    // shared real wasapi2sink) in THIS pipeline BEFORE webrtcdsp is configured,
    // so the webrtcechoprobe is present for the dsp's probe lookup (the single
    // pipeline's two-phase NULL→READY→PAUSED registers the probe before the dsp
    // acquires it) and a tail-build failure degrades to AEC-off instead of a
    // "No echo probe" call drop.
    // Engine choice is needed by THREE places — the far-end tail below (which must
    // carry a ProcessReverseStream probe), configureCaptureDsp (which must not enable
    // a second canceller), and the capture chain assembly. Declared once, here, above
    // all of them. Deciding it later would mean the DSP was already configured with
    // echo-cancel ON and both cancellers would run: the exact stacking that gated the
    // stream on the OS-AEC path.
    const bool useAec3Engine = (qgetenv("TALQ_AEC_ENGINE") == "aec3");

    // When the OS is doing the cancelling, do not build our reference tail at all:
    // it feeds a canceller we are about to switch off, and the probe/loopback capture
    // costs a WASAPI stream for nothing. Clearing m_aecEnabled here also keeps every
    // later m_aecEnabled check (the erle-proxy log, the retry path) consistent.
    if (m_aecEnabled && osAecActive) {
        qInfo() << "PublishPipeline: OS comms AEC active — skipping the far-end "
                   "reference tail (nothing downstream will use it)";
        m_aecEnabled = false;
    }
    // AEC align: one cell per build (a rebuild must not inherit a worker, a lock or a shift).
    // Inert -- no cell, no taps, today's exact path -- unless OUR canceller will run on a
    // loopback reference we build: AEC on, no OS canceller, not the direct AEC3 engine (it
    // ignores PTS), webrtcdsp present (no webrtcdsp, no aecCaps), and the mode is not off.
    // The id pairs a build's ref-N / mic-N dumps with its log lines.
    stopAlignController();
    {
        static std::atomic<int> buildGen{0};
        m_aecBuildId = buildGen.fetch_add(1);
        if (m_aecEnabled && !osAecActive && !useAec3Engine) {
            const talq::AlignParams ap = talq::AlignParams::fromEnvironment();
            bool dspPresent = false;
            if (ap.mode != talq::AlignMode::Off) {
                if (GstElementFactory *f = gst_element_factory_find("webrtcdsp")) {
                    dspPresent = true;
                    gst_object_unref(f);
                }
            }
            if (dspPresent) {
                m_align = std::make_shared<AecAlignCell>();
                m_align->params = ap;
                m_align->buildId = m_aecBuildId;
                m_align->mode.store(static_cast<int>(ap.mode));
            }
        }
    }
    if (m_aecEnabled && !buildFarEndTail()) {
        qWarning() << "PublishPipeline: AEC playout tail failed — disabling AEC for this call";
        m_aecEnabled = false;
        m_align.reset();   // the tail never got its probes: nothing to align
    }

    // Optional WebRTC DSP (webrtcdsp): noise suppression and/or automatic gain
    // control on the capture leg. Each is independently gated by its own
    // setting (both default ON); the element is created if EITHER is enabled
    // and the plugin is present. If the plugin is missing we fall back to the
    // plain chain so calls still work on installs without libgstwebrtcdsp.
    GstElement *webrtcdsp = nullptr;
    GstElement *aecCaps = nullptr;   // 48k/S16LE/mono pin before webrtcdsp (AEC only)
    {
        QSettings s("TalQ", "TalQ");
        s.beginGroup("Audio");
        const bool nsEnabled = s.value("noiseSuppression", true).toBool();
        bool agcEnabled      = s.value("audioAutoGainControl", true).toBool();
        s.endGroup();
        // Deterministic override for the TALQ_TEST_AUDIO_AGC harness: force AGC
        // on ("1") or off ("0") regardless of the persisted setting so the test
        // doesn't depend on whatever the dev machine last saved.
        if (qEnvironmentVariableIsSet("TALQ_FORCE_AGC"))
            agcEnabled = (qgetenv("TALQ_FORCE_AGC") != "0");
        // echo-cancel (AEC) is driven by CallManager, NOT this setting block:
        // m_aecEnabled is only true once the shared webrtcechoprobe bus is
        // already PLAYING (SharedFarEndBus, brought up before this publisher).
        // That ordering is what makes gst_webrtc_dsp_start succeed instead of
        // failing "No echo probe found" and dropping the call. See
        // docs/aec-design.md. If m_aecEnabled is false, echo-cancel stays off.
        // TWO CANCELLERS IN SERIES IS WORSE THAN EITHER ALONE — measured, not feared.
        //
        // With the OS comms chain supplying already-processed audio, our webrtcdsp AEC
        // sees far-end energy it cannot cancel linearly and falls back on its residual
        // suppressor, gating the stream. The raw-device instrument proved the mic was
        // healthy the whole time (peak -6..-17 dBFS, ZERO all-zero blocks, ZERO
        // WASAPI-SILENT flags across 9026 blocks) while downstream went 65% digitally
        // silent — and ONLY when the far end was loud. Mute the far end and the silence
        // count fell to 0/101 with the median RISING. The gate was ours, not Windows'.
        //
        // So when the OS is cancelling, we must not: no echo-cancel on webrtcdsp, and
        // no far-end tail (built later, also gated on m_aecEnabled). NS/AGC decisions
        // are unaffected.
        // m_aecEnabled was already cleared above when osAecActive, so `&& !osAecActive`
        // is belt-and-braces rather than load-bearing. The announcement that used to sit
        // here was a DEAD BRANCH for the same reason — it tested (osAecActive &&
        // m_aecEnabled), which can no longer both hold. Ground truth is the unconditional
        // "webrtcdsp NS=/AGC=/AEC=" line below, which reports what actually reached
        // configureCaptureDsp() rather than what we intended.
        const bool aecEnabled = m_aecEnabled && !osAecActive && !useAec3Engine;
        if (useAec3Engine && m_aecEnabled)
            qInfo() << "PublishPipeline: TALQ_AEC_ENGINE=aec3 — webrtcdsp echo-cancel OFF, "
                       "our own AudioProcessing will cancel instead";
        if (nsEnabled || agcEnabled || aecEnabled) {
            webrtcdsp = gst_element_factory_make("webrtcdsp", "pub-webrtcdsp");
            if (webrtcdsp) {
                // ⚠ THIRD INSTANCE OF THE SAME STACKING BUG. On the AEC3 path our own
                // AudioProcessing already runs noise suppression at the same level, so
                // leaving webrtcdsp's NS on put TWO high-level suppressors in series —
                // on an element whose own documentation says each level is bought with
                // "a higher speech distortion". Same shape as the double canceller
                // (OS AEC + webrtcdsp) and the double AEC: a second copy of a stage
                // that was already doing the job, quietly degrading the signal.
                //
                // When the AEC3 engine owns the chain it owns NS too; webrtcdsp is then
                // only a pass-through for AGC.
                const bool dspNs = nsEnabled && !useAec3Engine;
                if (nsEnabled && useAec3Engine)
                    qInfo() << "PublishPipeline: AEC3 engine owns noise suppression — "
                               "webrtcdsp NS disabled (two suppressors in series distort speech)";
                // Same config helper the AGC harness (talq-agc-test) exercises.
                talq::configureCaptureDsp(webrtcdsp, dspNs, agcEnabled,
                                          aecEnabled, "talq-aec-probe");
                qInfo() << "PublishPipeline: webrtcdsp NS=" << dspNs
                        << "AGC=" << agcEnabled << "AEC=" << aecEnabled;
            } else {
                qWarning() << "PublishPipeline: webrtcdsp unavailable; "
                              "continuing without NS/AGC/AEC";
            }
        }

        // AEC needs the capture leg pinned to the probe's exact format
        // (48k/S16LE/MONO — mono also avoids the wap-1.x stereo-collapse bug).
        // Inserted between audioresample and webrtcdsp only when AEC is on.
        //
        // ⚠ ALSO REQUIRED BY THE DIRECT AEC3 ENGINE, and forgetting that made the
        // engine silently not exist. aecEnabled is deliberately FALSE when
        // useAec3Engine is set (so webrtcdsp's canceller stays off), which meant this
        // capsfilter was never created — and the near-leg branch guards on
        // `aecCaps && webrtcdsp && useAec3Engine`, so it fell through to the ordinary
        // chain while the far leg, which re-reads the env var itself, happily reported
        // itself wired. Two of four wiring lines appeared: exactly the two that do not
        // require the engine to exist.
        //
        // AEC3 needs this pinning MORE than webrtcdsp does: ProcessStream accepts only
        // exactly 480 int16 mono samples per 10 ms frame.
        if ((aecEnabled || useAec3Engine) && webrtcdsp) {
            aecCaps = gst_element_factory_make("capsfilter", "pub-aec-caps");
            if (aecCaps) {
                GstCaps *ac = gst_caps_from_string(
                    "audio/x-raw,rate=48000,format=S16LE,channels=1,layout=interleaved");
                g_object_set(aecCaps, "caps", ac, nullptr);
                gst_caps_unref(ac);
            }
        }
    }

#if defined(TALQ_WITH_AEC3)
    // TALQ_AEC_ENGINE=aec3 — run OUR OWN AudioProcessing instead of webrtcdsp's
    // echo-cancel. Inserted between aecCaps and webrtcdsp: audiobuffersplit chops the
    // stream into exact 10 ms frames (AEC3 accepts no other size), and a buffer probe
    // hands each frame to ProcessStream in place. webrtcdsp stays in the chain for
    // NS/AGC with echo-cancel switched off, so the two cancellers cannot fight — the
    // mistake that gated the stream when the OS canceller was engaged.
    //
    // OPT-IN and default-off. This exists so the two engines can be compared IN A REAL
    // CALL: the bench measures far-end-only single talk in a quiet room, where the
    // existing chain already suppresses echo to 7.8 dB BELOW the noise floor. Whatever
    // is wrong in the field is not what this rig reproduces.
    GstElement *aec3Split = nullptr;
    if (useAec3Engine && !(aecCaps && webrtcdsp)) {
        // Never fall through quietly. The engine silently not existing — because a
        // guard operand was false — is exactly how this failed the first time, and
        // from the outside it is indistinguishable from "the engine ran and did
        // nothing", which is the worst possible way to lose a measurement.
        qWarning().nospace()
            << "PublishPipeline: TALQ_AEC_ENGINE=aec3 requested but the chain cannot host it "
            << "(aecCaps=" << (aecCaps ? "ok" : "NULL")
            << " webrtcdsp=" << (webrtcdsp ? "ok" : "NULL")
            << ") — running the ORDINARY chain; any AEC3 numbers from this run are void";
    }
    if (aecCaps && webrtcdsp && useAec3Engine) {
        m_aec3 = std::make_unique<talq::Aec3Processor>();
        const int nsLvl = qEnvironmentVariableIsSet("TALQ_NS_LEVEL")
                        ? qEnvironmentVariable("TALQ_NS_LEVEL").toInt() : 2;
        const bool mobile = qgetenv("TALQ_AEC_MOBILE") == "1";
        if (qEnvironmentVariableIsSet("TALQ_AEC_DELAY_MS")) {
            bool ok = false;
            const int d = qEnvironmentVariable("TALQ_AEC_DELAY_MS").toInt(&ok);
            if (ok && d >= 0 && d <= 500) m_aec3DelayMs = d;
        }
        if (m_aec3->init(/*exportLinear=*/false, mobile, nsLvl)) {
            aec3Split = gst_element_factory_make("audiobuffersplit", "pub-aec3-split");
            if (aec3Split) {
                // 10 ms — GstAudioBufferSplit takes a fraction, not a duration in ns.
                g_object_set(aec3Split, "output-buffer-duration", 1, 100, nullptr);
                qInfo() << "PublishPipeline: AEC engine = AEC3 DIRECT "
                           "(webrtcdsp echo-cancel disabled; NS/AGC unchanged)"
                        << "mobile_mode=" << mobile << "stream_delay_ms=" << m_aec3DelayMs;
            } else {
                qWarning() << "PublishPipeline: audiobuffersplit unavailable — "
                              "falling back to the webrtcdsp canceller";
                m_aec3.reset();
            }
        } else {
            m_aec3.reset();
        }
    }
#endif

    // Near-end injection is done ONCE here rather than in each of the four chain
    // variants below — editing all four is how a stage ends up wired in three of them
    // and silently missing from the fourth. `capTail` is what every variant links
    // onward from: the mixer when a synthetic talker is active, plain `volume`
    // otherwise, so the default path is byte-for-byte what it was.
    GstElement *capTail = volume;
    if (nearMixer && nearSrc) {
        GstElement *nearConv = gst_element_factory_make("audioconvert", "pub-near-conv");
        if (nearConv) {
            gst_bin_add_many(GST_BIN(m_pipeline), nearMixer, nearSrc, nearConv, nullptr);
            // audiomixer needs matching caps on every sink pad, hence the converter on
            // the synthetic branch. These three ARE in the bin now, so they can link
            // here — but `volume` is NOT: it only enters the pipeline in each variant's
            // gst_bin_add_many further down. Linking volume->nearMixer here therefore
            // failed on 4 of 4 paths with "don't share a common ancestor", and capTail
            // silently stayed `volume` — no talker in the signal at all.
            //
            // Hoisting the injection into one place was right; hoisting it ABOVE the
            // bin-add turned a 1-in-4 gap into a 4-in-4 one. The volume->nearMixer link
            // now happens in linkCaptureHead() below, which every variant calls AFTER
            // its bin-add.
            if (gst_element_link_many(nearSrc, nearConv, nearMixer, nullptr)) {
                capTail = nearMixer;
            } else {
                qWarning() << "PublishPipeline: near-end talker branch failed to link — "
                              "running WITHOUT it; any double-talk number is VOID";
                nearMixer = nullptr;
            }
        }
    }

    // The capture head, linked in ONE place and called by every variant AFTER its
    // gst_bin_add_many — which is the ordering constraint the previous attempt broke.
    // Returns false if either hop fails, so a missing talker can never be silent.
    auto linkCaptureHead = [&]() -> bool {
        if (!gst_element_link_many(audiosrc, audioconvert, volume, nullptr))
            return false;
        if (!nearMixer) return true;
        if (!gst_element_link(volume, nearMixer)) {
            qWarning() << "PublishPipeline: volume->near-mixer link FAILED — no near-end "
                          "talker in the signal; any double-talk number is VOID";
            return false;
        }
        return true;
    };

    // pub-volume sits right after audioconvert in every variant so mute is
    // enforced at the local source regardless of DSP/AEC configuration.
#if defined(TALQ_WITH_AEC3)
    if (aec3Split && webrtcdsp && aecCaps) {
        gst_bin_add_many(GST_BIN(m_pipeline), audiosrc, audioconvert, volume, audioresample,
                         aecCaps, aec3Split, webrtcdsp, level, opusenc, rtpopuspay,
                         m_webrtcbin, nullptr);
        if (!linkCaptureHead()
            || !gst_element_link_many(capTail, audioresample,
                                   aecCaps, aec3Split, webrtcdsp, level, opusenc,
                                   rtpopuspay, nullptr)) {
            emit error("Failed to link audio capture chain (aec3)");
            cleanup();
            return false;
        }
        // Process each 10 ms frame in place, BEFORE webrtcdsp sees it.
        if (GstPad *sp = gst_element_get_static_pad(aec3Split, "src")) {
            gst_pad_add_probe(sp, GST_PAD_PROBE_TYPE_BUFFER,
                [](GstPad *, GstPadProbeInfo *info, gpointer user) -> GstPadProbeReturn {
                    auto *self = static_cast<PublishPipeline *>(user);
                    if (!self->m_aec3) return GST_PAD_PROBE_OK;
                    GstBuffer *b = gst_pad_probe_info_get_buffer(info);
                    if (!b || !(b = gst_buffer_make_writable(b))) return GST_PAD_PROBE_OK;
                    GstMapInfo m;
                    if (gst_buffer_map(b, &m, GST_MAP_READWRITE)) {
                        if (m.size == (gsize)talq::Aec3Processor::kFrameSamples * 2) {
                            // AECM (mobile_mode) REQUIRES a stream delay and returns
                            // -11 (kStreamParameterNotSetError) without one. Setting it
                            // per frame is cheap and keeps AEC3 and AECM on the same
                            // path. TALQ_AEC_DELAY_MS overrides the default for sweeps.
                            self->m_aec3->setStreamDelayMs(self->m_aec3DelayMs);

                            // ⚠ HONOUR THE RETURN VALUE. Ignoring it meant a REJECTED
                            // frame was forwarded UNCANCELLED: the aec3-mobile arm
                            // emitted ~96 clean, plausible samples for a canceller that
                            // had never processed a single frame, and only a per-leg
                            // arm-identity check caught it. Silent passthrough is the
                            // worst failure mode this code can have — it looks exactly
                            // like a working canceller that happens to be poor.
                            if (!self->m_aec3->processNearEnd(reinterpret_cast<int16_t *>(m.data))) {
                                if (++self->m_aec3Rejects == 1 || self->m_aec3Rejects % 100 == 0)
                                    qWarning().nospace()
                                        << "PublishPipeline: AEC3 REJECTED frame #"
                                        << self->m_aec3Rejects
                                        << " — audio is passing through UNCANCELLED. "
                                           "Any echo measurement from this run is VOID.";
                            }
                        }
                        gst_buffer_unmap(b, &m);
                    }
                    GST_PAD_PROBE_INFO_DATA(info) = b;
                    return GST_PAD_PROBE_OK;
                }, this, nullptr);
            gst_object_unref(sp);
        }
    } else
#endif
    if (webrtcdsp && aecCaps) {
        // AEC chain: …audioconvert → volume → audioresample → aecCaps → webrtcdsp → level…
        gst_bin_add_many(GST_BIN(m_pipeline), audiosrc, audioconvert, volume, audioresample,
                         aecCaps, webrtcdsp, level, opusenc, rtpopuspay, m_webrtcbin, nullptr);
        if (!linkCaptureHead()
            || !gst_element_link_many(capTail, audioresample,
                                   aecCaps, webrtcdsp, level, opusenc, rtpopuspay, nullptr)) {
            emit error("Failed to link audio capture chain");
            cleanup();
            return false;
        }
    } else if (webrtcdsp) {
        gst_bin_add_many(GST_BIN(m_pipeline), audiosrc, audioconvert, volume, audioresample,
                         webrtcdsp, level, opusenc, rtpopuspay, m_webrtcbin, nullptr);
        if (!linkCaptureHead()
            || !gst_element_link_many(capTail, audioresample,
                                   webrtcdsp, level, opusenc, rtpopuspay, nullptr)) {
            emit error("Failed to link audio capture chain");
            cleanup();
            return false;
        }
    } else {
        gst_bin_add_many(GST_BIN(m_pipeline), audiosrc, audioconvert, volume, audioresample,
                         level, opusenc, rtpopuspay, m_webrtcbin, nullptr);
        if (!linkCaptureHead()
            || !gst_element_link_many(capTail, audioresample,
                                   level, opusenc, rtpopuspay, nullptr)) {
            emit error("Failed to link audio capture chain");
            cleanup();
            return false;
        }
    }

    // 0.79.0 pre-DSP level tap (see PreDspCell). Only where the capture leg is pinned to
    // 48k/S16LE/mono, i.e. the AEC chains; elsewhere there is no `aecCaps` and no tap.
    if (aecCaps) installPreDspTap(aecCaps);
    // The reference tap is already in the tail; if the capture chain turned out not to host the
    // canceller after all, stand it down (it then does nothing at all).
    if (m_align && !aecCaps) {
        m_align->inert.store(true);
        m_align.reset();
    }

    // Force a known SSRC via capsfilter between payloader and webrtcbin.
    // This ensures webrtcbin's internal rtpbin uses the SAME SSRC in both
    // the SDP and on the wire. Without this, rtpbin generates its own SSRC
    // which doesn't match the SDP, causing Janus to drop packets.
    guint32 audioSsrc = g_random_int();
    m_audioSsrc = audioSsrc;   // labels the audio leg in [TXSTATS]
    g_object_set(rtpopuspay, "ssrc", audioSsrc, nullptr);
    GstElement *audioCapsFilter = gst_element_factory_make("capsfilter", "pub-audio-ssrc-filter");
    if (!audioCapsFilter) {
        // Everything upstream (audiosrc..rtpopuspay, m_webrtcbin) is already
        // bin-added by the branch above (:479-498), so there is nothing else
        // floating to free here — same story as simulcastCaps below (:997).
        emit error("Failed to create audio SSRC capsfilter");
        cleanup();
        return false;
    }
    {
        GstCaps *ssrcCaps = gst_caps_from_string("application/x-rtp");
        gst_caps_set_simple(ssrcCaps, "ssrc", G_TYPE_UINT, audioSsrc, nullptr);
        g_object_set(audioCapsFilter, "caps", ssrcCaps, nullptr);
        gst_caps_unref(ssrcCaps);
    }
    gst_bin_add(GST_BIN(m_pipeline), audioCapsFilter);
    gst_element_link(rtpopuspay, audioCapsFilter);

    GstPad *rtpSrcPad = gst_element_get_static_pad(audioCapsFilter, "src");
    GstPad *sinkPad = gst_element_request_pad_simple(m_webrtcbin, "sink_%u");
    if (gst_pad_link(rtpSrcPad, sinkPad) != GST_PAD_LINK_OK) {
        emit error("Failed to link RTP to webrtcbin");
        gst_object_unref(rtpSrcPad);
        gst_object_unref(sinkPad);
        cleanup();
        return false;
    }
    qDebug() << "PublishPipeline: forced audio SSRC" << audioSsrc << "via capsfilter";

    // Force standard OPUS (not MULTIOPUS) — Janus doesn't support multichannel Opus
    GstWebRTCRTPTransceiver *audioTransceiver = nullptr;
    g_object_get(sinkPad, "transceiver", &audioTransceiver, nullptr);
    if (audioTransceiver) {
        GstCaps *audioCaps = gst_caps_from_string(
            "application/x-rtp,media=audio,encoding-name=OPUS,payload=111,clock-rate=48000,encoding-params=(string)2");
        g_object_set(audioTransceiver,
                     "direction", GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY,
                     "codec-preferences", audioCaps,
                     nullptr);
        gst_caps_unref(audioCaps);
        qDebug() << "PublishPipeline: configured audio transceiver (sendonly, OPUS)";
        gst_object_unref(audioTransceiver);
    }

    gst_object_unref(rtpSrcPad);
    gst_object_unref(sinkPad);

    // MCU mode: ALWAYS include a video track in the publisher SDP.
    // Janus videoroom expects video from all publishers — without it, remote
    // subscribers get "not sending yet for video" and the call never connects.
    //
    // Architecture (funnel + valve flips): both dummy and camera sources are
    // permanently linked to a funnel element via valves. Only one valve is
    // open at a time. Switching is just a pair of g_object_set("drop") calls.
    // No unlinking, no relinking, no pad swaps.
    // --- Simulcast architecture (#132): a single shared chain feeds an
    // outputTee, which fans out into N=3 parallel encoder branches —
    // one per simulcast layer (rid l/m/h at 180p/360p/720p). Each branch
    // links to its own webrtcbin sink_%u pad; per-transceiver
    // codec-preferences carry `rid`, and webrtcbin emits a consolidated
    // a=simulcast: send l;m;h block in the SDP offer.

    // Funnel + shared input (unchanged from single-stream): dummy & camera
    // multiplex into one constant 1280x720@30 source feed.
    m_funnel = gst_element_factory_make("funnel", "pub-funnel");
    if (!m_funnel) { emit error("funnel"); cleanup(); return false; }

    // --- Dummy branch (unchanged) ---
    m_dummySrc   = gst_element_factory_make("videotestsrc", "pub-dummyvideo");
    m_dummyCaps  = gst_element_factory_make("capsfilter", "pub-dummycaps");
    m_dummyConv  = gst_element_factory_make("videoconvert", "pub-dummyconv");
    m_dummyValve = gst_element_factory_make("valve", "pub-dummyvalve");
    if (!m_dummySrc || !m_dummyCaps || !m_dummyConv || !m_dummyValve) {
        // Not yet bin-added, so nothing else owns these floating refs and
        // cleanup() only unrefs the pipeline. m_funnel (created just above at
        // :555) is the same story — it isn't bin-added until :592, alongside
        // these, and cleanup() only nulls it (:1311) without unreffing.
        auto freeIf = [](GstElement *&e) { if (e) { gst_object_unref(e); e = nullptr; } };
        freeIf(m_dummySrc); freeIf(m_dummyCaps);
        freeIf(m_dummyConv); freeIf(m_dummyValve);
        freeIf(m_funnel);
        emit error("Failed to create dummy video source"); cleanup(); return false;
    }
    g_object_set(m_dummySrc, "pattern", 2 /* black */, "is-live", TRUE, nullptr);
    {
        // Camera-off "mute" dummy. Upstream NC Talk (spreed v23.0.4 +
        // libwebrtc BlackVideoEnforcer) feeds the sender a CAMERA-
        // RESOLUTION black canvas at ~10 fps for the first 5 s of mute,
        // then halts. We don't know the actual camera resolution at
        // start() time (enableCamera selects it later), so we use
        // upstream's documented fallback: 640x480 @ 10 fps. The 5 s
        // halt timer below closes the valve so RTP genuinely goes
        // silent after the grace window — the wire-state portion of
        // the upstream conformance fix. Previously 16x16 @ 1 fps was
        // shipped, which let GCC + jitterbuffer converge to dummy-
        // stream parameters and produced the deterministic asymmetric
        // callee-mid-call-camera-on chop (#111 / #135).
        GstCaps *lowCaps = gst_caps_from_string(
            "video/x-raw,width=640,height=480,framerate=10/1");
        g_object_set(m_dummyCaps, "caps", lowCaps, nullptr);
        gst_caps_unref(lowCaps);
    }
    g_object_set(m_dummyValve, "drop", FALSE, nullptr);

    gst_bin_add_many(GST_BIN(m_pipeline), m_funnel,
                     m_dummySrc, m_dummyCaps, m_dummyConv, m_dummyValve, nullptr);
    gst_element_link_many(m_dummySrc, m_dummyCaps, m_dummyConv, m_dummyValve, nullptr);

    {
        GstPad *dummyValveSrc = gst_element_get_static_pad(m_dummyValve, "src");
        GstPad *funnelSink = gst_element_request_pad_simple(m_funnel, "sink_%u");
        gst_pad_link(dummyValveSrc, funnelSink);
        gst_object_unref(dummyValveSrc);
        gst_object_unref(funnelSink);
    }

    // --- Shared convert/scale → constant 1280x720@30 caps → outputTee ---
    GstElement *sharedConvert = gst_element_factory_make("videoconvert", "pub-shared-conv");
    m_sharedScale = gst_element_factory_make("videoscale", "pub-shared-scale");
    m_sharedCaps  = gst_element_factory_make("capsfilter", "pub-shared-caps");
    GstElement *sharedRate = gst_element_factory_make("videorate", "pub-shared-rate");
    m_sharedRate = sharedRate;   // C2/#29 — keep a handle for the live max-rate knob
    // drop-only is ONLY meaningful in the ON path (range caps + live max-rate).
    // With the OFF-path fixed 30/1 caps, drop-only=TRUE makes videorate refuse to
    // negotiate a sub-30fps source (NOT_NEGOTIATED → no video for slow/low-light
    // webcams). Gate it so OFF stays the exact prior no-op (duplicate-up to 30).
    if (sharedRate && m_fpsAdaptActive)
        g_object_set(sharedRate, "drop-only", TRUE, nullptr);
    m_outputTee   = gst_element_factory_make("tee", "pub-output-tee");
    if (!sharedConvert || !m_sharedScale || !m_sharedCaps || !sharedRate || !m_outputTee) {
        // Not yet bin-added (that happens below), so nothing else owns these
        // floating refs; sharedConvert/sharedRate are locals cleanup() can't
        // reach at all. sharedRate == m_sharedRate (aliased right after
        // creation above) — unref once, then null both handles so neither
        // dangles.
        auto freeIf = [](GstElement *&e) { if (e) { gst_object_unref(e); e = nullptr; } };
        freeIf(sharedConvert); freeIf(m_sharedScale);
        freeIf(m_sharedCaps); freeIf(sharedRate); freeIf(m_outputTee);
        m_sharedRate = nullptr;
        emit error("Failed to create shared chain / outputTee"); cleanup(); return false;
    }
    {
        // 0.41.0-beta — sharedCaps tracks the HIGH layer resolution so
        // the source's full pixel count survives into the encoder branch
        // instead of being downscaled to 720 unconditionally.
        const int sw = m_singleStream ? m_layers[0].targetW : m_layers[2].targetW;
        const int sh = m_singleStream ? m_layers[0].targetH : m_layers[2].targetH;
        const QString sc = QStringLiteral(
            "video/x-raw,width=%1,height=%2,pixel-aspect-ratio=1/1,%3")
            .arg(sw).arg(sh).arg(QString::fromLatin1(framerateCapsFrag()));
        GstCaps *caps = gst_caps_from_string(sc.toUtf8().constData());
        g_object_set(m_sharedCaps, "caps", caps, nullptr);
        gst_caps_unref(caps);
        qDebug() << "PublishPipeline: sharedCaps =" << sc;
    }
    gst_bin_add_many(GST_BIN(m_pipeline),
                     sharedConvert, m_sharedScale, sharedRate, m_sharedCaps,
                     m_outputTee, nullptr);
    if (!gst_element_link_many(m_funnel, sharedConvert, m_sharedScale,
                                sharedRate, m_sharedCaps, m_outputTee, nullptr)) {
        emit error("Failed to link shared chain"); cleanup(); return false;
    }

    // Weak-tier solo: pin the initial send framerate to the low start (10 fps);
    // CallManager's tick ramps it up into headroom. No-op when fps-adapt inactive.
    if (m_singleStream) applySharedFramerate(m_loadFps);

    // Simulcast in BOTH stable and beta as of 0.38.0 — the SIM-group SDP
    // munge (#9) is now harness-verified end-to-end across all three
    // substream levels (180p / 360p / 720p), the rid header extension is
    // confirmed on the wire (#15 probe), and substream switching propagates
    // through HPB+Janus correctly (TALQ_TEST_SELECT_SUBSTREAM scenarios
    // PASS). The earlier TALQ_PRERELEASE gate was a pre-test-coverage
    // safety margin; the tests have done its job.
    // Test bisection (TALQ_TEST_SINGLE_STREAM=1): publish ONE stream (no
    // simulcast, no SIM ssrc-group, no per-layer keyframe routing) to isolate
    // whether the simulcast layering is what a strict receiver (official NC
    // Talk Android/web) chokes on -> "old TV" static. #android-static 2026-06-02.
    m_simulcast = !qEnvironmentVariableIsSet("TALQ_TEST_SINGLE_STREAM") && !m_singleStream;
    const size_t nBranches = m_simulcast ? m_layers.size() : 1;

    // --- Encoder branches: each tees off m_outputTee (3 for simulcast, 1 otherwise) ---
    bool firstBranchUsesH264 = false;
    for (size_t i = 0; i < nBranches; ++i) {
        auto &L = m_layers[i];
        QString tag = QString::fromUtf8(L.rid);

        L.valve      = gst_element_factory_make("valve",       ("pub-valve-"      + tag).toUtf8().constData());
        L.scale      = gst_element_factory_make("videoscale",  ("pub-scale-"      + tag).toUtf8().constData());
        L.caps       = gst_element_factory_make("capsfilter",  ("pub-caps-"       + tag).toUtf8().constData());
        L.ssrcFilter = gst_element_factory_make("capsfilter",  ("pub-ssrcfilter-" + tag).toUtf8().constData());
        // Per-layer encoder + parser. Codec selection MUST agree across layers:
        // makeWebrtcVideoEncoder is deterministic for the same `screen` flag,
        // so all three layers pick the same factory. We pin the codec from
        // layer 0's decision and assert it on subsequent layers.
        bool layerUsesH264 = false;
        bool layerIsSoftware = false;
        L.encoder = makeWebrtcVideoEncoder(/*screen=*/false, L.nominalBitrate,
                                            &layerUsesH264, &L.parser,
                                            (i == 0) ? &m_encoderDesc : nullptr,
                                            (i == 0) ? &layerIsSoftware : nullptr);
        // Layer 0 decides the codec/encoder for all layers; if it resolved to
        // the software (x264) encoder, tell the user once (higher CPU).
        if (i == 0 && layerIsSoftware) emit softwareVideoEncoderUsed();
        // Layer 0's factory, as built, for the load controller (videoEncoderFactory()): whether
        // the camera encodes on the hardware decoder's engine decides if the receive-decode
        // estimate counts as load.
        if (i == 0) {
            GstElementFactory *ef = L.encoder ? gst_element_get_factory(L.encoder) : nullptr;
            m_encoderFactory = ef ? QString::fromUtf8(GST_OBJECT_NAME(ef)) : QString();
        }
        // The branch elements are created here but only bin-added below.
        // On any early-exit before gst_bin_add_many, they're floating refs
        // the bin never adopts, so cleanup() (which only nulls pointers +
        // unrefs the pipeline) would leak them. Sink+drop them on each
        // error path before cleanup().
        auto dropFloating = [&L]() {
            for (GstElement *e : { L.valve, L.scale, L.caps, L.ssrcFilter,
                                   L.encoder, L.parser, L.payloader, L.profileCaps })
                if (e) gst_object_unref(e);
            L.valve = L.scale = L.caps = L.ssrcFilter = nullptr;
            L.encoder = L.parser = L.payloader = L.profileCaps = nullptr;
        };
        if (i == 0) {
            firstBranchUsesH264 = layerUsesH264;
            m_useH264 = layerUsesH264;
        } else if (layerUsesH264 != firstBranchUsesH264) {
            emit error("Simulcast branch codec mismatch");
            dropFloating();
            cleanup();
            return false;
        }
        L.payloader = gst_element_factory_make(
            L.encoder && m_useH264 ? "rtph264pay" : "rtpvp8pay",
            ("pub-rtppay-" + tag).toUtf8().constData());

        // H264: pin the encoder output to Constrained Baseline -- the profile the
        // official NC Talk / libwebrtc client uses (profile-level-id 42e01f). The
        // HW encoders (qsv/nv/mf) default to High/Main, which strict receivers
        // can't decode -> black video on the official client. `profile` is a caps
        // field (not a settable property), so constrain it with a capsfilter on
        // the encoder src. (#android-black-video, 2026-06-01.)
        if (m_useH264) {
            L.profileCaps = gst_element_factory_make(
                "capsfilter", ("pub-profilecaps-" + tag).toUtf8().constData());
            if (L.profileCaps) {
                GstCaps *pc = gst_caps_from_string(
                    "video/x-h264,profile=constrained-baseline");
                g_object_set(L.profileCaps, "caps", pc, nullptr);
                gst_caps_unref(pc);
            }
        }

        if (!L.valve || !L.scale || !L.caps || !L.ssrcFilter
            || !L.encoder || !L.payloader) {
            emit error(QString("Failed to create simulcast branch %1").arg(tag));
            dropFloating();
            cleanup();
            return false;
        }

        // Per-layer raw caps (after scale, before encoder)
        {
            GstCaps *sc = gst_caps_from_string(
                QString("video/x-raw,width=%1,height=%2,%3")
                    .arg(L.targetW).arg(L.targetH)
                    .arg(QString::fromLatin1(framerateCapsFrag())).toUtf8().constData());
            g_object_set(L.caps, "caps", sc, nullptr);
            gst_caps_unref(sc);
        }

        // valve open by default — BWE may close 'h' / 'm' later. On a weak
        // encode tier the HIGH layer (index 2) is shed up front via
        // m_loadCapMaxLayer; start a capped layer's valve dropped so no frames
        // ever reach its encoder (saves the iGPU the per-frame encode work).
        const bool layerAllowed = ((int)i <= effectiveLayerCeiling());
        g_object_set(L.valve, "drop", layerAllowed ? FALSE : TRUE, nullptr);
        L.active = layerAllowed;

        // H264 niceties (mirrors the single-stream path)
        if (m_useH264 && L.parser)
            g_object_set(L.parser, "config-interval", -1, nullptr);
        if (m_useH264)
            // aggregate-mode=0 (none): emit ONE NAL per RTP packet, no STAP-A
            // aggregation. zero-latency(1) still STAP-A-aggregates SPS+PPS+slice
            // into one packet, which strict libwebrtc depacketizers (official NC
            // Talk Android/web) snow on while GStreamer tolerates it. config-
            // interval=-1 keeps SPS/PPS on every IDR. #android-static 2026-06-02.
            g_object_set(L.payloader,
                         "aggregate-mode", 0 /* none -- max interop */,
                         "config-interval", -1, nullptr);

        L.ssrc = g_random_int();
        g_object_set(L.payloader, "ssrc", L.ssrc, "pt", 96, nullptr);

        // TWCC on every layer (shared id; aggregate feedback)
        if (GstRTPHeaderExtension *twcc =
                gst_rtp_header_extension_create_from_uri(kTwccUri)) {
            gst_rtp_header_extension_set_id(twcc, kTwccExtId);
            g_signal_emit_by_name(L.payloader, "add-extension", twcc);
            gst_object_unref(twcc);
        }
        // MID hdr ext (id=1) — required by RFC 8843 for BUNDLE.
        if (GstRTPHeaderExtension *midExt =
                gst_rtp_header_extension_create_from_uri(
                    "urn:ietf:params:rtp-hdrext:sdes:mid")) {
            gst_rtp_header_extension_set_id(midExt, 1);
            g_object_set(midExt, "mid", "video0", nullptr);
            g_signal_emit_by_name(L.payloader, "add-extension", midExt);
            gst_object_unref(midExt);
        }
        // RID hdr ext (id=2) — RFC 8852 simulcast identifier per RTP packet.
        // This is the on-wire mechanism the SFU uses to know which substream
        // a given packet belongs to. Only meaningful for simulcast; a single
        // stream must NOT carry a rid (it would imply a simulcast envelope
        // the SDP doesn't declare).
        if (m_simulcast) {
            if (GstRTPHeaderExtension *ridExt =
                    gst_rtp_header_extension_create_from_uri(
                        "urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id")) {
                gst_rtp_header_extension_set_id(ridExt, 2);
                g_object_set(ridExt, "rid", L.rid, nullptr);
                g_signal_emit_by_name(L.payloader, "add-extension", ridExt);
                gst_object_unref(ridExt);
            }
        }

        // SSRC pinning per layer — distinct SSRC per simulcast layer is the
        // canonical RFC 8853 model the SFU uses to split substreams.
        {
            GstCaps *sc = gst_caps_from_string("application/x-rtp");
            gst_caps_set_simple(sc, "ssrc", G_TYPE_UINT, L.ssrc, nullptr);
            g_object_set(L.ssrcFilter, "caps", sc, nullptr);
            gst_caps_unref(sc);
        }

        // Bin-add the branch elements
        gst_bin_add_many(GST_BIN(m_pipeline),
                         L.valve, L.scale, L.caps, L.encoder,
                         L.payloader, L.ssrcFilter, nullptr);
        if (L.parser) gst_bin_add(GST_BIN(m_pipeline), L.parser);
        if (L.profileCaps) gst_bin_add(GST_BIN(m_pipeline), L.profileCaps);

        // outputTee → valve → scale → caps → encoder → (profileCaps →)(parser →) payloader → ssrcFilter → rtpfunnel
        {
            GstPad *teeSrc = gst_element_request_pad_simple(m_outputTee, "src_%u");
            GstPad *valveSink = gst_element_get_static_pad(L.valve, "sink");
            if (gst_pad_link(teeSrc, valveSink) != GST_PAD_LINK_OK) {
                emit error(QString("Failed to link outputTee to branch %1").arg(tag));
                gst_object_unref(teeSrc);
                gst_object_unref(valveSink);
                cleanup();
                return false;
            }
            gst_object_unref(teeSrc);
            gst_object_unref(valveSink);
        }
        if (!gst_element_link_many(L.valve, L.scale, L.caps, L.encoder, nullptr)) {
            emit error(QString("Failed to link branch %1 pre-encoder").arg(tag));
            cleanup();
            return false;
        }
        if (L.parser) {
            // encoder -> [profileCaps=constrained-baseline] -> parser -> payloader
            const bool linked = L.profileCaps
                ? gst_element_link_many(L.encoder, L.profileCaps, L.parser,
                                        L.payloader, L.ssrcFilter, nullptr)
                : gst_element_link_many(L.encoder, L.parser,
                                        L.payloader, L.ssrcFilter, nullptr);
            if (!linked) {
                emit error(QString("Failed to link branch %1 post-encoder (H264)").arg(tag));
                cleanup();
                return false;
            }
        } else {
            if (!gst_element_link_many(L.encoder, L.payloader, L.ssrcFilter, nullptr)) {
                emit error(QString("Failed to link branch %1 post-encoder (VP8)").arg(tag));
                cleanup();
                return false;
            }
        }

        qInfo().nospace() << "PublishPipeline: simulcast branch '" << tag
                          << "' built (" << L.targetW << "x" << L.targetH
                          << " @ " << (L.nominalBitrate/1000) << " kbps, SSRC "
                          << L.ssrc << ")";

        // 0.51.x encode-load probe: time each frame's encode (sink→src) into the
        // shared cell. Each probe carries its own heap ctx (freed by the pad's
        // destroy-notify) holding a shared_ptr to the cell — never `this`.
        if (L.encoder) {
            if (GstPad *esink = gst_element_get_static_pad(L.encoder, "sink")) {
                gst_pad_add_probe(esink, GST_PAD_PROBE_TYPE_BUFFER, onEncodeProbe,
                                  new EncProbeCtx{ m_encodeLoad, (int)i, false },
                                  [](gpointer p){ delete static_cast<EncProbeCtx *>(p); });
                gst_object_unref(esink);
            }
            if (GstPad *esrc = gst_element_get_static_pad(L.encoder, "src")) {
                gst_pad_add_probe(esrc, GST_PAD_PROBE_TYPE_BUFFER, onEncodeProbe,
                                  new EncProbeCtx{ m_encodeLoad, (int)i, true },
                                  [](gpointer p){ delete static_cast<EncProbeCtx *>(p); });
                gst_object_unref(esrc);
            }
        }
    }

    // --- ONE rtpfunnel muxes the 3 ssrcFilters → ONE webrtcbin sink_%u pad ---
    // This is the canonical C-webrtcbin simulcast topology per upstream test
    // tests/check/elements/webrtcbin.c::test_simulcast (1.28). Three separate
    // webrtcbin sink_%u pads would emit 3 m=video lines — wrong; we need ONE
    // m-line with multi-rid + a=simulcast.
    GstElement *rtpFunnel = gst_element_factory_make("rtpfunnel", "pub-rtpfunnel");
    if (!rtpFunnel) {
        emit error("Failed to create rtpfunnel — simulcast unavailable");
        cleanup();
        return false;
    }
    gst_bin_add(GST_BIN(m_pipeline), rtpFunnel);

    // #15 diagnostic — print the rid RTP header extension (id=2) on the
    // first 30 packets leaving rtpfunnel.src. Janus's runtime
    // rid->substream map is populated from this extension; if it's
    // missing on the wire no SDP munge or upstream patch can rescue
    // substream switching. Auto-silences after 30 packets so it's safe
    // to leave in builds. Simulcast only.
    if (m_simulcast) {
        if (GstPad *funnelSrc = gst_element_get_static_pad(rtpFunnel, "src")) {
            gst_pad_add_probe(funnelSrc, GST_PAD_PROBE_TYPE_BUFFER,
                [](GstPad *, GstPadProbeInfo *info, gpointer) -> GstPadProbeReturn {
                    static std::atomic<int> logged{0};
                    if (logged.load(std::memory_order_relaxed) >= 30)
                        return GST_PAD_PROBE_OK;
                    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
                    if (!buf) return GST_PAD_PROBE_OK;
                    GstRTPBuffer rtp = GST_RTP_BUFFER_INIT;
                    if (!gst_rtp_buffer_map(buf, GST_MAP_READ, &rtp))
                        return GST_PAD_PROBE_OK;
                    if (logged.fetch_add(1, std::memory_order_relaxed) < 30) {
                        guint32 ssrc = gst_rtp_buffer_get_ssrc(&rtp);
                        gpointer ridData = nullptr;
                        guint ridSize = 0;
                        gboolean hasRid = gst_rtp_buffer_get_extension_onebyte_header(
                            &rtp, 2, 0, &ridData, &ridSize);
                        gpointer midData = nullptr;
                        guint midSize = 0;
                        gboolean hasMid = gst_rtp_buffer_get_extension_onebyte_header(
                            &rtp, 1, 0, &midData, &midSize);
                        QByteArray ridVal;
                        if (hasRid && ridData && ridSize > 0)
                            ridVal = QByteArray(static_cast<char*>(ridData), ridSize);
                        QByteArray midVal;
                        if (hasMid && midData && midSize > 0)
                            midVal = QByteArray(static_cast<char*>(midData), midSize);
                        qInfo().nospace()
                            << "PublishPipeline #15: rtpfunnel.src ssrc=0x"
                            << QString::number(ssrc, 16)
                            << " ext1(mid)=" << (hasMid ? midVal : QByteArray("MISSING"))
                            << " ext2(rid)=" << (hasRid ? ridVal : QByteArray("MISSING"));
                    }
                    gst_rtp_buffer_unmap(&rtp);
                    return GST_PAD_PROBE_OK;
                }, nullptr, nullptr);
            gst_object_unref(funnelSrc);
        }
    }

    for (size_t i = 0; i < nBranches; ++i) {
        auto &L = m_layers[i];
        GstPad *src = gst_element_get_static_pad(L.ssrcFilter, "src");
        GstPad *funnelSink = gst_element_request_pad_simple(rtpFunnel, "sink_%u");
        if (gst_pad_link(src, funnelSink) != GST_PAD_LINK_OK) {
            emit error(QString("Failed to link branch %1 to rtpfunnel")
                       .arg(QString::fromUtf8(L.rid)));
            gst_object_unref(src);
            gst_object_unref(funnelSink);
            cleanup();
            return false;
        }
        gst_object_unref(src);
        gst_object_unref(funnelSink);
    }

    // Capsfilter between rtpfunnel and webrtcbin's sink_%u pad. THIS is the
    // caps webrtcbin reads when constructing the transceiver and the SDP
    // m=video block — per upstream test
    // tests/check/elements/webrtcbin.c::test_simulcast. Without this filter
    // webrtcbin sees the 3 distinct upstream branches (each ssrcFilter has
    // its own SSRC + rid in fmtp) and creates 3 transceivers / 3 m=video
    // lines. WITH this filter providing a unified caps that includes all
    // rid-X + a-simulcast fields, webrtcbin emits ONE m=video with
    // a=simulcast + 3 a=rid lines.
    GstElement *simulcastCaps = gst_element_factory_make("capsfilter", "pub-simulcastcaps");
    if (!simulcastCaps) {
        emit error("Failed to create simulcast capsfilter");
        cleanup();
        return false;
    }
    {
        GstCaps *vc = gst_caps_from_string(
            m_useH264
              ? "application/x-rtp,media=video,encoding-name=H264,clock-rate=90000,payload=96"
              : "application/x-rtp,media=video,encoding-name=VP8,clock-rate=90000,payload=96");
        if (m_useH264) {
            // WebRTC H264 interop (#android-black-video, 2026-06-01): advertise
            // packetization-mode=1 + profile-level-id=42e01f (Constrained Baseline
            // 3.1) so STRICT libwebrtc receivers (official NC Talk Android/web)
            // can depacketize AND decode our stream. Without the fmtp, webrtcbin
            // emits NO a=fmtp:96; the official client assumes mode 0 + (per RFC
            // 6184) baseline, but our HW encoder emitted FU-A mode-1 High/Main
            // -> can't depacketize/decode -> black VIDEO TILE. The encoder is now
            // pinned to constrained-baseline (above) so the stream MATCHES this
            // advertised profile. GStreamer receivers are lenient (auto-detect),
            // which is why TalQ<->TalQ always worked and this stayed invisible
            // until the first TalQ<->Android test.
            // Browser/libwebrtc H264 standard fmtp (researched 2026-06-02):
            // profile-level-id=42e01f (Constrained Baseline, the ONLY profile
            // browsers publicly claim) + packetization-mode=1 +
            // level-asymmetry-allowed=1 (lets the receiver accept a higher
            // transmit level than 3.1, covering our level-4.0 SPS). The encoder
            // must produce a CONFORMANT constrained-baseline bitstream to match.
            gst_caps_set_simple(vc,
                "packetization-mode",      G_TYPE_STRING, "1",
                "profile-level-id",        G_TYPE_STRING, "42e01f",
                "level-asymmetry-allowed", G_TYPE_STRING, "1",
                nullptr);
        }
        gst_caps_set_simple(vc,
            "a-mid",        G_TYPE_STRING, "video0",
            "extmap-1",     G_TYPE_STRING, "urn:ietf:params:rtp-hdrext:sdes:mid",
            nullptr);
        char extField[16];
        g_snprintf(extField, sizeof(extField), "extmap-%d", kTwccExtId);
        gst_caps_set_simple(vc, extField, G_TYPE_STRING, kTwccUri, nullptr);
        // Multi-rid + a=simulcast directive ONLY for simulcast builds. A
        // single-stream build emits a plain m=video (no a=rid/a=simulcast),
        // so it must not declare the rid extmap or the rid-* fields.
        if (m_simulcast) {
            gst_caps_set_simple(vc,
                "extmap-2",     G_TYPE_STRING, "urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id",
                "rid-l",        G_TYPE_STRING, "send",
                "rid-m",        G_TYPE_STRING, "send",
                "rid-h",        G_TYPE_STRING, "send",
                "a-simulcast",  G_TYPE_STRING, "send l;m;h",
                nullptr);
        }
        g_object_set(simulcastCaps, "caps", vc, nullptr);
        gst_caps_unref(vc);
    }
    gst_bin_add(GST_BIN(m_pipeline), simulcastCaps);

    // --- The single webrtcbin video sink pad ---
    GstPad *videoSinkPad = gst_element_request_pad_simple(m_webrtcbin, "sink_%u");
    if (!videoSinkPad) {
        emit error("Failed to request webrtcbin video sink pad");
        cleanup();
        return false;
    }
    // Stash the pad in layer 0's sinkPad slot for cleanup ownership tracking.
    m_layers[0].sinkPad = videoSinkPad;

    // rtpfunnel → simulcastCaps → webrtcbin sink_%u
    if (!gst_element_link(rtpFunnel, simulcastCaps)) {
        emit error("Failed to link rtpfunnel to simulcast capsfilter");
        cleanup();
        return false;
    }
    {
        GstPad *capsSrc = gst_element_get_static_pad(simulcastCaps, "src");
        if (gst_pad_link(capsSrc, videoSinkPad) != GST_PAD_LINK_OK) {
            emit error("Failed to link simulcast capsfilter to webrtcbin sink");
            gst_object_unref(capsSrc);
            cleanup();
            return false;
        }
        gst_object_unref(capsSrc);
    }

    // Set transceiver direction (codec-preferences inherited from caps).
    {
        GstWebRTCRTPTransceiver *vt = nullptr;
        g_object_get(videoSinkPad, "transceiver", &vt, nullptr);
        if (vt) {
            g_object_set(vt, "direction",
                         GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY, nullptr);
            gst_object_unref(vt);
        }
    }

    qDebug().nospace() << "PublishPipeline: " << (uint)nBranches
                       << (m_simulcast ? " simulcast branches" : " branch (single 720p)")
                       << " built, codec=" << (m_useH264 ? "H264" : "VP8");
    addVidqProbe(m_sharedRate, "sink", RateIn);
    addVidqProbe(m_sharedRate, "src", RateOut);
    addVidqProbe(m_outputTee, "sink", TeeSink);
    for (size_t i = 0; i < nBranches; ++i) {
        addVidqProbe(m_layers[i].encoder, "src", EncoderL + int(i));
        // The SSRC filter follows the payloader: these are RTP bytes, unlike encoder bytes.
        addVidqProbe(m_layers[i].ssrcFilter, "src", WireL + int(i));
    }
    addVidqProbe(rtpFunnel, "src", FunnelOut);

    // "status" data channel -- what Talk web needs from every camera publisher. Talk web
    // calls getDataChannel('status') on each video receiver peer; when the Janus subscriber
    // offer carries no m=application (because the publisher never offered one), the browser
    // fires negotiationneeded after every answer and re-requests the offer for ever (a
    // "Started listener" / "Updating existing session" line about every 600 ms on the HPB).
    // Janus itself does NOT need the channel: audio and video published and decoded without
    // it in every release up to 1.0.6 (the old "Unknown SSRC" note here was wrong).
    //
    // webrtcbin REFUSES create-data-channel while it is in NULL: it returns NULL and logs
    // nothing, which is why this block silently created no channel since 0.29. So bring
    // webrtcbin alone to READY first; the pipeline's own change to PLAYING below takes it on
    // from there, and set_state(NULL) on the pipeline (cleanup) takes it back down whether or
    // not PLAYING was ever reached (a bin always passes its state on to a child bin).
    //
    // No offer starts early because of this: webrtcbin holds on-negotiation-needed back
    // until every sink pad has caps or codec-preferences, and the video pad has neither
    // until data flows. Giving the VIDEO transceiver codec-preferences would change that:
    // the signal would then fire here, before the handlers below are connected, and be lost.
    {
        if (gst_element_set_state(m_webrtcbin, GST_STATE_READY) == GST_STATE_CHANGE_FAILURE)
            qWarning() << "PublishPipeline: webrtcbin did not reach READY before the data channel";
        GstWebRTCDataChannel *dc = nullptr;
        g_signal_emit_by_name(m_webrtcbin, "create-data-channel", "status", nullptr, &dc);
        if (dc) {
            m_statusDataChannel = dc;  // takes ownership of the ref
            qDebug() << "PublishPipeline: created data channel 'status'";
        } else {
            qWarning() << "PublishPipeline: NO 'status' data channel -- Talk web subscribers "
                          "will renegotiate in a loop";
        }
    }

    // Signals — no pad-added (send-only)
    g_signal_connect(m_webrtcbin, "on-negotiation-needed",
                     G_CALLBACK(onNegotiationNeeded), this);
    g_signal_connect(m_webrtcbin, "on-ice-candidate",
                     G_CALLBACK(onIceCandidate), this);
    g_signal_connect(m_webrtcbin, "notify::ice-connection-state",
                     G_CALLBACK(onIceStateChanged), this);
    g_signal_connect(m_webrtcbin, "notify::ice-gathering-state",
                     G_CALLBACK(onIceGatheringStateChanged), this);
    // Send-side congestion control: webrtcbin asks for an aux sender once
    // the transport is up; we return rtpgccbwe and ride its estimate onto
    // the encoder. Now that the offer carries the TWCC extmap (above),
    // Janus sends transport-wide RTCP feedback so the estimate is real.
    g_signal_connect(m_webrtcbin, "request-aux-sender",
                     G_CALLBACK(onRequestAuxSender), this);

    // No bus watch — pollBus() handles all bus messages via manual polling

    GstStateChangeReturn ret = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        // Get the actual GStreamer error from the bus
        GstBus *bus = gst_element_get_bus(m_pipeline);
        GstMessage *errMsg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
        QString detail = tr("Failed to start publish pipeline");
        bool audioCulprit = false;
        bool farSinkCulprit = false;   // 0.51.x AEC: the shared playout wasapi2sink
        if (errMsg) {
            GError *err = nullptr;
            gchar *dbg = nullptr;
            gst_message_parse_error(errMsg, &err, &dbg);
            detail = QString("%1 (%2)").arg(err->message, dbg ? dbg : "no details");
            // Was the AUDIO SOURCE the reason PLAYING failed? (mic busy,
            // OS-blocked, unplugged, or a device id wasapi2 can't resolve).
            // If so this is NOT fatal — fall the mic back a tier and rebuild,
            // so a bad microphone never drops the whole call.
            GstObject *src = GST_MESSAGE_SRC(errMsg);
            if (src) {
                if (audiosrc && src == GST_OBJECT(audiosrc)) {
                    audioCulprit = true;
                } else if (gchar *sn = gst_object_get_name(src)) {
                    if (g_strcmp0(sn, "pub-far-sink") == 0 ||
                        g_strcmp0(sn, "pub-aec-ref")  == 0)  farSinkCulprit = true; // AEC reference tail / loopback src
                    else audioCulprit = (g_strcmp0(sn, "pub-audiosrc") == 0);
                    g_free(sn);
                }
            }
            qWarning() << "PublishPipeline: GStreamer error:" << detail
                       << (audioCulprit ? "[audio source]" : "");
            g_clear_error(&err);
            g_free(dbg);
            gst_message_unref(errMsg);
        }
        gst_object_unref(bus);
        cleanup();
        if (farSinkCulprit) {
            // 0.51.x AEC: the shared playout sink (real wasapi2sink) failed to open
            // — must NOT drop the call (mirrors the old SharedFarEndBus "AEC never
            // drops the call" guarantee). Disable AEC and rebuild; buildFarEndTail()
            // is gated on m_aecEnabled, so the retry has no far sink/probe and the
            // publisher comes up cleanly AEC-off.
            m_aecEnabled = false;
            qWarning() << "PublishPipeline: AEC playout sink failed to open — "
                          "rebuilding without echo cancellation (call stays up)";
            continue;
        }
        if (audioCulprit && m_noMicFallback) {
            // A ring pre-build (setNoMicFallback): the system default behind the
            // selected mic was never judged and may be a Bluetooth headset, and the
            // silent source is of no use to the call. Fail; Answer builds with both.
            qWarning() << "PublishPipeline: the microphone did not open and this build takes no"
                          " microphone fallback (ring pre-build) -- failing the build";
        } else if (audioCulprit && audioTier < 2) {
            const int prev = audioTier;
            // Skip the redundant default-device retry when no device was
            // selected (tier 0 was already the default): jump straight to
            // the silent fallback.
            audioTier = (audioTier == 0 && audioDeviceId.isEmpty()) ? 2
                                                                    : audioTier + 1;
            qWarning().nospace()
                << "PublishPipeline: microphone open failed at tier " << prev
                << " — rebuilding at tier " << audioTier << " (call stays up)";
            continue;   // rebuild the publisher with the next audio tier
        }
        emit error(detail);
        return false;
    }

    // The microphone could not be opened on ANY real device; we connected with
    // a SILENT source so the call survives. Tell CallManager so it can show the
    // "microphone unavailable" banner (non-fatal — mirrors cameraError). A
    // successful tier-1 fall-back to the default device is NOT surfaced: the
    // mic works, it's just a different device than the one selected.
    if (audioTier >= 2) {
        qWarning() << "PublishPipeline: connected with SILENT audio — "
                      "microphone unavailable, call continues";
        emit audioError(tr("Microphone unavailable"));
    } else if (audioTier == 1) {
        qInfo() << "PublishPipeline: connected on the system-default microphone "
                   "(the selected capture device could not be opened)";
    }

    m_running = true;
    // Defence in depth: cleanup() of a prior instance sets this true,
    // and instances are normally re-created per call rather than reused
    // — but if an instance is ever reused, the shutdown guard would
    // silently no-op GCC / timers without this reset.
    m_shuttingDown.store(false);

    // The pipeline is PLAYING and the loopback tail (if any) is up: start watching that
    // the reference keeps delivering. Inert when our canceller is off or the OS does it.
    armFarRefWatchdog();
    armAlignController();

    // [AUDDEV] (diagnosis only): what this publisher's audio elements were given and what
    // Windows calls the default endpoints now, and again whenever a default changes.
    logAudioDevicesAsync(QStringLiteral("publisher built"));
    if (!m_audDevWatch) {
        m_audDevWatch = std::make_unique<talq::DefaultAudioDeviceWatch>();
        if (!m_audDevWatch->start(this, [this](const QString &what) {
                if (!m_audDevChanges.contains(what)) m_audDevChanges << what;
                m_audDevDebounce.start();
            }))
            m_audDevWatch.reset();
    }

    // Dummy feeds through dummyValve → funnel → shared encoder for the
    // first 5 s only (m_dummyHaltTimer below). After that the dummy valve
    // closes and RTP halts on the video m-line until enableCamera() flips
    // the camera valve open — mirrors upstream Talk's
    // BlackVideoEnforcer(5 s) → track.enabled=false pattern.
    m_dummyHaltTimer.start();
    qDebug() << "PublishPipeline: started (send-only), dummy feeding encoder "
                "for 5 s grace then RTP halts until camera enable";

    // Don't enable camera during start() — it blocks the UI thread.
    // CallManager will call enableCamera() after the call connects.
    // For "start with video" calls, CallManager enables camera via toggleCamera.
    Q_UNUSED(withVideo)

    return true;
    }   // for (;;) audio-tier retry — only the audio-open failure path loops
}

void PublishPipeline::stop()
{
    if (!m_running) return;
    // Flag the shutdown BEFORE disableCamera so its dummy-halt-timer
    // restart short-circuits (otherwise the timer is re-armed seconds
    // before cleanup() stops it again, and on a stale Qt thread the
    // GStreamer streaming thread can trip "QObject::startTimer: Timers
    // can only be used with threads started with QThread").
    m_shuttingDown.store(true);
    disableCamera();
    cleanup();
    m_running = false;
    qDebug() << "PublishPipeline: stopped";
}

void PublishPipeline::cleanup()
{
    qDebug() << "PublishPipeline::cleanup() — begin, pipeline=" << (void*)m_pipeline << "webrtcbin=" << (void*)m_webrtcbin;
    // Block any aux-sender/GCC callback that races this teardown (they run
    // on a GStreamer streaming thread; cleanup() runs on the Qt thread).
    m_shuttingDown.store(true);
    m_vidqTimer.stop();
    m_camFramesNoticePending.store(false, std::memory_order_relaxed);
    CameraExposurePriority::release(this, "call media stopped");   // no-op unless ours
    // 0.79.0: retire the reference watchdog and any re-open still running on a pool
    // thread BEFORE the pipeline goes to NULL on its worker below, so a late re-open
    // can neither touch us nor bring a dead source back to PLAYING in a bin that is
    // being disposed (it checks this cell between its two state changes).
    m_farRefWatchdog.stop();
    m_farRefPolicy.disarm();
    if (m_farRefCell->inFlight.load())
        qWarning() << "PublishPipeline: tearing down while an AEC reference re-open is still running on GStreamer's "
                      "pool thread (wasapi2 activation not returning?) -- if the pipeline then fails to release, "
                      "this is why";
    m_farRefCell->alive.store(false);
    // [AUDDEV]: no default-device report for a publisher that is going away.
    if (m_audDevWatch) {
        m_audDevWatch->stop();
        m_audDevWatch.reset();
    }
    m_audDevDebounce.stop();
    m_audDevChanges.clear();
    // 1.0.7: retire an in-place microphone switch the same way. A set still queued on the pool
    // thread stands down, a report from one already running is ignored (the cell is no longer
    // ours), and the watch can neither fire on a pipeline that is going away nor raise
    // micSwitchFailed for it.
    m_micSwitchCell->alive.store(false);
    m_micSwitchCell = std::make_shared<MicSwitchCell>();
    endMicSwitchWatch();
    m_micSwitchedInPlace = false;
    if (m_align) m_align->micSwitchInFlight.store(false, std::memory_order_release);
    // AEC align: its worker never touches an element, but it must be gone before the pipeline
    // is handed to the NULL worker below (the join waits for one estimate at most, a few ms).
    stopAlignController();
    // Stop the dummy-halt timer so it can't fire on a torn-down pipeline.
    m_dummyHaltTimer.stop();
    // Disconnect GStreamer signals to prevent callbacks with stale userData
    if (m_webrtcbin) {
        qDebug() << "PublishPipeline::cleanup() — disconnecting signals";
        g_signal_handlers_disconnect_by_data(m_webrtcbin, this);
    }
    if (m_gccbwe)  // notify::estimated-bitrate is on the gcc element, not webrtcbin
        g_signal_handlers_disconnect_by_data(m_gccbwe, this);
    if (m_previewAppsink)
        g_signal_handlers_disconnect_by_data(m_previewAppsink, this);
    if (m_bgAppsink)
        g_signal_handlers_disconnect_by_data(m_bgAppsink, this);

    if (m_statusDataChannel) {
        g_object_unref(m_statusDataChannel);
        m_statusDataChannel = nullptr;
    }

    // 0.63.x — release the VIDEO request pad while the pipeline is still
    // alive and owned by THIS thread. It must happen before the detached
    // NULL+unref worker below is dispatched: that worker's final unref can
    // free the bin and its children, and releasing a pad into a freed bin is
    // a use-after-free, not merely a leak. ScreenSharePipeline.cpp:843-853 is
    // the reference ordering.
    //
    // The pad is a request pad (transfer full) stashed in m_layers[0].sinkPad;
    // cleanup() previously only nulled the handle, leaking it once per call and
    // again per audio-tier retry. A GstWebRTCBinPad holds its transceiver, so
    // the leak pinned a transceiver -> codec bin -> HW encoder session — the
    // failure mode the 0.52.8 RCA documents. The audio pad at :531 always
    // dropped its own ref right after linking; this one was the outlier that
    // never dropped it at all, so it never finalized even once the whole
    // pipeline was disposed.
    //
    // Unlinked from its upstream peer (simulcastCaps' src pad, held only
    // locally in start() — there is no member to reach it by name, so we
    // fetch it via gst_pad_get_peer, same as ScreenSharePipeline:844) before
    // release, mirroring ScreenSharePipeline:844-848 and PeerPipeline:908-919.
    // gst_pad_unlink() does NOT block on in-flight data — it takes the pads'
    // OBJECT locks, not their stream locks. Safety here is REFCOUNTING, not
    // blocking: a push already inside the peer's chain function holds its
    // own strong ref on the sink pad, acquired before the chain call was
    // dispatched, so our release+unref from the Qt thread cannot free a pad
    // out from under a running chain function; the unlink only guarantees no
    // NEW push can reach it. The worker's later set_state(NULL) below is what
    // performs the fully synchronized shutdown. The pipeline is still
    // PLAYING here, and every simulcast encoder branch feeds this single pad
    // through rtpfunnel, so a buffer can genuinely be in flight when we
    // unlink — the same hazard ScreenSharePipeline's comment at :836-838
    // describes ("so no buffer is mid-push when the pad goes away"), not one
    // narrower to screen capture.
    for (auto &L : m_layers) {
        if (!L.sinkPad) continue;
        GstPad *peer = gst_pad_get_peer(L.sinkPad);
        if (peer) {
            gst_pad_unlink(peer, L.sinkPad);
            gst_object_unref(peer);
        }
        if (m_webrtcbin)
            gst_element_release_request_pad(m_webrtcbin, L.sinkPad);
        gst_object_unref(L.sinkPad);
        L.sinkPad = nullptr;
    }

    if (m_pipeline) {
        // 0.40.9 — detach + NULL the pipeline on a worker thread. The
        // synchronous set_state(NULL) waits on every pad's stream lock,
        // and when BG-blur is on the bg-bridge appsink can hold one of
        // those locks for the duration of an in-flight engine round-trip
        // (GL + ORT). Qt main blocking on that = UI non-responding +
        // black PiP. The pointer is nulled BEFORE the thread starts so
        // re-entrant callers see no pipeline; the thread owns the local
        // ref and unrefs after the state transition.
        GstElement *pipe = m_pipeline;
        m_pipeline = nullptr;
        // The capture sources are stopped FIRST, each on its own: a bin changes its children from the sinks up, so
        // when anything downstream never finishes its NULL change, the sources are never reached and the camera
        // light, the camera itself and the microphone stay on for good (2026-12-21: a hang-up whose NULL change
        // never completed; the call's media and data channel were still alive 13 minutes later, and the camera
        // was "not available" to anything else). Locked so the pipeline's own change does not touch them again.
        std::vector<GstElement *> sources;
        if (m_cameraSrc) sources.push_back(GST_ELEMENT(gst_object_ref(m_cameraSrc)));
        for (const char *name : {"pub-audiosrc", "pub-aec-ref"})
            if (GstElement *e = gst_bin_get_by_name(GST_BIN(pipe), name)) sources.push_back(e);
        qDebug() << "PublishPipeline::cleanup() — scheduling pipeline NULL+unref on worker (sources first:"
                 << sources.size() << ")";
        std::thread([pipe, sources]() {
            QElapsedTimer t;
            t.start();
            for (GstElement *src : sources) {
                gst_element_set_locked_state(src, TRUE);
                // Flush first. In a call nobody answered webrtcbin holds its input back until there is an answer, and
                // there is no queue on the way: the microphone's thread waits inside its push, and the NULL change
                // waits for that thread, for good. Every such ring left a whole publisher behind (threads, encoder
                // sessions, 100-450 MB). The flush makes the waiting push return.
                gst_element_send_event(src, gst_event_new_flush_start());
                gst_element_set_state(src, GST_STATE_NULL);
                gst_object_unref(src);
            }
            qInfo() << "PublishPipeline: capture sources stopped in" << t.elapsed() << "ms";
            gst_element_set_state(pipe, GST_STATE_NULL);
            qInfo() << "PublishPipeline: pipeline stopped (NULL) in" << t.elapsed() << "ms";
            gst_object_unref(pipe);
        }).detach();
    }
    // Pipeline owns all elements — just null out the pointers
    m_webrtcbin = nullptr;
    m_funnel = nullptr;
    m_sharedScale = nullptr;
    m_sharedRate = nullptr;   // C2/#29
    m_sharedCaps = nullptr;
    m_gccbwe = nullptr;
    m_outputTee = nullptr;
    // 0.51.x AEC playout tail (owned by m_pipeline — just null the handles).
    // Under the far-end lock so a concurrent add/removeFarEndPeer can't observe
    // a half-cleared map or a dangling mixer handle.
    {
        QMutexLocker farLk(&m_farPeerMutex);
        m_farMixer = m_farProbe = m_farSink = m_farSrc = nullptr;
        m_farPeerAppsrcs.clear();
    }
    for (auto &L : m_layers) {
        L.valve = L.scale = L.caps = L.encoder = L.parser
              = L.profileCaps = L.payloader = L.ssrcFilter = nullptr;
        // L.sinkPad was already released + nulled above, before the detached
        // NULL+unref worker was dispatched (see the block preceding
        // `if (m_pipeline)`).
        L.ssrc = 0;
        L.lastAppliedBitrate = 0;
        L.active = true;
    }
    m_cameraEnabled = false;
    m_dummySrc = nullptr;
    m_dummyCaps = nullptr;
    m_dummyConv = nullptr;
    m_dummyValve = nullptr;
    m_cameraSrc = nullptr;
    m_camSrcCaps = nullptr;
    m_camDecode = nullptr;
    m_videoConvert = nullptr;
    m_videoCapsFilter = nullptr;
    m_bgAppsink = nullptr;     // #20 Phase 3.3b — must null with the rest
    m_bgAppsrc  = nullptr;     // or a second start() dereferences garbage

    // 0.60.5 — one unconditional timing line per call teardown, NOT gated on
    // TALQ_DEBUG_BG. A user reporting "the app froze during a call with blur
    // on" should not have to reproduce it a second time with an env var set
    // for us to learn what the camera thread was actually doing.
    talq::bg::Stats::logSummary("at call teardown");
    // 2026-07-14 — the engine OUTLIVES this pipeline (CallManager keeps one
    // across calls), so the mailbox must not: without this reset the output
    // slot still held THIS call's final composite when the next call's first
    // frame arrived, and it was emitted to the new call's peers ("age 1" by
    // the old submission-counted staleness). See BackgroundEngine.h.
    if (m_backgroundEngine) m_backgroundEngine->resetMailbox();
    if (m_backgroundEngine) {
        qInfo().nospace()
            << "BG bridge: processed " << m_bgBridgeFramesProcessed.load(std::memory_order_relaxed)
            << ", pass-through " << m_bgBridgeFramesPassThrough.load(std::memory_order_relaxed)
            << ", bridge-dropped " << m_bgBridgeFramesDropped.load(std::memory_order_relaxed)
            << " (raw-frame leaks refused), engine composites "
            << m_backgroundEngine->framesComposited()
            << ", engine drop-oldest " << m_backgroundEngine->framesDropped();
    }
    m_tee = nullptr;
    m_encQueue = nullptr;
    m_cameraValve = nullptr;
    m_previewQueue = nullptr;
    m_previewConvert = nullptr;
    m_previewAppsink = nullptr;
    m_remoteDescSet = false;
    m_lvlDbg = 0;
    m_pendingCandidates.clear();
}

void PublishPipeline::setRemoteAnswer(const QString &sdp)
{
    if (!m_webrtcbin) return;

    QByteArray sdpUtf8 = sdp.toUtf8();
    GstSDPMessage *sdpMsg;
    gst_sdp_message_new(&sdpMsg);
    // 1.0 audit — reject a malformed answer instead of handing a partially-parsed
    // SDP to webrtcbin (mirrors SubscribePipeline::setRemoteOffer). Free the
    // message on failure so it isn't leaked either.
    if (gst_sdp_message_parse_buffer((const guint8 *)sdpUtf8.constData(),
                                     sdpUtf8.size(), sdpMsg) != GST_SDP_OK) {
        qWarning() << "PublishPipeline: failed to parse remote answer SDP — ignoring";
        gst_sdp_message_free(sdpMsg);
        return;
    }

    GstWebRTCSessionDescription *desc = gst_webrtc_session_description_new(
        GST_WEBRTC_SDP_TYPE_ANSWER, sdpMsg);

    g_signal_emit_by_name(m_webrtcbin, "set-remote-description", desc, nullptr);
    gst_webrtc_session_description_free(desc);

    m_remoteDescSet = true;
    qDebug() << "PublishPipeline: set remote answer, flushing" << m_pendingCandidates.size() << "queued candidates";
    for (const auto &c : m_pendingCandidates)
        g_signal_emit_by_name(m_webrtcbin, "add-ice-candidate", c.first, c.second.toUtf8().constData());
    m_pendingCandidates.clear();
}

void PublishPipeline::addIceCandidate(const QString &candidate, int sdpMLineIndex, const QString &sdpMid)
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

void PublishPipeline::setMuted(bool muted)
{
    m_muted = muted;   // remembered so a mid-call pipeline rebuild preserves it
    if (!m_pipeline) return;
    // Mute at the dedicated pub-volume stage (see the audio chain build): a
    // `volume` element always honours "mute", unlike the raw source whose
    // wasapisrc/autoaudiosrc fallbacks silently ignore it and kept the mic
    // live. Muting here outputs digital silence into the encoder, so peers
    // receive no audible audio at all — the mic is cut locally, at the source.
    GstElement *vol = gst_bin_get_by_name(GST_BIN(m_pipeline), "pub-volume");
    if (vol) {
        g_object_set(vol, "mute", muted ? TRUE : FALSE, nullptr);
        gst_object_unref(vol);
    }
    // Belt-and-suspenders: also mute the source itself when it supports it
    // (wasapi2src does) so capture stops at the device too, not just the
    // graph. Harmless no-op on sources without the property.
    //
    // 1.0.7: set on GStreamer's pool thread, never here. wasapi2src's set_property holds the
    // element's lock for the whole call, and an in-place microphone switch's "device" set holds
    // it while it waits (INFINITE) for wasapi2's I/O thread -- the case kMicSwitchSetTimeoutMs
    // exists for, and the lock stays held through that failure's rebuild deferral too. A "mute"
    // set here in that window (a user whose mic just seemed to break presses mute) would freeze
    // the UI for good; before the in-place switch it never blocked (wasapi2 only queues a mute).
    // pub-volume above already carries the mute synchronously, so the source only follows it.
    // Never SKIPPED instead: wasapi2 re-applies its own mute flag to the new device's context on
    // the swap, so a skipped unmute would leave the new microphone capturing silence. One task is
    // queued at a time, under the cell's applyMx like the device set, and it applies the state
    // wanted when it RUNS, so the newest press wins in whatever order the pool runs tasks.
    if (GstElement *src = gst_bin_get_by_name(GST_BIN(m_pipeline), "pub-audiosrc")) {
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(src), "mute")) {
            MicSwitchCell &cell = *m_micSwitchCell;
            cell.wantedMute.store(muted);
            if (!cell.muteQueued.exchange(true)) {
                gst_element_call_async(src,
                    [](GstElement *el, gpointer user) {
                        MicSwitchCell &c = **static_cast<std::shared_ptr<MicSwitchCell> *>(user);
                        std::lock_guard<std::mutex> one(c.applyMx);
                        c.muteQueued.store(false);    // a press from here on queues a task of its own
                        if (!c.alive.load()) return;  // torn down before we ran
                        g_object_set(el, "mute", c.wantedMute.load() ? TRUE : FALSE, nullptr);
                    },
                    new std::shared_ptr<MicSwitchCell>(m_micSwitchCell),
                    [](gpointer user) { delete static_cast<std::shared_ptr<MicSwitchCell> *>(user); });
            }
        }
        gst_object_unref(src);
    }
}

// ---- 1.0.7: in-place microphone switch -------------------------------------------------------------
//
// What GStreamer 1.28.9 does with it (gstwasapi2src.cpp / gstwasapi2rbuf.cpp, read, not assumed): a
// "device" set on a PLAYING wasapi2src sends SetDevice to the ring buffer's I/O thread and waits
// (INFINITE) only for that command to be taken -- hence the pool thread, never the Qt thread. The I/O
// thread has the process-wide device-manager thread build the new context in the background, with
// the mix format the source already negotiated (shared mode converts for a device whose own format
// differs), while the OLD context keeps capturing. Once it is built, UpdateDevice swaps it in,
// re-applies mute and volume, and restarts streaming. The caps never change, so nothing downstream
// renegotiates, and the encoder, the SSRCs and the offer are untouched. When the new context cannot
// be built or started the source posts GST_ELEMENT_ERROR (RESOURCE, OPEN_READ_WRITE, "Failed to open
// device ...") -- continue-on-error is off on our sources -- and captures nothing from then on.
//
// The clock. The pipeline normally runs on THIS source's clock (the mic leg is the deepest; the AEC
// timing line and armAlignController log the owner). It is GstAudioBaseSrc's clock: ring-buffer
// samples done plus the device delay, which wasapi2 reports as 0. A device change is not a state
// change: no CLOCK_LOST, no new clock selection, and the restart (process_start without an offset
// reset) keeps the ring buffer's sample count. So the clock holds still only between the old
// device's last packet and the new one's first -- about one device period, because the new context
// was built and warmed up while the old one still captured -- and then runs on at the new device's
// rate: monotonic, no step back, a few ms behind wall time, the kind of offset the slaved reference
// source and sinks absorb all the time. A FAILED open is different: nothing advances the ring
// buffer, so the publisher's clock freezes with it. That is why an ERROR (or silence) ends the switch
// at once with a rebuild, which replaces the pipeline and its clock, instead of waiting it out.
namespace {
constexpr int kMicSwitchSetTimeoutMs = 5000;   // the set itself must return (wasapi2 only queues the change)
constexpr int kMicSwitchSilenceMs    = 4000;   // no pub-level message this long: the source stopped
constexpr int kMicSwitchSettleMs     = 5000;   // after the set returned: the new context is in by then
constexpr int kMicSwitchFlowingMs    = 1000;   // "audio is flowing" = a pub-level message this recent
}

bool PublishPipeline::switchMicrophoneInPlace(const QString &deviceId)
{
    if (!m_running || m_shuttingDown.load() || !m_pipeline) return false;
    GstElement *mic = gst_bin_get_by_name(GST_BIN(m_pipeline), "pub-audiosrc");
    if (!mic) return false;
    // By factory, not by the "device" property: wasapisrc has one too, without a live switch.
    GstElementFactory *f = gst_element_get_factory(mic);
    const gchar *kind = f ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)) : nullptr;
    if (g_strcmp0(kind, "wasapi2src") != 0) {
        qInfo() << "PublishPipeline: the microphone source is" << (kind ? kind : "unknown")
                << "- it cannot change device in place";
        gst_object_unref(mic);
        return false;
    }
    bool onMicClock = false;
    if (GstClock *pc = gst_element_get_clock(m_pipeline)) {
        if (GstClock *mc = gst_element_provide_clock(mic)) {
            onMicClock = (mc == pc);
            gst_object_unref(mc);
        }
        gst_object_unref(pc);
    }

    const quint64 seq = ++m_micSwitchSeq;
    {
        std::lock_guard<std::mutex> lk(m_micSwitchCell->wantedMx);
        m_micSwitchCell->wanted = deviceId.toUtf8();
        m_micSwitchCell->wantedSeq = seq;
    }
    // Watch from NOW: the new device's ERROR can be on the bus before the set's report hops back.
    // A newer pick restarts the watch for itself.
    m_micSwitchShown = deviceId.isEmpty() ? QStringLiteral("<default>") : deviceId;
    m_micSwitchClock.start();
    m_micSwitchSetAtMs = -1;
    m_micLevelAtMs = 0;
    m_micDrainedAtMs = 0;
    m_micSwitchWatching = true;
    m_micSwitchWatch.start();
    m_micSwitchedInPlace = true;   // pollBus: a later open error on this source belongs to a switch
    // The AEC align worker must not estimate until the swap is confirmed: its rings would straddle
    // the old and the new microphone, and a lock or a raised shift taken on them would stand until
    // the confirmation's epoch reset, about 5 s on. Not reopenInFlight: the reference re-open's
    // destroy-notify clears that whenever a re-open ends.
    if (m_align) m_align->micSwitchInFlight.store(true, std::memory_order_release);
    qInfo().noquote() << "PublishPipeline: microphone ->" << m_micSwitchShown
                      << "in place (wasapi2src live device change); the pipeline clock is"
                      << (onMicClock ? "this source's own (it holds still for the swap itself)"
                                     : "another element's");

    // The set waits for wasapi2's I/O thread, so it runs on GStreamer's pool thread, which holds
    // a ref on the element for the call. The task owns a copy of the cell and never touches
    // `this` there; its report hops to the Qt thread, where the alive token and the cell decide
    // whether this pipeline is still the one it was for.
    struct SetCtx {
        std::shared_ptr<MicSwitchCell> cell;
        std::weak_ptr<char> alive;    // m_aliveToken: tested on the Qt thread only
        PublishPipeline *self;        // dereferenced only after that test, on the Qt thread
    };
    gst_element_call_async(mic,
        [](GstElement *el, gpointer user) {
            SetCtx &ctx = *static_cast<SetCtx *>(user);
            MicSwitchCell &c = *ctx.cell;
            quint64 applied = 0;
            {
                std::lock_guard<std::mutex> one(c.applyMx);
                if (!c.alive.load()) return;   // torn down before we ran
                QByteArray id;
                {
                    std::lock_guard<std::mutex> lk(c.wantedMx);
                    id = c.wanted;
                    applied = c.wantedSeq;
                }
                // NULL for the system default, explicitly: leaving the property alone would keep
                // the endpoint the source is on.
                g_object_set(el, "device", id.isEmpty() ? nullptr : id.constData(), nullptr);
            }
            // qApp outlives every pipeline, so the hop itself is safe.
            QMetaObject::invokeMethod(qApp, [alive = ctx.alive, self = ctx.self, cell = ctx.cell, applied]() {
                if (alive.expired() || !cell->alive.load() || cell != self->m_micSwitchCell) return;
                self->onMicSwitchSet(applied);
            }, Qt::QueuedConnection);
        },
        new SetCtx{m_micSwitchCell, m_aliveToken, this},
        [](gpointer user) { delete static_cast<SetCtx *>(user); });
    gst_object_unref(mic);
    return true;
}

void PublishPipeline::onMicSwitchSet(quint64 seq)
{
    // A set applies the id wanted when it RUNS, so an earlier task can report a later pick; the
    // first report of the newest pick is the one that counts.
    if (!m_micSwitchWatching || seq != m_micSwitchSeq || m_micSwitchSetAtMs >= 0) return;
    m_micSwitchSetAtMs = m_micSwitchClock.elapsed();
    qInfo().noquote() << "PublishPipeline: microphone device set after" << m_micSwitchSetAtMs
                      << "ms; wasapi2 opens" << m_micSwitchShown
                      << "in the background while the old one keeps capturing";
}

void PublishPipeline::onMicSwitchWatchTick()
{
    if (!m_micSwitchWatching || m_shuttingDown.load() || !m_pipeline) { endMicSwitchWatch(); return; }
    const qint64 now = m_micSwitchClock.elapsed();
    // Judged against the newest pollBus, like the reference watchdog, so a stalled main thread
    // does not look like a stalled microphone. The old device keeps capturing until the swap,
    // so silence means the source stopped: a new device that opened but delivers nothing, or a
    // failure that posted no ERROR.
    const qint64 silentMs = m_micDrainedAtMs - m_micLevelAtMs;
    if (silentMs >= kMicSwitchSilenceMs) {
        failMicSwitch(QStringLiteral("no audio from the microphone source for %1 ms").arg(silentMs));
        return;
    }
    if (m_micSwitchSetAtMs < 0) {
        if (now >= kMicSwitchSetTimeoutMs)
            failMicSwitch(QStringLiteral("the device change had not returned after %1 ms").arg(now));
        return;
    }
    if (now - m_micSwitchSetAtMs < kMicSwitchSettleMs || silentMs >= kMicSwitchFlowingMs) return;
    endMicSwitchWatch();
    qInfo().noquote() << "PublishPipeline: microphone switch to" << m_micSwitchShown
                      << "confirmed - audio still flowing" << now << "ms after it was issued";
    // Echo cancelling on the new microphone. webrtcdsp has no reset (gstwebrtcdsp exposes none);
    // its AEC3 re-adapts to the new echo path by itself. The "AEC align" controller is what a
    // fresh build would start from scratch -- no lock, no shift -- and the in-place equivalent is
    // the reset the reference re-open uses: bump the epoch. The worker then clears its tracker and
    // both rings and measures the new mic's delay from nothing ("RESET reason=mic-switch").
    // The shift is NOT asked back to 0 from here: the worker's watchEpoch() knows what the new
    // timeline keeps (the drift rule's correction, which belongs to the reference source, not to the
    // microphone) and issues the one urgent request for it, replacing any raise still pending. A 0
    // from this thread first gave the reference two label steps within a tick (-80 -> 0 -> -80)
    // and a log line that blamed the wrong one. armAlignController() must NOT be called again on a
    // live cell: it would assign over a joinable worker thread.
    if (m_align && !m_align->inert.load()) {
        AecAlignCell &ac = *m_align;
        ac.micSwitched.store(true, std::memory_order_release);
        ac.epoch.fetch_add(1, std::memory_order_release);
    }
    // Estimates may run again -- only now, after the epoch bump: cleared before it, the worker
    // could run one estimate on rings that still straddle the two microphones. The order alone
    // does not close it: the worker's tick() reads the epoch (watchEpoch) before this flag, so a
    // bump and clear landing between those two reads would let one estimate run on rings that
    // were not reset. tick() therefore reads the epoch again after the flag and skips the
    // estimate when it moved.
    if (m_align) m_align->micSwitchInFlight.store(false, std::memory_order_release);
}

void PublishPipeline::endMicSwitchWatch()
{
    m_micSwitchWatching = false;
    if (m_micSwitchWatch.isActive()) m_micSwitchWatch.stop();
}

void PublishPipeline::failMicSwitch(const QString &reason)
{
    endMicSwitchWatch();
    // The rebuild replaces the align controller; until it runs, estimating is harmless again.
    if (m_align) m_align->micSwitchInFlight.store(false, std::memory_order_release);
    qWarning().noquote() << "PublishPipeline: in-place microphone switch to" << m_micSwitchShown
                         << "FAILED -" << reason
                         << "- handing the microphone to a publisher rebuild (selected -> default -> silent)";
    emit micSwitchFailed(reason);
}

bool PublishPipeline::buildCameraChain(int deviceIndex, bool hd1080)
{
    if (!m_pipeline || !m_funnel) return false;

    qDebug() << "PublishPipeline::buildCameraChain() — device" << deviceIndex << (hd1080 ? "1080p" : "720p");

    // --- Camera source: mfvideosrc preferred, ksvideosrc fallback ---
    // TALQ_PUB_TESTSRC (test/CI only — UNSET in production, where this
    // path is byte-identical to before): publish a synthetic high-motion
    // 720p feed through the REAL encoder + rtpgccbwe chain so
    // talq-call-test can validate the #111 GCC-floor fix headlessly (no
    // camera, no human). decodebin below passes the raw videotestsrc
    // buffer straight through unchanged.
    const bool kPubTestSrc = qEnvironmentVariableIsSet("TALQ_PUB_TESTSRC");
    if (kPubTestSrc) {
        // pattern=snow: every pixel of every frame changes, so the receiver's sparse-hash
        // distinct counter sees each frame and it is a hard case for the encoder (the #111
        // stress condition). It is made at 160x90 and scaled up 8x to the camera size: full-
        // resolution snow is incompressible, and under our Constrained Baseline caps (CAVLC) a
        // 720p snow P-frame needs ~19.5 KB even at the coarsest quantiser against a 3.5 Mbps
        // budget of ~14.6 KB/frame, so the Intel QSV encoder sent an all-skip frame about every
        // 4th frame. The receiver then saw ~75 % distinct frames and #111 failed on a test-
        // pattern artefact (#219). Upscaled snow still changes every macroblock every frame but
        // fits the budget (offline: 150/150 distinct, no skips). Real camera content, even dim
        // and noisy, did not cause skips in the same test.
        GError *perr = nullptr;
        m_cameraSrc = gst_parse_bin_from_description(
            "videotestsrc is-live=true pattern=snow"
            " ! video/x-raw,width=160,height=90,framerate=30/1"
            " ! videoscale", TRUE /* ghost the unlinked src pad as "src" */, &perr);
        if (perr) {
            qWarning() << "PublishPipeline: test source bin failed:" << perr->message;
            g_clear_error(&perr);
        }
        qDebug() << "PublishPipeline: TEST source (videotestsrc snow 160x90, upscaled) — "
                    "#111 harness mode";
    } else {
        m_cameraSrc = gst_element_factory_make("mfvideosrc", nullptr);
        if (m_cameraSrc) {
            qDebug() << "PublishPipeline: camera source: mfvideosrc";
        } else {
            m_cameraSrc = gst_element_factory_make("ksvideosrc", nullptr);
            if (m_cameraSrc)
                qDebug() << "PublishPipeline: camera source: ksvideosrc (fallback)";
        }
    }
    if (!m_cameraSrc) {
        qWarning() << "PublishPipeline: no camera capture plugin available";
        return false;
    }
    if (!kPubTestSrc)
        g_object_set(m_cameraSrc, "device-index", deviceIndex, nullptr);

    // Create camera branch elements
    m_camSrcCaps      = gst_element_factory_make("capsfilter", "cam-src-caps");
    m_camDecode       = gst_element_factory_make("decodebin", "cam-decode");
    m_videoConvert    = gst_element_factory_make("videoconvert", nullptr);
    m_videoCapsFilter = gst_element_factory_make("capsfilter", nullptr);
    m_bgAppsink       = gst_element_factory_make("appsink", "bg-appsink");
    m_bgAppsrc        = gst_element_factory_make("appsrc",  "bg-appsrc");
    m_tee             = gst_element_factory_make("tee", "camera-tee");
    m_encQueue        = gst_element_factory_make("queue", "enc-queue");
    m_cameraValve     = gst_element_factory_make("valve", "camera-valve");
    m_previewQueue    = gst_element_factory_make("queue", "preview-queue");
    m_previewConvert  = gst_element_factory_make("videoconvert", "preview-convert");
    m_previewAppsink  = gst_element_factory_make("appsink", "preview-sink");

    if (!m_camSrcCaps || !m_camDecode ||
        !m_videoConvert || !m_videoCapsFilter || !m_bgAppsink || !m_bgAppsrc ||
        !m_tee || !m_encQueue ||
        !m_cameraValve || !m_previewQueue || !m_previewConvert || !m_previewAppsink) {
        qWarning() << "PublishPipeline: failed to create camera branch elements";
        // Clean up any elements that were created (not yet added to pipeline)
        auto freeIf = [](GstElement *&el) { if (el) { gst_object_unref(el); el = nullptr; } };
        freeIf(m_cameraSrc);
        freeIf(m_camSrcCaps);
        freeIf(m_camDecode);
        freeIf(m_videoConvert);
        freeIf(m_videoCapsFilter);
        freeIf(m_bgAppsink);
        freeIf(m_bgAppsrc);
        freeIf(m_tee);
        freeIf(m_encQueue);
        freeIf(m_cameraValve);
        freeIf(m_previewQueue);
        freeIf(m_previewConvert);
        freeIf(m_previewAppsink);
        return false;
    }

    // Configure elements
    // Camera SOURCE caps (on mfvideosrc, BEFORE decodebin). The mode is
    // resolved in MediaDeviceManager from the device's real advertised
    // caps (Settings → Camera Quality; "Auto" = absolute best) and stored
    // as ONE exact structure in Video/cameraSrcCaps. A single fixed
    // structure is what actually forces the mode — a permissive multi-
    // structure menu lets mfvideosrc fall back to its native raw format
    // (raw 1280x720 over USB negotiates 30/1 but delivers ~10 real fps;
    // MJPEG is ~10:1 compressed so it fits USB and yields a true 30 fps,
    // which is why other call apps are smooth on the same camera).
    // decodebin (below) auto-plugs jpegdec for MJPEG or passes raw
    // through. If the setting is empty (device exposed no parseable
    // modes / pre-population), fall back to the permissive ≤720p menu.
    {
        GstCaps *caps = nullptr;
        QString srcCapsStr;
        bool userForced = false;   // true ⇒ a user Settings pick is in
                                    // effect; arms the no-frames watchdog
                                    // so a bad pick can never strand the
                                    // camera (auto-recover to Auto).
        if (kPubTestSrc) {
            // Exercise exactly the pinned 720p30 path #111 is about.
            srcCapsStr = QStringLiteral(
                "video/x-raw,width=1280,height=720,framerate=30/1");
            caps = gst_caps_from_string(srcCapsStr.toUtf8().constData());
        } else {
            QSettings s("TalQ", "TalQ");
            s.beginGroup("Video");
            srcCapsStr = s.value("cameraSrcCaps").toString();
            s.endGroup();
            if (!srcCapsStr.isEmpty()) {
                caps = gst_caps_from_string(srcCapsStr.toUtf8().constData());
                if (caps) userForced = true;
            }
        }
        m_camForcedCapsActive = userForced;
        if (caps) {
            qDebug() << "PublishPipeline: forcing camera mode:" << srcCapsStr;
        } else {
            if (!srcCapsStr.isEmpty())
                qWarning() << "PublishPipeline: bad cameraSrcCaps, using menu:"
                           << srcCapsStr;
            caps = gst_caps_from_string(
                "image/jpeg,width=(int)[1,1280],height=(int)[1,720],"
                  "framerate=(fraction)30/1;"
                "video/x-raw,width=(int)[1,1280],height=(int)[1,720],"
                  "framerate=(fraction)30/1;"
                "image/jpeg,width=(int)[1,1280],height=(int)[1,720],"
                  "framerate=(fraction)[15/1,60/1];"
                "video/x-raw,width=(int)[1,1280],height=(int)[1,720],"
                  "framerate=(fraction)[15/1,60/1];"
                "video/x-raw,width=(int)[1,1280],height=(int)[1,720],"
                  "framerate=(fraction)[1/1,60/1]");
        }
        g_object_set(m_camSrcCaps, "caps", caps, nullptr);
        gst_caps_unref(caps);
    }
    // Post-decode capsfilter — Phase 3.3b pins BGRx so the BG bridge has
    // a consistent input format to map without per-frame caps checks.
    // The shared chain downstream (sharedConvert) re-formats to whatever
    // the encoder wants (NV12/I420); BGRx → encoder via convert is the
    // same hop the pre-3.3b chain used implicitly.
    {
        GstCaps *raw = gst_caps_from_string("video/x-raw,format=BGRx");
        g_object_set(m_videoCapsFilter, "caps", raw, nullptr);
        gst_caps_unref(raw);
        qDebug() << "PublishPipeline: camera caps: BGRx (BG bridge needs "
                    "consistent input); sharedConvert handles encoder format";
    }
    // #20 Phase 3.3b — BG appsink + appsrc. The sink pulls BGRx samples;
    // the callback decides per-frame whether to engine-process (mode !=
    // None) or zero-copy push-through (mode == None). The src receives
    // BGRx buffers with the same PTS+duration. emit-signals on the sink
    // so the C++ callback fires; is-live + format=time + block=false on
    // the src so it integrates with the live camera clock.
    {
        GstCaps *bgrxCaps = gst_caps_from_string("video/x-raw,format=BGRx");
        g_object_set(m_bgAppsink,
            "emit-signals", TRUE,
            "caps",  bgrxCaps,
            "drop",  TRUE,
            "max-buffers", 2,
            "sync",  FALSE,    // streaming-thread already paced by the camera
            "async", FALSE,    // 0.40.13 — RCA: see preview-appsink below
            nullptr);
        // NO static "caps" on the appsrc. Every sample is pushed with
        // push_sample carrying the camera's full caps (BGRx + concrete
        // width/height/framerate), which appsrc emits as the caps event
        // ahead of the first buffer. Setting a static dimension-less
        // "video/x-raw,format=BGRx" here (as shipped through 0.60.0) made
        // GstBaseSrc negotiate those caps at task start — BEFORE the
        // first sample — so preview-convert received caps with no
        // width/height, failed setcaps ("invalid caps", garbage fixation
        // like 1x70@0/1 + gst_util_fraction CRITICALs) and had to rely on
        // sticky-event retry to recover when the real caps arrived.
        // Field logs 2026-07-10 (Kalin Iris Xe + a low-end Intel UHD 620 laptop) showed
        // this fired on every camera enable. With no static caps, appsrc
        // negotiates nothing until the first real sample.
        g_object_set(m_bgAppsrc,
            "is-live", TRUE,
            "format", GST_FORMAT_TIME,
            "block",   FALSE,
            "stream-type", 0,   // GST_APP_STREAM_TYPE_STREAM
            // 0.51.x OOM/FREEZE FIX. This was max-bytes=0 (UNBOUNDED) on the
            // assumption that downstream always drains it. The 0.51.0 encode-load
            // controller broke that assumption: when it throttles the encoders
            // (sheds layers / drops fps), the encoder branch stops consuming and
            // every captured camera frame piled into this appsrc FOREVER — the
            // [LEAK] heartbeat showed bgQ growing ~108MB/s (one 720p frame per
            // camera frame) → native memory exhaustion → the machine froze. Bound
            // the queue to a few frames and DROP THE OLDEST when full (a stalled
            // encoder must cost dropped frames, never unbounded memory). The
            // healthy path never hits the bound (downstream keeps it near-empty).
            "max-bytes", gint64(32 * 1024 * 1024),   // ~4×1080p / ~8×720p BGRx
            "leaky-type", 2 /* GST_APP_LEAKY_TYPE_DOWNSTREAM — drop OLDEST when full */,
            "do-timestamp", FALSE,    // we copy PTS from the input sample
            nullptr);
        gst_caps_unref(bgrxCaps);
        g_signal_connect(m_bgAppsink, "new-sample",
            G_CALLBACK(onBgSample), this);
    }
    // Queues: leaky downstream to prevent blocking
    g_object_set(m_encQueue, "leaky", 2 /* downstream */, "max-size-buffers", 3, nullptr);
    g_object_set(m_previewQueue, "leaky", 2, "max-size-buffers", 2, nullptr);
    // Valve starts closed — camera frames don't reach funnel until enableCamera
    g_object_set(m_cameraValve, "drop", TRUE, nullptr);
    // Preview appsink
    {
        GstCaps *previewCaps = gst_caps_from_string("video/x-raw,format=BGRx");
        g_object_set(m_previewAppsink,
            "emit-signals", TRUE,
            "caps", previewCaps,
            "drop", TRUE,
            "max-buffers", 1,
            // 0.40.13 — async=FALSE. BaseSink defaults to async=TRUE,
            // meaning the sink REQUIRES a preroll buffer in PAUSED
            // before allowing the pipeline to reach PLAYING. With the
            // BG bridge in the chain (appsink → callback → appsrc),
            // preroll creates a circular dependency: bg-appsink emits
            // "new-preroll" (not "new-sample") in PAUSED, our
            // onBgSample callback hooks ONLY "new-sample", so no
            // buffer ever gets pushed to bg-appsrc, so preview-appsink
            // never receives its preroll buffer, so the pipeline stays
            // pending=PLAYING forever and preview-appsink stays in
            // READY → no PiP, no remote video.
            // Setting async=FALSE makes the sink transition directly
            // to PLAYING without waiting for a preroll buffer. RCA'd
            // 2026-05-27 via TALQ_DEBUG_PIPELINE state dumps at t+200ms,
            // t+1s, t+3s — preview-appsink stayed READY across all.
            "async", FALSE,
            nullptr);
        gst_caps_unref(previewCaps);
        g_signal_connect(m_previewAppsink, "new-sample",
            G_CALLBACK(onPreviewSample), this);
    }

    // Add all camera elements to pipeline
    gst_bin_add_many(GST_BIN(m_pipeline),
        m_cameraSrc, m_camSrcCaps, m_camDecode,
        m_videoConvert, m_videoCapsFilter,
        m_bgAppsink, m_bgAppsrc,    // #20 Phase 3.3b bridge
        m_tee,
        m_encQueue, m_cameraValve,
        m_previewQueue, m_previewConvert, m_previewAppsink, nullptr);

    // Capture chain: cameraSrc → camSrcCaps → decodebin →(dynamic pad)→
    // videoConvert → videoCapsFilter → tee. decodebin's src pad appears
    // only once it sees data, so link it to videoConvert in pad-added.
    g_signal_connect(m_camDecode, "pad-added",
        G_CALLBACK(+[](GstElement *, GstPad *pad, gpointer ud) {
            auto *conv = static_cast<GstElement *>(ud);
            GstPad *sink = gst_element_get_static_pad(conv, "sink");
            if (sink) {
                if (!gst_pad_is_linked(sink)) {
                    GstCaps *c = gst_pad_get_current_caps(pad);
                    if (!c) c = gst_pad_query_caps(pad, nullptr);
                    const GstStructure *s = c ? gst_caps_get_structure(c, 0) : nullptr;
                    const gchar *n = s ? gst_structure_get_name(s) : nullptr;
                    if (n && g_str_has_prefix(n, "video"))
                        gst_pad_link(pad, sink);
                    if (c) gst_caps_unref(c);
                }
                gst_object_unref(sink);
            }
        }), m_videoConvert);

    gboolean linked = gst_element_link_many(m_cameraSrc, m_camSrcCaps, m_camDecode, nullptr);
    // #20 Phase 3.3b — break the capsfilter→tee link and insert the BG
    // bridge: capsfilter→bgAppsink (consumer in onBgSample) … bgAppsrc→tee.
    // Frames cross through the C++ callback whether or not the engine is
    // active; with Off-mode the callback push-throughs the same buffer so
    // there's a one-shot extra memcpy across the bridge boundary, which
    // is negligible at 720p30 (≤ 70 MB/s, well under the existing convert
    // throughput on the same thread).
    linked = linked && gst_element_link_many(m_videoConvert, m_videoCapsFilter, m_bgAppsink, nullptr);
    linked = linked && gst_element_link_many(m_bgAppsrc, m_tee, nullptr);

    // Link encoder branch: tee → encQueue → cameraValve
    linked = linked && gst_element_link_many(m_encQueue, m_cameraValve, nullptr);

    // Link preview branch: previewQueue → previewConvert → previewAppsink
    linked = linked && gst_element_link_many(m_previewQueue, m_previewConvert, m_previewAppsink, nullptr);

    if (!linked) {
        qWarning() << "PublishPipeline: failed to link camera branch chains";
        return false;  // elements are in the pipeline already; cleanup() will free them
    }

    // Link tee src pads to each branch
    GstPad *teeSrcEnc = gst_element_request_pad_simple(m_tee, "src_%u");
    GstPad *encQueueSink = gst_element_get_static_pad(m_encQueue, "sink");
    GstPadLinkReturn r1 = gst_pad_link(teeSrcEnc, encQueueSink);
    gst_object_unref(teeSrcEnc);
    gst_object_unref(encQueueSink);

    GstPad *teeSrcPreview = gst_element_request_pad_simple(m_tee, "src_%u");
    GstPad *previewQueueSink = gst_element_get_static_pad(m_previewQueue, "sink");
    GstPadLinkReturn r2 = gst_pad_link(teeSrcPreview, previewQueueSink);
    gst_object_unref(teeSrcPreview);
    gst_object_unref(previewQueueSink);

    if (r1 != GST_PAD_LINK_OK || r2 != GST_PAD_LINK_OK) {
        qWarning() << "PublishPipeline: tee pad link failed:" << r1 << r2;
        return false;
    }

    // 1.0.7 -- count the frames into and out of the enc-queue (encQueueFlow()). The queue drops
    // frames without a word when the chain after it falls behind; these counts are how the load
    // tick sees that. Same discipline as the encoder probes: each ctx holds a shared_ptr to the
    // cell (freed by the pad's destroy-notify), never `this`.
    {
        const struct { const char *pad; bool isSrc; } encQueuePads[] = {
            { "sink", false }, { "src", true } };
        for (const auto &q : encQueuePads) {
            if (GstPad *p = gst_element_get_static_pad(m_encQueue, q.pad)) {
                gst_pad_add_probe(p, GstPadProbeType(GST_PAD_PROBE_TYPE_BUFFER
                                                     | GST_PAD_PROBE_TYPE_BUFFER_LIST),
                                  onEncQueueProbe, new EncQueueProbeCtx{ m_encodeLoad, q.isSrc },
                                  [](gpointer c){ delete static_cast<EncQueueProbeCtx *>(c); });
                gst_object_unref(p);
            }
        }
    }

    // Link cameraValve → funnel (permanent connection via request pad)
    GstPad *cameraValveSrc = gst_element_get_static_pad(m_cameraValve, "src");
    GstPad *funnelSink = gst_element_request_pad_simple(m_funnel, "sink_%u");
    GstPadLinkReturn r3 = gst_pad_link(cameraValveSrc, funnelSink);
    gst_object_unref(cameraValveSrc);
    gst_object_unref(funnelSink);

    if (r3 != GST_PAD_LINK_OK) {
        qWarning() << "PublishPipeline: cameraValve → funnel link failed:" << r3;
        return false;
    }

    // Camera chain is fully built and permanently linked to funnel.
    // enableCamera() just flips valves and syncs states.
    addVidqProbe(m_cameraSrc, "src", CameraSrc, true);
    addVidqProbe(m_encQueue, "sink", QueueIn);
    addVidqProbe(m_encQueue, "src", QueueOut);
    g_signal_connect_data(m_encQueue, "overrun", G_CALLBACK(onVidqOverrun),
                          new std::shared_ptr<VidqCell>(m_vidq),
                          [](gpointer p, GClosure *) { delete static_cast<std::shared_ptr<VidqCell> *>(p); },
                          GConnectFlags(0));
    qDebug() << "PublishPipeline: camera chain built and linked to funnel (valve drop=TRUE)";
    return true;
}

void PublishPipeline::enableCamera(int deviceIndex, bool hd1080)
{
    if (m_cameraEnabled || !m_pipeline) return;

    // 1. Build camera chain if not yet built (links cameraValve → funnel permanently)
    if (!m_cameraSrc) {
        if (!buildCameraChain(deviceIndex, hd1080)) {
            emit cameraError("No camera available");
            return;
        }
    }

    // 2. Sync all camera elements to PLAYING
    gst_element_sync_state_with_parent(m_camSrcCaps);
    gst_element_sync_state_with_parent(m_camDecode);
    gst_element_sync_state_with_parent(m_videoConvert);
    gst_element_sync_state_with_parent(m_videoCapsFilter);
    // #20 Phase 3.3b — the BG bridge sits between capsfilter and tee.
    // Without these two syncs, the appsink/appsrc stay in NULL state
    // (we bin-add them during enableCamera, well after start() has
    // already promoted the pipeline to PLAYING) and the camera feed
    // never reaches the encoder branch. Shipped broken in 0.39.1-0.39.3
    // — caught in the post-ship code review.
    gst_element_sync_state_with_parent(m_bgAppsink);
    gst_element_sync_state_with_parent(m_bgAppsrc);
    gst_element_sync_state_with_parent(m_tee);
    gst_element_sync_state_with_parent(m_encQueue);
    gst_element_sync_state_with_parent(m_cameraValve);
    gst_element_sync_state_with_parent(m_previewQueue);
    gst_element_sync_state_with_parent(m_previewConvert);
    gst_element_sync_state_with_parent(m_previewAppsink);
    // 0.40.13 — RCA showed the pipeline was stuck in PAUSED at this
    // point (instrumented dump after enableCamera+200ms: m_pipeline
    // cur=PAUSED pending=PAUSED, every downstream element PAUSED).
    // start()'s initial set_state(PLAYING) had returned NO_PREROLL /
    // ASYNC and the pipeline never made it to PLAYING — so every
    // child added later inherited PAUSED via sync_state_with_parent,
    // and PAUSED appsinks don't emit `new-sample`. Re-issuing
    // set_state(pipeline, PLAYING) here forces the cascade through
    // the just-added camera chain. Cheap when already PLAYING.
    gst_element_set_state(m_pipeline, GST_STATE_PLAYING);

    // 0.60.5 — build the GL compositor + ORT session NOW, in parallel with
    // the camera's ~1 s COM init, instead of on the first frame that arrives.
    // Cold init is 200 ms - 1.07 s (bench) and 0.60.2 frees the engine when
    // the background is turned OFF, so EVERY re-enable pays it again. Frames
    // that arrive before it completes are covered by the engine's mosaic
    // fallback (never the raw camera — see BackgroundEngine.h), so this is
    // purely about how long the user spends as a smudge, not about safety.
    // Idempotent and queued; costs nothing when the engine is already up or
    // the mode is None.
    //
    // 2026-07-14 — and invalidate the frame mailbox FIRST: enableCamera is
    // the camera-continuity boundary (call start, video unmute), and the
    // output slot may still hold a composite from before the gap — from the
    // previous call, or from before the mute. Those pixels were captured for
    // a different moment/audience; the wall-clock staleness bound would
    // reject most of them, but the boundary is known HERE, so make it
    // explicit rather than statistical.
    if (m_backgroundEngine) {
        m_backgroundEngine->resetMailbox();
        m_backgroundEngine->prewarm();
    }

    // Start camera source LAST and async — mfvideosrc COM init blocks ~1s
    gst_element_set_state(m_cameraSrc, GST_STATE_PLAYING);

    // Pipeline-state RCA dump. Runtime-gated on env var TALQ_DEBUG_PIPELINE
    // (e.g. `set TALQ_DEBUG_PIPELINE=1 & talq.exe`). When off (the
    // default in shipped builds) the std::getenv check costs nothing
    // meaningful and the timers are never armed. Dumps states at
    // 200/1000/3000 ms so we can see whether the pipeline converges.
    // Kept in source permanently as a reusable diagnostic.
    if (const char *e = std::getenv("TALQ_DEBUG_PIPELINE"); e && *e == '1') {
        auto schedule = [this](int delayMs, const char *label) {
            QTimer::singleShot(delayMs, this, [this, label]() {
                FILE *f = std::fopen("C:/temp/talq-pipe.log", "a");
                if (!f) return;
                auto dump = [f](const char *name, GstElement *el) {
                    if (!el) { std::fprintf(f, "  %-18s = NULL pointer\n", name); return; }
                    GstState cur = GST_STATE_VOID_PENDING, pending = GST_STATE_VOID_PENDING;
                    gst_element_get_state(el, &cur, &pending, 0);
                    static const char *names[] = {"VOID","NULL","READY","PAUSED","PLAYING"};
                    int ci = (cur     >= 0 && cur     < 5) ? (int)cur     : 0;
                    int pi = (pending >= 0 && pending < 5) ? (int)pending : 0;
                    std::fprintf(f, "  %-18s cur=%-7s pending=%s\n", name, names[ci], names[pi]);
                };
                std::fprintf(f, "=== enableCamera+%s states ===\n", label);
                dump("m_pipeline",       m_pipeline);
                dump("m_cameraSrc",      m_cameraSrc);
                dump("m_camSrcCaps",     m_camSrcCaps);
                dump("m_camDecode",      m_camDecode);
                dump("m_videoConvert",   m_videoConvert);
                dump("m_videoCapsFilter",m_videoCapsFilter);
                dump("m_bgAppsink",      m_bgAppsink);
                dump("m_bgAppsrc",       m_bgAppsrc);
                dump("m_tee",            m_tee);
                dump("m_encQueue",       m_encQueue);
                dump("m_cameraValve",    m_cameraValve);
                dump("m_previewQueue",   m_previewQueue);
                dump("m_previewConvert", m_previewConvert);
                dump("m_previewAppsink", m_previewAppsink);
                std::fclose(f);
            });
        };
        schedule(200,  "200ms");
        schedule(1000, "1s");
        schedule(3000, "3s");
    }

    // 3. Flip valves — camera frames flow, dummy frames stop. Also stop
    //    the 5-s dummy-halt timer (if it hadn't fired yet) so it cannot
    //    fire after we've intentionally taken over with the camera valve.
    m_dummyHaltTimer.stop();
    g_object_set(m_cameraValve, "drop", FALSE, nullptr);
    g_object_set(m_dummyValve, "drop", TRUE, nullptr);

    // 4. Pause dummy source to save CPU (stays linked to funnel)
    gst_element_set_state(m_dummySrc, GST_STATE_PAUSED);

    m_cameraEnabled = true;
    for (auto &v : m_vidq->counts) v.store(0, std::memory_order_relaxed);
    m_vidq->overruns.store(0, std::memory_order_relaxed);
    m_vidqSeconds = 0;
    m_vidqInterval.start();
    m_vidqTimer.start();
    m_camFirstFrameSeen.store(false, std::memory_order_relaxed);
    if (!qEnvironmentVariableIsSet("TALQ_PUB_TESTSRC"))
        m_camFramesNoticePending.store(true, std::memory_order_relaxed);
    // 0.52.13 — reset the stall tracker + recovery budget and arm the watchdog for
    // EVERY enable (was gated on m_camForcedCapsActive, so Auto never self-healed).
    m_camFrameCount.store(0, std::memory_order_relaxed);
    m_camLastSeenCount = 0;
    m_camStallTicks = 0;
    m_camHealthyTicks = 0;
    m_camRecoveryAttempts = 0;
    qDebug() << "PublishPipeline: arming stall-aware camera watchdog";
    m_camStartWatchdog.start();

    // Force an immediate I-frame so the receiver gets a clean baseline
    // of real camera content. Without this, the encoder continues
    // emitting P-frames referenced against the just-replaced dummy
    // (black 16×16 upscaled), and the receiver decodes them against
    // that wrong baseline — blocky/choppy video until the next periodic
    // keyframe (~1 s at GOP=30, ~2 s at the old GOP=60). The standard
    // WebRTC mechanism: GstForceKeyUnit as a CUSTOM_UPSTREAM event
    // pushed at the pipeline; webrtcbin/encoder honor it and the very
    // next encoded frame becomes an I-frame. Send it twice — once now
    // (in case the first camera frame arrives before the event clears
    // the pipeline) and again ~200 ms later, after mfvideosrc's COM
    // init has settled and real frames are reliably flowing.
    auto sendForceKeyUnit = [this]() {
        if (!m_pipeline) return;
        GstStructure *s = gst_structure_new("GstForceKeyUnit",
            "all-headers", G_TYPE_BOOLEAN, TRUE, nullptr);
        GstEvent *ev = gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM, s);
        gst_element_send_event(m_pipeline, ev);
    };
    sendForceKeyUnit();
    QTimer::singleShot(200, this, sendForceKeyUnit);
    qDebug() << "PublishPipeline: requested immediate keyframe (camera enable)";
    // Undo the camera-off idle clamp: re-seed every active layer's encoder
    // to its nominal bitrate and clear per-layer deadband so the next GCC
    // notify re-applies live targets (onGccBitrate compares against
    // L.lastAppliedBitrate per-layer).
    for (auto &L : m_layers) {
        L.lastAppliedBitrate = 0;
        if (L.active && L.encoder)
            setWebrtcVideoEncoderBitrate(L.encoder, m_useH264, (guint)L.nominalBitrate);
    }
    qDebug() << "PublishPipeline: camera enabled (valve flip, no relink, "
                "encoders re-seeded, GCC re-armed)";
}

void PublishPipeline::reArmCameraSource()
{
    // 0.52.13 — stall recovery (driven by the stall-aware watchdog): the MF
    // reader leaked a frame then wedged (Intel MF/D3D concurrency under
    // screen-share load). Re-arm the source — NULL→PLAYING at the SAME caps, the
    // automated equivalent of the manual camera off/on that fixes it. We do NOT
    // swap caps on the still-linked PLAYING capsfilter (that renegotiates a live
    // pad, and per the root-cause the mode is a red herring — the cause is the
    // race). A genuinely-bad forced pick is handled separately on give-up.
    if (!m_cameraEnabled || !m_cameraSrc) return;
    if (m_camRebuildInFlight) return;             // don't stack re-arms
    m_camRebuildInFlight = true;
    // The source restarts: say so again once frames are back (cameraFramesFlowing).
    if (!qEnvironmentVariableIsSet("TALQ_PUB_TESTSRC"))
        m_camFramesNoticePending.store(true, std::memory_order_relaxed);
    // Re-arm on GStreamer's element-pool thread: the parky mfvideosrc NULL must
    // NOT run on the Qt main thread (mirrors disableCamera). No-capture lambda
    // (converts to the C function pointer) that touches ONLY `src` — which
    // gst_element_call_async refs for the call — and never `this`, so a
    // concurrent teardown can't UAF.
    gst_element_call_async(m_cameraSrc,
        [](GstElement *src, gpointer) {
            gst_element_set_state(src, GST_STATE_NULL);     // parks until the stream lock frees
            gst_element_set_state(src, GST_STATE_PLAYING);  // re-arm the MF reader
        },
        nullptr, nullptr);
    // Clear the in-flight guard + open a fresh stall window after the re-arm has
    // had time to complete. QTimer bound to `this` → auto-cancelled on
    // destruction (never touches a dead object); the callback above never touches
    // `this`. If still wedged afterwards, the watchdog re-arms again (2-cap).
    QTimer::singleShot(3000, this, [this]() {
        m_camFrameCount.store(0, std::memory_order_relaxed);
        m_camLastSeenCount = 0;
        m_camStallTicks = 0;
        m_camRebuildInFlight = false;
    });
}

void PublishPipeline::armFarRefWatchdog()
{
    m_farRefWatchdog.stop();
    // Retire anything a previous arm of THIS object left running, then start from a fresh
    // cell: a re-open from the old arm holds the old one (now not alive) and stays inert.
    m_farRefCell->alive.store(false);
    m_farRefCell = std::make_shared<FarRefCell>();
    m_farRefStuckLogged = false;
    m_farRefRetargetPending = false;   // the tail being armed was built on m_farOutputDeviceId
    m_clockLostLogged = 0;
    // Inert unless OUR canceller is running on a loopback reference WE built. With the OS
    // cancelling (TALQ_MIC=comms) or AEC off there is no tail, no `pub-far-ref-level`, and
    // nothing to watch; m_osAecActive is never reset, hence the belt and braces. And the
    // level element must really exist: without it no message could ever arrive, and a
    // healthy source would be re-opened five times for nothing.
    bool haveLevel = false;
    if (m_pipeline) {
        if (GstElement *lvl = gst_bin_get_by_name(GST_BIN(m_pipeline), "pub-far-ref-level")) {
            haveLevel = true;
            gst_object_unref(lvl);
        }
    }
    if (!m_aecEnabled || m_osAecActive || !m_farSrc || !haveLevel) {
        m_farRefPolicy.disarm();
        return;
    }
    m_farRefCell->alive.store(true);
    m_farRefClock.start();
    m_farRefDrainedMs = 0;
    m_farRefReopens = 0;
    m_farRefPolicy.arm(0);
    m_farRefSilence.reset();
    const int blackout = qEnvironmentVariableIntValue("TALQ_TEST_FARREF_BLACKOUT_AFTER_MS");
    m_farRefCell->testBlackout.store(blackout > 0);
    m_farRefTestBlackoutFromMs = blackout > 0 ? blackout : 0;
    m_farRefWatchdog.start();
    const talq::FarRefStallConfig &c = m_farRefPolicy.config();
    qInfo().nospace() << "PublishPipeline: AEC reference watchdog armed — a reference with no level message for "
                      << c.staleMs << " ms (" << c.warmupMs << " ms before its first) is re-opened, up to "
                      << c.maxAttempts << " times; erle-proxy now carries farRefAgeMs / farRefStale";
    // Which element's clock is the publisher's? Cycling the reference posts CLOCK_LOST; the bin
    // forwards that only when it was the SELECTED clock, and the answer depends on the chain
    // depths of the real topology (the mic leg is deeper than this tail, so normally the
    // mic's clock wins). Logged, read-only, so a field log can tell the two cases apart.
    if (GstClock *pc = gst_element_get_clock(m_pipeline)) {
        GstClock *rc = gst_element_provide_clock(m_farSrc);
        qInfo().nospace() << "PublishPipeline: pipeline clock is "
                          << (rc && rc == pc ? "the AEC REFERENCE's own clock (a stall also freezes the publisher clock)"
                                             : "not the AEC reference's (the reference is slaved to it)");
        // Instrument: name the clocks and the reference source's timing settings, so a field log
        // says whether the reference timeline is slaved (skew re-sync jumps), re-timestamped, or
        // free-running, and which element is the pipeline's clock provider.
        {
            // The mic source can be a wasapi2src, an appsrc (TALQ_MIC=comms) or a test source,
            // so only read properties the element really has (a missing one would print a
            // GLib warning); -1 means "this element has no such property".
            auto readInt = [](GstElement *e, const char *prop) -> int {
                if (!e || !g_object_class_find_property(G_OBJECT_GET_CLASS(e), prop)) return -1;
                gint v = -1;
                g_object_get(e, prop, &v, nullptr);
                return v;
            };
            GstElement *mic = gst_bin_get_by_name(GST_BIN(m_pipeline), "pub-audiosrc");
            qInfo().nospace() << "PublishPipeline: AEC timing - pipeline clock '" << GST_OBJECT_NAME(pc)
                              << "'; reference source (pub-aec-ref) provide-clock=" << readInt(m_farSrc, "provide-clock")
                              << " slave-method=" << readInt(m_farSrc, "slave-method")
                              << " (0 resample, 1 re-timestamp, 2 skew, 3 none)"
                              << "; mic source (pub-audiosrc) provide-clock=" << readInt(mic, "provide-clock")
                              << " slave-method=" << readInt(mic, "slave-method");
            if (mic) gst_object_unref(mic);
        }
        if (rc) gst_object_unref(rc);
        gst_object_unref(pc);
    }
    if (m_farRefCell->testBlackout.load())
        qWarning().nospace() << "PublishPipeline: TEST HOOK TALQ_TEST_FARREF_BLACKOUT_AFTER_MS=" << m_farRefTestBlackoutFromMs
                             << " — reference messages are ignored from then on to simulate a stall, until a re-open returns";
}

void PublishPipeline::onFarRefWatchdogTick()
{
    if (m_shuttingDown.load() || !m_pipeline || !m_farSrc) { m_farRefWatchdog.stop(); return; }
    const talq::FarRefStallConfig &c = m_farRefPolicy.config();
    // A re-open that has not RETURNED from GStreamer yet is still running. Do not ask the
    // policy meanwhile: it would spend one of its attempts on a re-open we cannot issue,
    // and each extra call_async would only park another pool thread behind the element's
    // state lock. (reArmCameraSource guards the same way with m_camRebuildInFlight.) Once
    // it has been out for a while, say so once -- it means a wasapi2 Open is not
    // returning, and a teardown then cannot complete either.
    if (m_farRefCell->inFlight.load(std::memory_order_acquire)) {
        const qint64 outMs = m_farRefClock.elapsed() - m_farRefCell->inFlightSinceMs.load(std::memory_order_relaxed);
        if (outMs >= 10000 && !m_farRefStuckLogged) {
            m_farRefStuckLogged = true;
            qWarning().nospace() << "PublishPipeline: AEC reference re-open has not returned after " << outMs
                                 << " ms (wasapi2 activation not completing?); no further re-open is attempted "
                                    "until it does, and this publisher's teardown may not complete";
        }
        return;
    }
    m_farRefStuckLogged = false;
    // An output-device switch that arrived while that re-open was running: apply it now the
    // element is free. Not a stall, so the policy is not asked and spends no attempt on it.
    if (m_farRefRetargetPending) {
        reopenFarRefSource(/*deviceSwitch=*/true);
        return;
    }
    switch (m_farRefPolicy.onTick(m_farRefDrainedMs)) {
    case talq::FarRefAction::Reopen: {
        const qint64 age = m_farRefPolicy.messageAgeMs(m_farRefDrainedMs);
        qWarning().nospace()
            << "PublishPipeline: AEC reference STALLED — "
            << (age < 0 ? QStringLiteral("no pub-far-ref-level message since the call started")
                        : QStringLiteral("no pub-far-ref-level message for %1 ms").arg(age))
            << " (last farRefRMS " << m_aecFarRefRms << " dB); the canceller has no usable far end. "
            << "Re-opening pub-aec-ref, attempt " << m_farRefPolicy.attempts() << " of " << c.maxAttempts;
        reopenFarRefSource();
        break;
    }
    case talq::FarRefAction::GiveUp:
        qWarning().nospace()
            << "PublishPipeline: AEC reference has not held for " << c.healthyMs << " ms after any of "
            << c.maxAttempts << " re-opens — giving up for this call (echo cancellation is NOT working); "
               "watching again once it delivers continuously";
        break;
    case talq::FarRefAction::None:
        break;
    }
    // A reference that keeps ARRIVING but reads digital silence while a played peer is
    // audible: the stall logic above cannot see it (messages arrive), the canceller has
    // nothing to subtract all the same. Diagnosis only; nothing is re-opened for it.
    const qint64 nowMs = m_farRefClock.elapsed();
    if (m_farRefSilence.onTick(nowMs, m_farRefPolicy.referenceAlive(m_farRefDrainedMs))
        == talq::FarRefSilenceEvent::Blind) {
        const talq::FarRefSilenceConfig &sc = m_farRefSilence.config();
        qWarning().nospace()
            << "PublishPipeline: WARN AEC reference SILENT — arriving but at or below " << sc.silentDb
            << " dB for " << m_farRefSilence.silentForMs(nowMs) / 1000 << " s while received audio played for "
            << m_farRefSilence.flowMs() / 1000 << " s of it (peer peak up to " << m_farRefSilence.rxPeakDb()
            << " dB): the canceller is blind. Likely the sound moved to an output the loopback does not capture "
            << "(reference device=" << (m_farOutputDeviceId.isEmpty() ? QStringLiteral("<default>") : m_farOutputDeviceId)
            << "); repeated at most every " << sc.repeatMs / 1000 << " s while it lasts";
    }
}

void PublishPipeline::noteReceivedAudioPeak(double peakDb)
{
    if (!m_farRefWatchdog.isActive() || !m_farRefClock.isValid()) return;
    m_farRefSilence.onRxPeak(m_farRefClock.elapsed(), peakDb);
}

// [AUDDEV] What the microphone (pub-audiosrc) and the AEC reference (pub-aec-ref) read
// back, plus the default endpoints. Runs on GStreamer's pool thread with its own refs on
// the two elements and never touches `this`: a wasapi2 element holds its object lock
// through a device set (an in-place mic switch, a reference re-open), and the audio
// service can be slow while a device arrives or leaves, so neither may stall the Qt thread.
// A "device" that reads back NULL means "the default was requested": which endpoint that
// resolved to is the matching default in the same line, as of now.
void PublishPipeline::logAudioDevicesAsync(const QString &why)
{
    if (!m_pipeline) return;
    struct Ctx {
        QByteArray why;
        GstElement *mic = nullptr;
        GstElement *ref = nullptr;
    };
    auto *ctx = new Ctx;
    ctx->why = why.toUtf8();
    ctx->mic = gst_bin_get_by_name(GST_BIN(m_pipeline), "pub-audiosrc");   // a ref, or null
    {
        QMutexLocker farLk(&m_farPeerMutex);
        if (m_farSrc) ctx->ref = static_cast<GstElement *>(gst_object_ref(m_farSrc));
    }
    gst_element_call_async(m_pipeline,
        [](GstElement *, gpointer user) {
            const Ctx &c = *static_cast<Ctx *>(user);
            auto describe = [](GstElement *e) -> QString {
                if (!e) return QStringLiteral("none");
                GstElementFactory *f = gst_element_get_factory(e);
                QString out = f ? QString::fromUtf8(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)))
                                : QStringLiteral("?");
                GObjectClass *k = G_OBJECT_GET_CLASS(e);
                if (GParamSpec *lp = g_object_class_find_property(k, "loopback");
                    lp && lp->value_type == G_TYPE_BOOLEAN) {
                    gboolean loop = FALSE;
                    g_object_get(e, "loopback", &loop, nullptr);
                    if (loop) out += QStringLiteral("(loopback)");
                }
                GParamSpec *dp = g_object_class_find_property(k, "device");
                if (!dp || dp->value_type != G_TYPE_STRING) return out + QStringLiteral(" device=n/a");
                gchar *dev = nullptr;
                g_object_get(e, "device", &dev, nullptr);
                if (!dev || !*dev) {
                    g_free(dev);
                    return out + QStringLiteral(" device=<default>");
                }
                const QByteArray id(dev);
                g_free(dev);
                const QString name = talq::audioEndpointFriendlyName(id, false);
                return out + QStringLiteral(" device=") + QString::fromUtf8(id)
                       + (name.isEmpty() ? QString() : QStringLiteral(" \"%1\"").arg(name));
            };
            const QString mic = describe(c.mic);
            const QString ref = describe(c.ref);
            qInfo().noquote().nospace() << "[AUDDEV] " << QString::fromUtf8(c.why) << ": mic=" << mic
                                        << " | ref=" << ref
                                        << " | defaults " << talq::describeDefaultAudioEndpoints();
        },
        ctx,
        [](gpointer user) {
            auto *c = static_cast<Ctx *>(user);
            if (c->mic) gst_object_unref(c->mic);
            if (c->ref) gst_object_unref(c->ref);
            delete c;
        });
}

void PublishPipeline::reopenFarRefSource(bool deviceSwitch)
{
    // What is established and what is not. GStreamer 1.28.1's wasapi2src has no default-device
    // handling of its own (the ring buffer waits on its event handles with INFINITE, an empty
    // read is a quiet no-op, and gstreamer#5347 is open), and the only thing that re-resolves
    // the default render endpoint is a fresh Open, i.e. NULL -> PLAYING (a READY bounce reuses
    // the old context). NOT established: whether Windows re-routes a loopback client on a
    // default change (Microsoft's pages are silent) or what exactly stopped on the incident
    // machine. Measured on the build box: cycling pub-aec-ref in a live two-source pipeline
    // resumes its buffers and the pipeline clock does not jump -- on a HEALTHY source; no
    // real default-device change has been made to it yet. The field log decides.
    //
    // ONLY the source is cycled. webrtcdsp took the probe (talq-aec-probe) by name once and
    // holds it, so a rebuilt tail with a new probe would be invisible to the running DSP.
    //
    // The same cycle moves the reference to another output endpoint (retargetFarEndOutputDevice):
    // the device is set while the source is stopped, so the Open activates the new endpoint.
    GstElement *src = nullptr;
    {
        QMutexLocker farLk(&m_farPeerMutex);
        src = m_farSrc;
    }
    m_farRefRetargetPending = false;   // every dispatch carries the newest m_farOutputDeviceId
    if (!src) return;
    m_farRefSilence.reset();           // a re-opened reference starts a new silence episode
    if (!deviceSwitch) ++m_farRefReopens;   // "RECOVERED after N re-open(s)" counts the watchdog's only
    m_farRefCell->inFlightSinceMs.store(m_farRefClock.elapsed(), std::memory_order_relaxed);
    m_farRefCell->inFlight.store(true, std::memory_order_release);
    // Same idiom as reArmCameraSource: GStreamer's pool thread, so a wedged wasapi2 context
    // does not park the Qt main thread for the whole Open, and a callback that never touches
    // `this`. It holds its own copy of the cell, which cleanup() clears: between its state
    // changes it checks that, so a teardown that overtakes it leaves the source in NULL
    // rather than resurrecting a capture session inside a bin that is being disposed.
    //
    // The element is LOCKED for the duration (and left locked, in NULL, if the Open fails).
    // enableCamera() calls set_state(m_pipeline, PLAYING), which still visits every child; a
    // child at NULL would have its wasapi2 Open run there, on the Qt main thread -- exactly
    // what this thread exists to avoid. A locked child is skipped by bin-wide changes. The
    // main thread can still wait for the element's state lock while this thread holds it;
    // that residual is one state change long, not an Open on the UI thread.
    //
    // The AEC align cell rides along the same way: a re-open re-draws the reference's
    // timeline, so the callback tells the controller (epoch) and asks for the shift back at 0.
    struct ReopenCtx {
        std::shared_ptr<FarRefCell> farCell;   // not "far": windows.h defines that as an empty macro
        std::shared_ptr<AecAlignCell> align;   // null when the controller is not built
        QByteArray device;                     // endpoint to loop back; empty = the default render endpoint
        bool deviceSwitch;
    };
    auto *cell = new ReopenCtx{ m_farRefCell, m_align, m_farOutputDeviceId.toUtf8(), deviceSwitch };
    if (cell->align) cell->align->reopenInFlight.store(true, std::memory_order_release);
    gst_element_call_async(src,
        [](GstElement *el, gpointer user) {
            ReopenCtx &ctx = *static_cast<ReopenCtx *>(user);
            FarRefCell &c = *ctx.farCell;
            if (!c.alive.load()) return;                               // torn down before we ran
            gst_element_set_locked_state(el, TRUE);
            gst_element_set_state(el, GST_STATE_NULL);                 // Close: drops the old wasapi2 context
            if (!c.alive.load()) return;                               // torn down while closing: stays NULL (and locked)
            // Set while stopped, so the Open below activates it. Always set, NULL for the
            // default: leaving the property alone would keep the previous endpoint. On a
            // watchdog re-open it is the unchanged id, which changes nothing.
            g_object_set(el, "device", ctx.device.isEmpty() ? nullptr : ctx.device.constData(), nullptr);
            const GstStateChangeReturn r =
                gst_element_set_state(el, GST_STATE_PLAYING);          // Open: activates that endpoint (empty: the CURRENT default)
            c.testBlackout.store(false);                               // the simulated stall ends when the re-open RETURNS
            if (!c.alive.load()) {                                     // lost the race: leave no capture behind
                gst_element_set_state(el, GST_STATE_NULL);
                return;
            }
            if (r == GST_STATE_CHANGE_FAILURE) {
                gst_element_set_state(el, GST_STATE_NULL);             // stopped and locked: nothing retries the Open on the UI thread
                qWarning() << "PublishPipeline: AEC reference re-open FAILED — pub-aec-ref would not go PLAYING; left stopped";
                return;
            }
            gst_element_set_locked_state(el, FALSE);
            if (!c.alive.load()) {                                     // teardown ran while it was locked: the bin skipped it
                gst_element_set_state(el, GST_STATE_NULL);
                return;
            }
            if (ctx.align) {
                // The new timeline may sit anywhere relative to the old one, so a shift measured
                // on the old one is void: back to 0 at the next buffer (a forced shift is a
                // constant and stays), a raise still waiting for its quiet buffer is cancelled
                // too, and the worker forgets its lock when it sees the epoch. The flag goes up BEFORE
                // the bump (release; the worker reads the epoch with acquire, then the flag): it tells
                // watchEpoch() that this bump re-anchored the reference labels, so no drift correction
                // survives it -- even when an in-place mic switch bumped the epoch in the same tick.
                ctx.align->refReopened.store(true, std::memory_order_release);
                if (!ctx.align->forced && alignHasShiftToUndo(*ctx.align))
                    alignRequestShift(*ctx.align, 0, true);
                ctx.align->epoch.fetch_add(1, std::memory_order_release);
            }
            qInfo() << (ctx.deviceSwitch ? "PublishPipeline: AEC reference source re-opened on the new output device (NULL -> PLAYING)"
                                         : "PublishPipeline: AEC reference source re-opened (NULL -> PLAYING)");
        },
        cell,
        [](gpointer user) {
            auto *held = static_cast<ReopenCtx *>(user);
            held->farCell->inFlight.store(false, std::memory_order_release);  // also covers every early return above
            if (held->align) held->align->reopenInFlight.store(false, std::memory_order_release);
            delete held;
        });
}

// ---- TALQ_AEC_DUMP_DIR=<dir> (diagnosis aid, OFF unless set) -------------------------------
// Writes what flows past a pinned 48 kHz / S16LE / mono caps filter as raw PCM plus a sidecar
// of "<buffer PTS in ns> <bytes>" lines, one pair per tag and pipeline instance. Attached to
// the mic leg (pub-aec-caps) and the loopback reference (pub-far-caps), the two files let
// scripts/aec-lead.py cross-correlate them OFFLINE: when the echo shows up in the mic against
// where the reference sits on its own timeline. That, with the probe's logged L and delay, is
// the reference's lead over the echo - the one number nobody has measured, and the thing
// AEC3 needs to be non-negative. Streaming-thread cost: one fwrite per 10 ms buffer.
namespace {
struct AecDumpFiles {
    FILE *raw = nullptr;
    FILE *idx = nullptr;
    int   n   = 0;
    ~AecDumpFiles() { if (raw) std::fclose(raw); if (idx) std::fclose(idx); }
};
}

static void attachAecDump(GstElement *capsFilter, const char *tag, int buildId)
{
    const QByteArray dir = qgetenv("TALQ_AEC_DUMP_DIR");
    if (dir.isEmpty() || !capsFilter) return;
    QDir().mkpath(QString::fromLocal8Bit(dir));
    // buildId is unique per start() iteration, so a publisher rebuild never appends to an older
    // pair AND a build's ref-N and mic-N share N (they used to take two different counts).
    const QByteArray stem = dir + "/" + tag + "-" + QByteArray::number(buildId);
    auto *f = new AecDumpFiles;
    f->raw = std::fopen((stem + ".raw").constData(), "wb");
    f->idx = std::fopen((stem + ".idx").constData(), "w");
    GstPad *pad = gst_element_get_static_pad(capsFilter, "src");
    if (!f->raw || !f->idx || !pad) {
        qWarning() << "PublishPipeline: AEC dump could not start for" << tag << "in" << dir;
        delete f;
        if (pad) gst_object_unref(pad);
        return;
    }
    std::fprintf(f->idx, "# pts_ns bytes ; %s.raw is 48000 Hz S16LE mono\n", stem.constData());
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad *, GstPadProbeInfo *info, gpointer user) -> GstPadProbeReturn {
            auto *f = static_cast<AecDumpFiles *>(user);
            GstBuffer *b = gst_pad_probe_info_get_buffer(info);
            GstMapInfo m;
            if (!b || !gst_buffer_map(b, &m, GST_MAP_READ)) return GST_PAD_PROBE_OK;
            std::fwrite(m.data, 1, m.size, f->raw);
            std::fprintf(f->idx, "%lld %zu\n",
                         GST_BUFFER_PTS_IS_VALID(b) ? static_cast<long long>(GST_BUFFER_PTS(b)) : -1LL,
                         static_cast<size_t>(m.size));
            gst_buffer_unmap(b, &m);
            if ((++f->n % 100) == 0) { std::fflush(f->raw); std::fflush(f->idx); }  // survives a hard exit
            return GST_PAD_PROBE_OK;
        },
        f, [](gpointer user) { delete static_cast<AecDumpFiles *>(user); });
    gst_object_unref(pad);
    qInfo().nospace() << "PublishPipeline: AEC dump '" << tag << "' -> " << stem.constData() << ".raw / .idx";
}

// ---- AEC align: the taps, the worker, arm and stop ------------------------------------------------
// Estimator: AecDelayEstimator.h. Decisions: AecLeadPolicy.h. Shared state: AecAlignCell.
//
// Threads. The reference and microphone streaming threads each run one pad probe that only
// writes atomics and its own ring: no lock but the ring's, no logging, and no allocation except
// the writable-buffer copy of a shifted reference buffer (and the one-time legacy query below).
// ONE worker (500 ms ticks, below-normal priority) reads them, runs the estimator and the
// policy, requests shifts and prints every line. It never touches a GstElement.
namespace {

// Stream and segment bookkeeping for one pad (streaming thread only).
struct AlignPadTrack {
    GstSegment seg;
    bool haveSeg = false;
    bool sawStream = false;
    AlignPadTrack() { gst_segment_init(&seg, GST_FORMAT_TIME); }

    // True when the pad's stream or segment CHANGED. The first of each is not a change: the
    // rings are empty then, and a reset at start-up would only discard nothing.
    bool onEvent(GstEvent *ev, qint64 &segStartNs)
    {
        switch (GST_EVENT_TYPE(ev)) {
        case GST_EVENT_STREAM_START: {
            const bool changed = sawStream;   // a source that restarts announces a new stream
            sawStream = true;
            return changed;
        }
        case GST_EVENT_SEGMENT: {
            const GstSegment *s = nullptr;
            gst_event_parse_segment(ev, &s);
            if (!s || s->format != GST_FORMAT_TIME) return false;
            const bool changed = haveSeg && (s->start != seg.start || s->stop != seg.stop || s->time != seg.time
                                             || s->base != seg.base || s->rate != seg.rate);
            gst_segment_copy_into(s, &seg);
            haveSeg = true;
            segStartNs = static_cast<qint64>(seg.start);
            return changed;
        }
        default:
            return false;
        }
    }
    // Running time (ns) of a buffer timestamp; -1 when it has none or lies outside the segment.
    qint64 runningTimeNs(GstClockTime pts) const
    {
        if (!GST_CLOCK_TIME_IS_VALID(pts)) return -1;
        const guint64 rt = gst_segment_to_running_time(&seg, GST_FORMAT_TIME, pts);
        return GST_CLOCK_TIME_IS_VALID(rt) ? static_cast<qint64>(rt) : -1;
    }
};

// Move a buffer's PTS EARLIER by shiftNs (later when negative), clamped at 0. Writable in place:
// this branch is reference-only (fakesink), so no other consumer sees these timestamps.
void alignShiftPts(GstPadProbeInfo *info, qint64 shiftNs)
{
    GstBuffer *b = gst_pad_probe_info_get_buffer(info);
    if (!b || !GST_BUFFER_PTS_IS_VALID(b)) return;
    if (!(b = gst_buffer_make_writable(b))) return;
    const GstClockTime pts = GST_BUFFER_PTS(b);
    if (shiftNs >= 0)
        GST_BUFFER_PTS(b) = pts > static_cast<GstClockTime>(shiftNs) ? pts - static_cast<GstClockTime>(shiftNs) : 0;
    else
        GST_BUFFER_PTS(b) = pts + static_cast<GstClockTime>(-shiftNs);
    GST_PAD_PROBE_INFO_DATA(info) = b;
}

// ---- the reference tap (pub-far-caps src) ----
struct FarRefTap {
    std::shared_ptr<AlignCell> cell;   // null: no controller, only the legacy loopback-comp shift
    AlignPadTrack pad;                 // streaming thread from here on
    GstElement *pipeline = nullptr;    // borrowed; the probe never outlives the pipeline
    bool queryPending = false;         // controller + loopback-comp without a usable SHIFT_MS: ask until the answer comes
    GstClockTime lat = 0;              // legacy: the constant shift, ns
    bool known = false;
    bool envWarned = false;            // the out-of-range SHIFT_MS warning is printed once, not per retry
    bool first = true;
    double frameSumSq = 0.0;           // the 20 ms activity frame being filled
    int    frameN = 0;
};

// The first-buffer shift of TALQ_AEC_REF=loopback-comp, as it was before the controller existed.
// Latency is only meaningful once the pipeline is PAUSED/PLAYING, so it is queried lazily and
// cached; TALQ_AEC_REF_SHIFT_MS overrides the query entirely.
//
// Asking the pipeline was the original design and it FAILED SILENTLY: the query succeeded and
// returned under 1 ms, so the compensation subtracted nothing and the hypothesis went untested
// while looking like it had been tried. The true render-to-capture offset is not something this
// pipeline knows (the loopback source is a wasapi2src we do not own), hence the explicit value.
void resolveLegacyCompShift(FarRefTap *fc)
{
    if (qEnvironmentVariableIsSet("TALQ_AEC_REF_SHIFT_MS")) {
        bool ok = false;
        const int ms = qEnvironmentVariable("TALQ_AEC_REF_SHIFT_MS").toInt(&ok);
        if (ok && ms >= 0 && ms <= 500) {
            fc->lat   = static_cast<GstClockTime>(ms) * GST_MSECOND;
            fc->known = true;
            qInfo() << "PublishPipeline: AEC ref shift FORCED to" << ms
                    << "ms (TALQ_AEC_REF_SHIFT_MS) - pipeline latency query bypassed";
        } else if (!fc->envWarned) {
            fc->envWarned = true;
            qWarning() << "PublishPipeline: ignoring out-of-range "
                          "TALQ_AEC_REF_SHIFT_MS" << qgetenv("TALQ_AEC_REF_SHIFT_MS")
                       << "- expected 0..500";
        }
    }
    GstQuery *q = fc->known ? nullptr : gst_query_new_latency();
    if (q && gst_element_query(fc->pipeline, q)) {
        gboolean live = FALSE;
        GstClockTime mn = 0, mx = 0;
        gst_query_parse_latency(q, &live, &mn, &mx);
        fc->lat = GST_CLOCK_TIME_IS_VALID(mn) ? mn : 0;
        fc->known = true;
        qInfo() << "PublishPipeline: AEC ref loopback-comp - "
                   "shifting far-end PTS earlier by"
                << (fc->lat / GST_MSECOND) << "ms";
    }
    if (q) gst_query_unref(q);   // null when the env override won
}

GstPadProbeReturn farRefProbe(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    auto *t = static_cast<FarRefTap *>(user);
    if (!t->cell) {   // legacy loopback-comp, no controller: a constant shift, nothing else
        if (!t->known) resolveLegacyCompShift(t);
        if (t->known && t->lat > 0) alignShiftPts(info, static_cast<qint64>(t->lat));
        return GST_PAD_PROBE_OK;
    }
    AlignCell &c = *t->cell;
    if (c.inert.load(std::memory_order_relaxed)) return GST_PAD_PROBE_OK;

    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
        if (GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info)) {
            qint64 start = AlignCell::kUnknown;
            if (t->pad.onEvent(ev, start)) c.segEpoch.fetch_add(1, std::memory_order_release);
            if (start != AlignCell::kUnknown) c.refSegStartNs.store(start, std::memory_order_relaxed);
        }
        return GST_PAD_PROBE_OK;
    }
    GstBuffer *b = gst_pad_probe_info_get_buffer(info);
    if (!b) return GST_PAD_PROBE_OK;
    const qint64 now = alignNowMs();

    if (t->queryPending) {   // legacy loopback-comp without a usable SHIFT_MS: the shift is the pipeline's latency
        resolveLegacyCompShift(t);
        if (t->known) {   // as the legacy probe did, an unanswered query is asked again on the next buffer
            t->queryPending = false;
            if (t->lat > 0) c.shiftNs.store(static_cast<qint64>(t->lat), std::memory_order_relaxed);
        }
    }
    if (!t->first && GST_BUFFER_FLAG_IS_SET(b, GST_BUFFER_FLAG_DISCONT))
        c.discontCount.fetch_add(1, std::memory_order_relaxed);   // counted only: the loopback can DISCONT after a gap
    t->first = false;

    // 2. + 3. + 4.: the RAW label. Running time, into the ring, activity counters, newest end.
    qint64 rtEnd = -1, durNs = 0;
    bool quiet = false;
    GstMapInfo m;
    if (gst_buffer_map(b, &m, GST_MAP_READ)) {
        const auto *s = reinterpret_cast<const int16_t *>(m.data);
        const int n = static_cast<int>(m.size / sizeof(int16_t));
        const qint64 rt = t->pad.runningTimeNs(GST_BUFFER_PTS(b));
        c.refRing.push(s, n, rt);
        durNs = static_cast<qint64>(n) * 1000000000LL / 48000;
        if (rt >= 0) rtEnd = rt + durNs;
        // 20 ms frames above -55 dBFS feed the "was the far end talking" gate; this buffer's
        // own level (-60 dBFS) tells the pending-shift logic when the reference is quiet.
        constexpr double kFrameThr2 = 3.1623e-6;   // (-55 dBFS)^2
        double bufSq = 0.0;
        qint64 frames = 0, active = 0;
        for (int i = 0; i < n; ++i) {
            const double v = s[i] * (1.0 / 32768.0);
            const double q = v * v;
            bufSq += q;
            t->frameSumSq += q;
            if (++t->frameN == 960) {
                ++frames;
                if (t->frameSumSq / 960.0 > kFrameThr2) ++active;
                t->frameSumSq = 0.0;
                t->frameN = 0;
            }
        }
        quiet = n > 0 && bufSq / n < 1.0e-6;   // below -60 dBFS
        if (frames) {
            c.refFrames.fetch_add(frames, std::memory_order_relaxed);
            c.refActiveFrames.fetch_add(active, std::memory_order_relaxed);
        }
        gst_buffer_unmap(b, &m);
    }
    if (rtEnd >= 0) c.refEndRawRtNs.store(rtEnd, std::memory_order_relaxed);

    // 5. The shift. A pending change is applied at the first quiet buffer, after 4 s, or at once
    // when urgent (a back-off, a reset): the plugin's reaction to a label step is its own
    // business, and stepping while the reference is silent hides it.
    const quint64 word = c.pendingReq.load(std::memory_order_acquire);
    if (word != 0) {
        const talq::AlignRequest rq = talq::alignUnpackRequest(word);
        int how = 0;
        if (rq.urgent) how = 3;
        else if (quiet) how = 1;
        else if (now - rq.sinceMs >= 4000) how = 2;
        if (how) {
            quint64 expected = word;
            // A request that was replaced since we read it keeps its own turn.
            if (c.pendingReq.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
                c.appliedFromNs.store(c.shiftNs.load(std::memory_order_relaxed), std::memory_order_relaxed);
                c.shiftNs.store(rq.shiftNs, std::memory_order_relaxed);
                c.appliedHow.store(how, std::memory_order_relaxed);
                c.appliedAtMonoMs.store(now, std::memory_order_relaxed);
                c.appliedSeq.fetch_add(1, std::memory_order_release);
            }
        }
    }
    const qint64 S = c.shiftNs.load(std::memory_order_relaxed);
    if (S != 0) alignShiftPts(info, S);   // S == 0: the buffer is never touched

    // 6. Where the reference now ends on the timeline the plugin sees, and that it is alive.
    if (rtEnd >= 0) c.refEndShiftedRtNs.store(std::max(rtEnd - S, durNs), std::memory_order_relaxed);
    c.refLastArrivalMonoMs.store(now, std::memory_order_relaxed);
    return GST_PAD_PROBE_OK;
}

// TALQ_TEST_REF_LABEL_SKEW_MS=<n>[,AT_MS=<t>][,BACK_MS=<u>] (test only, unset in production):
// add n ms to the SOURCE label from t ms after the first buffer (to the end, or until u ms).
// Installed BEFORE the dump and the tap, so both see what the "source" delivered; it manufactures
// the bad state on a machine that does not have it, including a flip in mid-call.
struct RefSkewTap {
    qint64 skewNs = 0, atMs = 0, backMs = -1;
    qint64 firstMs = -1;
};

GstPadProbeReturn refSkewProbe(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    auto *k = static_cast<RefSkewTap *>(user);
    const qint64 now = alignNowMs();
    if (k->firstMs < 0) k->firstMs = now;
    const qint64 el = now - k->firstMs;
    if (el < k->atMs || (k->backMs >= 0 && el >= k->backMs)) return GST_PAD_PROBE_OK;
    alignShiftPts(info, -k->skewNs);   // a positive skew makes the reference LATE
    return GST_PAD_PROBE_OK;
}

// ---- the microphone tap (pub-aec-caps src, beside the PreDspCell probe) ----
struct MicTap {
    std::shared_ptr<AlignCell> cell;
    AlignPadTrack pad;
    talq::HeadroomMin hm;              // streaming thread only; published through the cell
    int seenEpoch = 0;
};

GstPadProbeReturn micAlignProbe(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    auto *t = static_cast<MicTap *>(user);
    AlignCell &c = *t->cell;
    if (c.inert.load(std::memory_order_relaxed)) return GST_PAD_PROBE_OK;

    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
        if (GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info)) {
            qint64 start = AlignCell::kUnknown;
            if (t->pad.onEvent(ev, start)) c.segEpoch.fetch_add(1, std::memory_order_release);
            if (start != AlignCell::kUnknown) c.micSegStartNs.store(start, std::memory_order_relaxed);
        }
        return GST_PAD_PROBE_OK;
    }
    GstBuffer *b = gst_pad_probe_info_get_buffer(info);
    if (!b) return GST_PAD_PROBE_OK;
    const qint64 now = alignNowMs();
    const qint64 rt = t->pad.runningTimeNs(GST_BUFFER_PTS(b));

    GstMapInfo m;
    if (gst_buffer_map(b, &m, GST_MAP_READ)) {
        const auto *s = reinterpret_cast<const int16_t *>(m.data);
        const int n = static_cast<int>(m.size / sizeof(int16_t));
        c.micRing.push(s, n, rt);
        bool allZero = n > 0;
        for (int i = 0; i < n && allZero; ++i) allZero = s[i] == 0;
        if (allZero) c.micSilentBuffers.fetch_add(1, std::memory_order_relaxed);   // an OS-level mute or a dead mic
        gst_buffer_unmap(b, &m);
    }

    // Headroom m of this microphone frame: how much further the reference's labels could move
    // before the data they label would have to exist already. Not updated while L is unknown
    // (the formula needs it) or while the reference has not delivered for 200 ms (its newest
    // end is then old, and "no headroom" would be a statement about a dead source).
    const int ep = c.epoch.load(std::memory_order_acquire) + c.segEpoch.load(std::memory_order_acquire);
    if (ep != t->seenEpoch) {   // the timeline was re-drawn: what the old one measured is void
        t->seenEpoch = ep;
        t->hm.clear();
    }
    const qint64 L = c.latencyNs.load(std::memory_order_acquire);   // published after the delay it goes with
    const qint64 refEnd = c.refEndShiftedRtNs.load(std::memory_order_relaxed);
    const qint64 arrived = c.refLastArrivalMonoMs.load(std::memory_order_relaxed);
    if (L >= 0 && rt >= 0 && refEnd != AlignCell::kUnknown && arrived != 0 && now - arrived <= 200)
        t->hm.push(now, talq::alignHeadroomMs(refEnd, rt, c.delayMs.load(std::memory_order_relaxed),
                                              static_cast<double>(L) / 1.0e6));
    double v = 0.0;
    c.mMin1sNs.store(t->hm.min1s(now, v) ? static_cast<qint64>(std::llround(v * 1.0e6)) : AlignCell::kUnknown,
                     std::memory_order_relaxed);
    c.mMin10sNs.store(t->hm.min10s(now, v) ? static_cast<qint64>(std::llround(v * 1.0e6)) : AlignCell::kUnknown,
                      std::memory_order_relaxed);
    return GST_PAD_PROBE_OK;
}

// The plugin's own figure for "how far upstream of the probe is the source", computed the way its
// LATENCY handler computes it: the same query on the probe's own src pad (the pad this is called
// with), the minimum latency TRUNCATED to whole ms, and 0 when the query fails or the minimum is
// invalid. Mirroring it exactly keeps lead = D + S - L + delay on the figure the plugin pairs
// with. Clamped by alignClampDelayMs; `measured` false when the query got no usable answer.
void alignMeasureProbeDelay(AlignCell &c, GstPad *probeSrcPad)
{
    bool measured = false;
    double ms = 0.0;
    if (GstQuery *q = gst_query_new_latency()) {
        if (gst_pad_query(probeSrcPad, q)) {
            GstClockTime mn = GST_CLOCK_TIME_NONE;
            gst_query_parse_latency(q, nullptr, &mn, nullptr);
            if (GST_CLOCK_TIME_IS_VALID(mn)) {
                measured = true;
                ms = static_cast<double>(mn / GST_MSECOND);
            }
        }
        gst_query_unref(q);
    }
    c.delayMs.store(static_cast<int>(talq::alignClampDelayMs(c.params, measured, ms)), std::memory_order_relaxed);
    c.delayMeasured.store(measured, std::memory_order_relaxed);
}

// ---- the worker ----
QString f0(double v) { return QString::number(v, 'f', 0); }
QString f1(double v) { return QString::number(v, 'f', 1); }
// z and psr: whole numbers when large, one or two decimals near the gates (z=88, psr=21; z=4.1, psr=1.05).
QString fz(double v) { return v >= 10.0 ? f0(v) : f1(v); }
QString fpsr(double v) { return v >= 10.0 ? f0(v) : QString::number(v, 'f', 2); }

void alignLog(const QString &msg) { qInfo().noquote() << "PublishPipeline: AEC align" << msg; }

struct AlignWorker {
    AlignCell &c;
    talq::EstimatorScratch scratch;          // ~1.3 MB, allocated on the first estimate
    talq::OffsetTracker tracker;
    talq::OffsetEstimate last;
    bool haveEst = false;
    int periodTicks = 4, ticksSince = 0;     // estimator every 4th tick (2 s); doubled while a run is slow
    int seenEpoch = 0, seenSegEpoch = 0;
    qint64 seenApplied = 0;
    qint64 lastChangeMs = -1;                // -1 = never this build / epoch
    talq::AlignGuard guardState;             // the guard's streak, rate limit and ceiling (one timeline, one lock)
    talq::DriftKeeper drift;                 // the drift rule's buckets and baseline (one timeline)
    talq::MarginWarn marginWarn;             // "the reference no longer arrives in time" (once per timeline)
    double lastDriftWould = std::numeric_limits<double>::quiet_NaN();
    qint64 lastDriftWouldLogMs = 0;
    talq::DriftHold lastDriftHold = talq::DriftHold::None;
    qint64 lastDriftHoldLogMs = 0;
    double driftTotalMs = 0.0;               // the drift rule's correction applied in this timeline (kept across a mic switch)
    struct Note {                            // what the worker asked for, until the probe applies it
        bool valid = false;
        enum Kind { Controller, Backoff, Reset, Drift } kind = Controller;
        double dMs = 0, lMs = 0, delayMs = 0, leadBefore = 0, leadAfter = 0, m10sMs = 0, m1sMs = 0;
        double slideMs = 0, sinceS = 0, ppm = 0, baseShiftMs = 0, stepMs = 0;   // Drift
        double reqFromMs = 0, reqToMs = 0;                                      // Drift: S when asked, S asked for
        bool step = false;                                                      // Drift: a step given back
        qint64 setMs = 0;
        QString why;
    } note;
    talq::AlignHold lastHold = talq::AlignHold::None;
    qint64 lastHoldLogMs = 0;
    double lastWould = std::numeric_limits<double>::quiet_NaN();
    qint64 lastWouldLogMs = 0;
    qint64 nextSummaryMs = 0, sum0Frames = 0, sum0Active = 0;
    double maxEstMs = 0.0;
    bool armedLogged = false, forcedLogged = false;
    qint64 loggedRefSeg = AlignCell::kUnknown, loggedMicSeg = AlignCell::kUnknown;

    explicit AlignWorker(AlignCell &cell) : c(cell) {}

    talq::AlignParams params() const
    {
        talq::AlignParams p = c.params;
        p.mode = static_cast<talq::AlignMode>(c.mode.load(std::memory_order_relaxed));
        return p;
    }
    double shiftMs() const { return static_cast<double>(c.shiftNs.load(std::memory_order_relaxed)) / 1.0e6; }
    bool latency(double &l) const
    {
        const qint64 v = c.latencyNs.load(std::memory_order_acquire);
        if (v < 0) return false;
        l = static_cast<double>(v) / 1.0e6;
        return true;
    }
    bool headroom(double &m1, double &m10) const
    {
        const qint64 a = c.mMin1sNs.load(std::memory_order_relaxed), b = c.mMin10sNs.load(std::memory_order_relaxed);
        if (a == AlignCell::kUnknown || b == AlignCell::kUnknown) return false;
        m1 = static_cast<double>(a) / 1.0e6;
        m10 = static_cast<double>(b) / 1.0e6;
        return true;
    }
    QString lText() const { double l; return latency(l) ? QString::number(l, 'g', 5) : QStringLiteral("unknown"); }

    void tick()
    {
        const qint64 now = alignNowMs();
        if (!armedLogged) {
            armedLogged = true;
            nextSummaryMs = now + 10000;
            sum0Frames = c.refFrames.load();
            sum0Active = c.refActiveFrames.load();
            logArmed();
        }
        if (c.forced && !forcedLogged && c.shiftNs.load(std::memory_order_relaxed) != 0) {
            forcedLogged = true;
            alignLog(QStringLiteral("FORCED shift=%1 ms (constant from the first buffer; the controller only observes)").arg(f0(shiftMs())));
        }
        watchEpoch(now);
        watchApplied(now);
        runGuard(now);
        runDrift(now);
        if (++ticksSince >= periodTicks) {
            ticksSince = 0;
            // Not while the reference is being re-opened or the microphone switched in place:
            // either way the rings may straddle two devices until the epoch reset.
            // Nor when the timeline moved after watchEpoch() read it above: the rings were not
            // reset for that move, and the next tick's watchEpoch() will reset them. Both ends bump
            // the epoch and only then clear their flag (release), so a flag read clear here
            // (acquire) makes that bump visible to the epoch read after it. The epoch must be read
            // LAST: read before the flags, a bump plus clear between the two would slip through.
            // A segment change voids the timeline the same way (watchEpoch), so it is checked too.
            if (!c.reopenInFlight.load(std::memory_order_acquire)
                && !c.micSwitchInFlight.load(std::memory_order_acquire)
                && c.epoch.load(std::memory_order_acquire) == seenEpoch
                && c.segEpoch.load(std::memory_order_acquire) == seenSegEpoch) estimate(now);
        }
        logSegments();
        if (now >= nextSummaryMs) summary(now);
    }

    void logArmed()
    {
        const talq::AlignParams p = params();
        const QString forced = c.forcedArgMs >= 0 ? QString::number(c.forcedArgMs)
                             : c.forcedArgMs == -2 ? QStringLiteral("query") : QStringLiteral("none");
        alignLog(QStringLiteral("armed mode=%1 forced=%2 target=%3 lowEdge=%4 maxShift=%5 neg=%6 L=%7 delay=%8(%9) "
                                "refActualBuf=%10 micActualBuf=%11 refActualLat=%12 micActualLat=%13 clockOwner=%14 build=%15 highEdge=%16")
                     .arg(QLatin1String(talq::alignModeName(p.mode)), forced, QString::number(p.targetMs, 'g', 5),
                          QString::number(p.lowEdgeMs, 'g', 5), QString::number(p.maxShiftMs, 'g', 5),
                          p.allowNeg ? QStringLiteral("on") : QStringLiteral("off"), lText())
                     .arg(c.delayMs.load())
                     .arg(c.delayMeasured.load() ? QStringLiteral("measured") : QStringLiteral("assumed"))
                     .arg(c.refActualBufUs).arg(c.micActualBufUs).arg(c.refActualLatUs).arg(c.micActualLatUs)
                     .arg(c.clockOwner).arg(c.buildId).arg(p.leadHighMs, 0, 'g', 5));
    }

    // The probe applied a shift: say what it was and why.
    void watchApplied(qint64)
    {
        const qint64 seq = c.appliedSeq.load(std::memory_order_acquire);
        if (seq == seenApplied) return;
        seenApplied = seq;
        const double from = static_cast<double>(c.appliedFromNs.load(std::memory_order_relaxed)) / 1.0e6;
        const double to = shiftMs();
        const int how = c.appliedHow.load(std::memory_order_relaxed);
        const qint64 at = c.appliedAtMonoMs.load(std::memory_order_relaxed);
        const QString hn = how == 1 ? QStringLiteral("quiet") : how == 2 ? QStringLiteral("timeout") : QStringLiteral("urgent");
        QString detail;
        bool counts = true;   // starts the dwell clock
        if (note.valid && note.kind == Note::Controller) {
            detail = QStringLiteral("D=%1 L=%2 delay=%3 lead %4 -> %5 m10s=%6")
                         .arg(f1(note.dMs), f1(note.lMs), f0(note.delayMs), f1(note.leadBefore), f1(note.leadAfter), f0(note.m10sMs));
        } else if (note.valid && note.kind == Note::Backoff) {
            detail = QStringLiteral("backoff m1s=%1").arg(f0(note.m1sMs));
        } else if (note.valid && note.kind == Note::Drift && note.step) {
            detail = QStringLiteral("DRIFT step: the reference margin jumped %1 ms (as when the source re-syncs its labels), "
                                    "that much of the drift correction given back; baseline S=%2")
                         .arg(f0(note.stepMs), f0(note.baseShiftMs));
        } else if (note.valid && note.kind == Note::Drift) {
            // Not an echo measurement: a machine with no echo path shifts too. Saying so here keeps this
            // line apart from the controller's SHIFT, which on a headset machine is the known-limit case.
            detail = QStringLiteral("DRIFT clock, no echo lock needed: the reference margin slid %1 ms in %2 s = "
                                    "%3 ms/min (%4 ppm); correction in total %5 ms")
                         .arg(f0(note.slideMs), f0(note.sinceS), f1(note.ppm * 60.0e-3), f0(note.ppm),
                              f0(to - note.baseShiftMs));
        } else if (note.valid && note.kind == Note::Reset) {
            detail = QStringLiteral("reset %1").arg(note.why);
            counts = false;
        } else if (to == 0.0 && how == 3) {   // the reference re-open asked for it directly
            detail = QStringLiteral("reset ref-reopen");
            counts = false;
        }
        const double waited = note.valid ? static_cast<double>(at - note.setMs) / 1000.0 : 0.0;
        alignLog(QStringLiteral("SHIFT %1 -> %2 ms (%3%4applied=%5 after %6s)")
                     .arg(f0(from), f0(to), detail, detail.isEmpty() ? QString() : QStringLiteral(" "), hn, f1(waited)));
        if (counts) lastChangeMs = at;
        // The drift rule holds whatever state another actor chose: the controller's lead, the guard's
        // give-back. Its own corrections keep the baseline (the raw margin it reads does not move with S).
        if (counts && !(note.valid && note.kind == Note::Drift)) drift.rebase(to, at);
        if (note.valid && note.kind == Note::Drift) driftTotalMs += to - from;
        note.valid = false;
    }

    // The reference was re-opened, or a stream or segment changed: the old timeline is void.
    void watchEpoch(qint64 now)
    {
        const int ep = c.epoch.load(std::memory_order_acquire), sg = c.segEpoch.load(std::memory_order_acquire);
        if (ep == seenEpoch && sg == seenSegEpoch) return;
        // Both flags are taken whenever the epoch moved (no short-circuit: a flag left standing would
        // mislabel the NEXT bump). One tick can hold both bumps: a headset plugged in, or a settings
        // change, moves the input and the output device together.
        const bool epochMoved = ep != seenEpoch;
        const bool micSw = epochMoved && c.micSwitched.exchange(false, std::memory_order_acq_rel);
        const bool reopened = epochMoved && c.refReopened.exchange(false, std::memory_order_acq_rel);
        const QString why = micSw && reopened ? QStringLiteral("mic-switch+ref-reopen")
                          : micSw             ? QStringLiteral("mic-switch")
                          : epochMoved        ? QStringLiteral("ref-reopen")
                                              : QStringLiteral("segment");
        // A plain mic switch keeps the drift rule's correction (driftTotalMs, below), so the rule's
        // latest step must be counted in it first, or the urgent request below undoes it: 15-20 ms the
        // rule then holds as if made, the new baseline forms at the wrong S, and only the floor at +5
        // brings it back. Nothing else asks for a shift across a plain mic switch (the main thread no
        // longer asks for 0, and no re-open came with it), so an application the probe made since the
        // last tick is the worker's own request: watchApplied() logs it under its own reason and, for
        // a drift step, adds it to the total -- here, before the note is dropped and before the dwell
        // clock is cleared (left to the tick, it would credit the step to this reset). A drift request
        // still pending (non-urgent, up to 4 s) is counted from its note: the S it was asked at and the
        // S it asks for, right whether or not the probe takes it before the request below replaces it
        // (the probe clears the request before it bumps appliedSeq, so "not applied yet" cannot be
        // read off the cell). Not on a re-open: there an application may be the re-open's own 0, and
        // nothing is kept anyway; the tick's order (watchEpoch, then watchApplied) stays as it is, for
        // the "reset ref-reopen" attribution.
        if (micSw && !reopened) {
            watchApplied(now);
            if (note.valid && note.kind == Note::Drift) driftTotalMs += note.reqToMs - note.reqFromMs;
        }
        seenEpoch = ep;
        seenSegEpoch = sg;
        tracker.reset();
        c.refRing.reset();
        c.micRing.reset();
        haveEst = false;
        ticksSince = 0;
        lastChangeMs = -1;   // the dwell belongs to the old timeline
        lastHold = talq::AlignHold::None;
        lastWould = std::numeric_limits<double>::quiet_NaN();
        // ... and so does the guard's ceiling: it says how much data the OLD timeline had.
        const bool freed = guardState.reset(params(), now);
        // An in-place mic switch keeps the reference source, and with it the lag its labels built up
        // against the pipeline clock that the drift rule was correcting (only a re-open re-anchors
        // them, and a segment change is taken as a new timeline): so a mic switch puts THAT correction
        // back instead of 0. The controller's part still goes: the new microphone's echo path is
        // measured from nothing. A re-open inside the same tick wins: its labels are new, and a
        // correction kept on them would put the lead off by that much with nothing to notice it (the
        // new baseline forms at the wrong S, and MARGIN LOW stays quiet because the margin is high).
        // This is the ONLY request a mic switch gets (the main thread no longer asks for 0 first), so
        // the reference sees one label step, not two, and the SHIFT line carries this reason.
        if (!micSw || reopened) driftTotalMs = 0.0;
        const double keep = c.forced ? 0.0 : driftTotalMs;
        const qint64 keepNs = static_cast<qint64>(std::llround(keep * 1.0e6));
        note = Note{};        // a request still in flight belongs to the old timeline
        // Ask only when there is something to change: a request still pending (it was measured on the
        // old timeline, whatever it asks for) or a shift in effect other than the one to keep. A
        // request for the shift already in effect would only log "SHIFT -80 -> -80".
        if (!c.forced && (c.pendingReq.load(std::memory_order_acquire) != 0
                          || c.shiftNs.load(std::memory_order_relaxed) != keepNs)) {
            alignRequestShift(c, keepNs, true);
            note.valid = true;
            note.kind = Note::Reset;
            note.why = keep != 0.0 ? QStringLiteral("%1, drift correction %2 ms kept").arg(why, f0(keep)) : why;
            note.setMs = alignNowMs();
        }
        drift.reset();        // ... and the drift rule's baseline, re-formed on the new timeline
        if (keep != 0.0) drift.rebase(keep, now);   // holding the correction it keeps
        marginWarn.reset();
        lastDriftWould = std::numeric_limits<double>::quiet_NaN();
        lastDriftHold = talq::DriftHold::None;
        alignLog(QStringLiteral("RESET reason=%1%2").arg(why, freed ? QStringLiteral(" (back-off ceiling released)") : QString()));
    }

    // The guard, every tick: a shift that outruns the data is given back. It takes several
    // consecutive ticks of it (AlignGuard): one late reference buffer is not a shortage.
    void runGuard(qint64 now)
    {
        const talq::AlignParams p = params();
        if (p.mode != talq::AlignMode::On) return;
        const quint64 pend = c.pendingReq.load(std::memory_order_acquire);
        if (pend != 0 && talq::alignUnpackRequest(pend).urgent) return;   // a reset or back-off is already on its way
        double m1 = 0, m10 = 0, l = 0;
        const bool haveL = latency(l), haveM = headroom(m1, m10);
        const qint64 arrived = c.refLastArrivalMonoMs.load(std::memory_order_relaxed);
        talq::BackoffInput in;
        in.forced = c.forced;
        in.shiftMs = shiftMs();
        in.refFresh = arrived != 0 && now - arrived <= 200;
        in.latencyKnown = haveL;
        in.headroomKnown = haveM;
        in.m1sMs = m1;
        const talq::BackoffDecision b = guardState.tick(p, in, now);
        if (!b.act) return;
        const double deficit = p.marginMs - b.reduceMs;   // the persistent m1s the cut was sized from
        alignRequestShift(c, static_cast<qint64>(std::llround(b.newShiftMs * 1.0e6)), true);
        note = Note{};
        note.valid = true;
        note.kind = Note::Backoff;
        note.m1sMs = deficit;
        note.setMs = now;
        lastChangeMs = now;   // the next raise waits out the dwell too
        qWarning().noquote() << "PublishPipeline: AEC align BACKOFF shift" << f0(in.shiftMs) << "->" << f0(b.newShiftMs)
                             << "(m1s=" + f0(deficit) + " on" << p.backoffTicks << "ticks; ceiling " + f0(b.capLatchMs)
                                + " ms until a reset, a re-lock or " + f0(p.capLatchTtlS) + " s)";
    }

    // The drift rule, every tick (AecLeadPolicy.h, DriftKeeper): with no echo lock (or beside one, while
    // the controller is pinned at its lower clamp and the rule may still lower S), hold the reference's
    // margin where the timeline started against two clocks that drift apart. And the once-per-timeline
    // warning that the reference no longer arrives in time.
    void runDrift(qint64 now)
    {
        const talq::AlignParams p = params();
        if (p.mode == talq::AlignMode::Off || c.forced) return;
        // A timeline in flux is no reading: the same gates as estimate() (see tick()).
        if (c.reopenInFlight.load(std::memory_order_acquire) || c.micSwitchInFlight.load(std::memory_order_acquire)
            || c.epoch.load(std::memory_order_acquire) != seenEpoch
            || c.segEpoch.load(std::memory_order_acquire) != seenSegEpoch) return;
        const qint64 seq = c.appliedSeq.load(std::memory_order_acquire);
        const qint64 appliedAt = c.appliedAtMonoMs.load(std::memory_order_relaxed);
        const double S = shiftMs();
        double m1 = 0, m10 = 0, l = 0;
        const qint64 arrived = c.refLastArrivalMonoMs.load(std::memory_order_relaxed);
        const bool haveM = headroom(m1, m10) && latency(l) && arrived != 0 && now - arrived <= 200;

        if (marginWarn.tick(p, S, haveM, m1, m10, now)) {
            double rate = 0.0;
            const bool haveRate = drift.rateMsPerMin(now, rate);
            const QString rule = tracker.locked() && !talq::alignControllerPinnedLow(p, S)
                                     ? QStringLiteral("stands down, the estimator is locked")
                               : p.mode != talq::AlignMode::On ? QStringLiteral("observe only")
                               : !p.driftOn ? QStringLiteral("off (TALQ_AEC_ALIGN_DRIFT=0)")
                               : QStringLiteral("on");
            qWarning().noquote() << QStringLiteral("PublishPipeline: AEC align MARGIN LOW m1s=%1 m10s=%2 S=%3 for %4 s: the "
                                                   "loopback reference no longer arrives before the microphone needs it, so "
                                                   "echo cancellation is probably failing (%5drift rule %6; estimator %7)")
                                        .arg(f0(m1), f0(m10), f0(S), f0(p.warnHoldMs / 1000.0),
                                             haveRate ? QStringLiteral("margin drift %1 ms/min; ").arg(f1(rate)) : QString(),
                                             rule, QLatin1String(talq::trackStateName(tracker.state())));
        }

        // The margin on the raw labels (m1s + S): only once the 1 s minimum holds post-change samples
        // (1.5 s after a shift landed), and with no change landing while it was read.
        const bool settled = (appliedAt == 0 || now - appliedAt >= 1500) && c.appliedSeq.load(std::memory_order_acquire) == seq;
        if (haveM && settled) drift.push(p, now, m1 + S, S);
        if (c.pendingReq.load(std::memory_order_acquire) != 0) return;   // one change in flight at a time

        talq::DriftInput in;
        in.forced = c.forced;
        in.locked = tracker.locked();
        in.shiftMs = S;
        in.headroomKnown = haveM;
        in.m1sMs = m1;
        in.m10sMs = m10;
        in.capLatchMs = guardState.latchMs(p, now);
        in.nowMs = now;
        // Beside a lock the rule may not lower the controller's lead under its lower edge (decideDrift):
        // the lead the controller would compute, from the lock's D_raw, at the S in effect.
        double lNow = 0.0;
        in.leadKnown = in.locked && latency(lNow);
        if (in.leadKnown)
            in.leadMs = talq::alignLeadMs(tracker.lagMs(), S, lNow, static_cast<double>(c.delayMs.load(std::memory_order_relaxed)));
        const talq::DriftDecision d = talq::decideDrift(p, drift, in);
        const bool act = p.mode == talq::AlignMode::On && p.driftOn;
        if (d.step) {
            alignLog(QStringLiteral("DRIFT STEP the reference margin jumped %1 ms between two 10 s readings: no clock does "
                                    "that, so it is not chased%2")
                         .arg(f0(d.stepMs), d.set ? QStringLiteral("; it gives back drift correction: S %1 -> %2%3")
                                                        .arg(f0(S), f0(d.shiftMs), act ? QString() : QStringLiteral(" WOULD"))
                                          : d.hold == talq::DriftHold::Locked
                                              ? QStringLiteral("; the give-back would raise S beside the lock, which is "
                                                               "the controller's (it re-locks on the re-sync)")
                                              : QString()));
            if (d.set && act) {
                alignRequestShift(c, static_cast<qint64>(std::llround(d.shiftMs * 1.0e6)), false);
                note = Note{};
                note.valid = true;
                note.kind = Note::Drift;
                note.step = true;
                note.stepMs = d.stepMs;
                note.baseShiftMs = drift.baseShiftMs();
                note.reqFromMs = S;
                note.reqToMs = d.shiftMs;
                note.setMs = now;
            }
            drift.rebase(d.set && act ? d.shiftMs : S, now);
            return;
        }
        if (d.set) {
            if (act) {
                alignRequestShift(c, static_cast<qint64>(std::llround(d.shiftMs * 1.0e6)), false);
                note = Note{};
                note.valid = true;
                note.kind = Note::Drift;
                note.slideMs = d.slideMs;
                note.sinceS = d.sinceS;
                note.ppm = d.ppm;
                note.baseShiftMs = drift.baseShiftMs();
                note.reqFromMs = S;
                note.reqToMs = d.shiftMs;
                note.setMs = now;
                drift.noteCorrection(d.levelMs, now);
            } else if (talq::alignWouldLogDue(lastDriftWould, lastDriftWouldLogMs, d.shiftMs, now, p.driftTriggerMs)) {
                lastDriftWould = d.shiftMs;
                lastDriftWouldLogMs = now;
                alignLog(QStringLiteral("WOULD DRIFT-SHIFT %1 -> %2 ms (%3; the reference margin slid %4 ms in %5 s = %6 ms/min, %7 ppm%8)")
                             .arg(f0(S), f0(d.shiftMs),
                                  p.driftOn ? QStringLiteral("observe") : QStringLiteral("TALQ_AEC_ALIGN_DRIFT=0"),
                                  f0(d.slideMs), f0(d.sinceS), f1(d.ppm * 60.0e-3), f0(d.ppm),
                                  d.capped ? QStringLiteral(", capped") : QString()));
            }
            return;
        }
        // Only "limited" says something about the machine: the margin slides and the rule cannot follow.
        if (d.hold != talq::DriftHold::Limited) return;
        if (d.hold == lastDriftHold && now - lastDriftHoldLogMs < 60000) return;
        lastDriftHold = d.hold;
        lastDriftHoldLogMs = now;
        // The bound as decideDrift applies it: -driftMaxShiftMs (0 with ALLOW_NEG=0) up to the smaller of
        // driftMaxShiftMs and TALQ_AEC_ALIGN_MAX_SHIFT_MS.
        const double boundHi = std::min(p.driftMaxShiftMs, p.maxShiftMs);
        QStringList boundWhy;
        if (!p.allowNeg) boundWhy << QStringLiteral("TALQ_AEC_ALIGN_ALLOW_NEG=0");
        if (boundHi < p.driftMaxShiftMs) boundWhy << QStringLiteral("TALQ_AEC_ALIGN_MAX_SHIFT_MS=%1").arg(f0(boundHi));
        const QString bound = boundWhy.isEmpty()
                                  ? QStringLiteral("+-%1 ms").arg(f0(p.driftMaxShiftMs))
                                  : QStringLiteral("%1 .. +%2 ms (%3)")
                                        .arg(p.allowNeg ? f0(-p.driftMaxShiftMs) : QStringLiteral("0"), f0(boundHi),
                                             boundWhy.join(QStringLiteral(", ")));
        alignLog(QStringLiteral("DRIFT HOLD reason=%1 S=%2 m1s=%3 m10s=%4 (the reference margin slid %5 ms in %6 s; the rate "
                                "cap, the %7 bound, the headroom or a back-off ceiling leave too little to correct)")
                     .arg(QLatin1String(talq::driftHoldName(d.hold)), f0(S), haveM ? f0(m1) : QStringLiteral("n/a"),
                          haveM ? f0(m10) : QStringLiteral("n/a"), f0(d.slideMs), f0(d.sinceS), bound));
    }

    void estimate(qint64 now)
    {
        const qint64 end = talq::aecLatestWindowEndNs(c.refRing, c.micRing);
        if (end < 0) return;
        const auto t0 = std::chrono::steady_clock::now();
        last = talq::estimateAt(c.refRing, c.micRing, end, scratch);
        const talq::TrackEvent ev = tracker.update(last, last.endNs);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        haveEst = true;
        maxEstMs = std::max(maxEstMs, ms);
        // A run slower than 50 ms (a weak device under load) spaces the next ones out.
        if (ms > 50.0) periodTicks = std::min(periodTicks * 2, 32);
        else if (periodTicks > 4) periodTicks = std::max(4, periodTicks / 2);
        if (ev == talq::TrackEvent::Locked || ev == talq::TrackEvent::Relocked) {
            // A re-lock means D_raw moved by more than the hold band: the ceiling a back-off latched was
            // measured against the old relation and says nothing about the new one.
            const bool freed = ev == talq::TrackEvent::Relocked && guardState.releaseLatch(params(), now);
            alignLog(QStringLiteral("%1 D=%2ms z=%3 psr=%4 locks=%5%6")
                         .arg(ev == talq::TrackEvent::Relocked ? QStringLiteral("RELOCK") : QStringLiteral("LOCK"),
                              f1(tracker.lagMs()), fz(last.z), fpsr(last.psr)).arg(tracker.locks())
                         .arg(freed ? QStringLiteral(" (back-off ceiling released)") : QString()));
        }
        decide(now);
    }

    void decide(qint64 now)
    {
        if (c.pendingReq.load(std::memory_order_acquire) != 0) return;   // one change in flight at a time
        const talq::AlignParams p = params();
        double m1 = 0, m10 = 0, l = 0;
        talq::AlignInput in;
        in.locked = tracker.locked();
        in.rawDelayMs = tracker.lagMs();
        in.latencyKnown = latency(l);
        in.latencyMs = l;
        in.delayMs = static_cast<double>(c.delayMs.load(std::memory_order_relaxed));
        in.shiftMs = shiftMs();
        in.headroomKnown = headroom(m1, m10);
        in.m1sMs = m1;
        in.m10sMs = m10;
        in.sinceChangeMs = lastChangeMs >= 0 ? static_cast<double>(now - lastChangeMs) : talq::kAlignNeverMs;
        in.forced = c.forced;
        in.capLatchMs = guardState.latchMs(p, now);
        const talq::AlignDecision d = talq::decideShift(p, in);

        if (d.set) {
            if (p.mode == talq::AlignMode::On) {
                alignRequestShift(c, static_cast<qint64>(std::llround(d.shiftMs * 1.0e6)), false);
                note = Note{};
                note.valid = true;
                note.kind = Note::Controller;
                note.dMs = in.rawDelayMs; note.lMs = l; note.delayMs = in.delayMs;
                note.leadBefore = d.leadBeforeMs; note.leadAfter = d.leadAfterMs;
                note.m10sMs = m10; note.m1sMs = m1;
                note.setMs = now;
            } else if (talq::alignWouldLogDue(lastWould, lastWouldLogMs, d.shiftMs, now, p.minStepMs)) {
                // Observe: the actuator never moves, so the same answer comes back every estimate; say it when it
                // moved by a real step (not a whole-ms wobble), or once a minute.
                lastWould = d.shiftMs;
                lastWouldLogMs = now;
                lastHold = talq::AlignHold::None;   // a hold that follows is news again
                alignLog(QStringLiteral("WOULD SHIFT %1 -> %2 ms (D=%3 L=%4 delay=%5 lead %6 -> %7 m10s=%8%9)")
                             .arg(f0(in.shiftMs), f0(d.shiftMs), f1(in.rawDelayMs), f1(l), f0(in.delayMs),
                                  f1(d.leadBeforeMs), f1(d.leadAfterMs), in.headroomKnown ? f0(m10) : QStringLiteral("n/a"),
                                  d.capped ? QStringLiteral(" capped by the headroom") : QString()));
            }
            return;
        }
        // Only the holds that say something about the machine are logged; "not locked" is the SEARCH state.
        switch (d.hold) {
        case talq::AlignHold::InBand: case talq::AlignHold::NoHeadroom: case talq::AlignHold::MinStep:
        case talq::AlignHold::Dwell: case talq::AlignHold::Forced: case talq::AlignHold::LeadHigh:
        case talq::AlignHold::LUnknown: case talq::AlignHold::NegDisabled:
            break;
        default:
            return;
        }
        if (d.hold == lastHold && now - lastHoldLogMs < 60000) return;
        lastHold = d.hold;
        lastHoldLogMs = now;
        QString line = QStringLiteral("HOLD reason=%1").arg(QLatin1String(talq::alignHoldName(d.hold)));
        if (in.locked && in.latencyKnown)
            line += QStringLiteral(" D=%1ms lead=%2").arg(f1(in.rawDelayMs), f1(d.leadBeforeMs));
        if (d.hold == talq::AlignHold::NoHeadroom && d.latchLimited)
            line += QStringLiteral(" m10s=%1ms (held by the ceiling a back-off latched, not by the data)").arg(in.headroomKnown ? f1(m10) : QStringLiteral("n/a"));
        else if (d.hold == talq::AlignHold::NoHeadroom)
            line += QStringLiteral(" m10s=%1ms (unfixable by labels: the data is not there)").arg(in.headroomKnown ? f1(m10) : QStringLiteral("n/a"));
        alignLog(line);
    }

    void logSegments()
    {
        const qint64 r = c.refSegStartNs.load(std::memory_order_relaxed), m = c.micSegStartNs.load(std::memory_order_relaxed);
        if (r == loggedRefSeg && m == loggedMicSeg) return;
        loggedRefSeg = r;
        loggedMicSeg = m;
        if ((r != AlignCell::kUnknown && r != 0) || (m != AlignCell::kUnknown && m != 0))
            alignLog(QStringLiteral("segment start ref=%1ms mic=%2ms (non-zero: running time and label differ by that much)")
                         .arg(r == AlignCell::kUnknown ? QStringLiteral("?") : f1(static_cast<double>(r) / 1.0e6),
                              m == AlignCell::kUnknown ? QStringLiteral("?") : f1(static_cast<double>(m) / 1.0e6)));
    }

    void summary(qint64 now)
    {
        nextSummaryMs = now + 10000;
        const qint64 f = c.refFrames.load(), a = c.refActiveFrames.load();
        const qint64 df = f - sum0Frames, da = a - sum0Active;
        sum0Frames = f;
        sum0Active = a;
        const double estMs = maxEstMs;
        maxEstMs = 0.0;
        if (df <= 0 || da * 20 < df) return;   // the far end was talking less than 5% of the last 10 s

        const talq::TrackState st = tracker.state();
        QString line = QStringLiteral("st=%1").arg(QLatin1String(talq::trackStateName(st)));
        if (st == talq::TrackState::Locked) {
            line += QStringLiteral(" D=%1ms").arg(f1(tracker.lagMs()));
        } else if (st == talq::TrackState::NoCoupling) {
            line += QStringLiteral(" no echo path observed");
        } else if (st == talq::TrackState::Ambiguous) {
            // z passed and psr did not: the echo is there, a rival peak makes its delay ambiguous.
            const talq::OffsetEstimate &a = tracker.lastAmbiguous();
            line += QStringLiteral(" echo seen, delay ambiguous (z high, psr low: z=%1 psr=%2 peaks=%3/%4ms)")
                        .arg(fz(a.z), fpsr(a.psr), f1(a.lagMs), f1(a.lag2Ms));
        } else {
            line += QStringLiteral(" reason=%1").arg(haveEst ? QLatin1String(tracker.reason()) : QLatin1String("warmup"));
        }
        if (haveEst)
            line += QStringLiteral(" z=%1 psr=%2 sign=%3 refAct=%4% mic=%5dBFS")
                        .arg(fz(last.z), fpsr(last.psr), last.sign < 0 ? QStringLiteral("-") : QStringLiteral("+"),
                             f0(last.refActive * 100.0), f0(last.micDbfs));
        if (haveEst && last.z > 0.0)   // both peaks psr compares (D_raw candidates); z = 0: the cheap gates stopped it first
            line += QStringLiteral(" peaks=%1/%2ms").arg(f1(last.lagMs), f1(last.lag2Ms));
        double m1 = 0, m10 = 0, l = 0;
        const bool haveL = latency(l), haveM = headroom(m1, m10);
        const double S = shiftMs();
        line += QStringLiteral(" L=%1 delay=%2 S=%3").arg(lText()).arg(c.delayMs.load()).arg(f0(S));
        if (st == talq::TrackState::Locked && haveL)
            line += QStringLiteral(" lead=%1").arg(f1(talq::alignLeadMs(tracker.lagMs(), S, l, c.delayMs.load())));
        line += QStringLiteral(" m1s=%1 m10s=%2 discont=%3 epoch=%4")
                    .arg(haveM ? f0(m1) : QStringLiteral("n/a"), haveM ? f0(m10) : QStringLiteral("n/a"))
                    .arg(c.discontCount.load()).arg(c.epoch.load() + c.segEpoch.load());
        // The margin's average slide since the drift rule's baseline (raw labels): a clock, not an echo.
        if (double rate = 0.0; drift.rateMsPerMin(now, rate))
            line += QStringLiteral(" drift=%1ms/min").arg(f1(rate));
        const qint64 r = c.refSegStartNs.load(), m = c.micSegStartNs.load();
        line += QStringLiteral(" segStart=%1/%2")
                    .arg(r == AlignCell::kUnknown ? QStringLiteral("?") : f0(static_cast<double>(r) / 1.0e6),
                         m == AlignCell::kUnknown ? QStringLiteral("?") : f0(static_cast<double>(m) / 1.0e6));
        // Label jumps starting a new ring segment: if the live labels jitter by more than 1 ms per
        // buffer every buffer would, and coverage (the only gate then reporting) collapses.
        line += QStringLiteral(" jumps=%1/%2 cov=%3%")
                    .arg(c.refRing.jumps()).arg(c.micRing.jumps()).arg(haveEst ? f0(last.coverage * 100.0) : QStringLiteral("?"));
        // Buffers a ring skipped rather than wait for the worker's lock (not label jumps; each starts a segment too).
        if (const qint64 dr = c.refRing.dropped(), dm = c.micRing.dropped(); dr + dm > 0)
            line += QStringLiteral(" drops=%1/%2").arg(dr).arg(dm);
        line += QStringLiteral(" estMs=%1").arg(f1(estMs));
        if (const qint64 sil = c.micSilentBuffers.load()) line += QStringLiteral(" micZeroBuffers=%1").arg(sil);
        alignLog(line);
    }
};

// Thread body. Holds its own copy of the cell, never `this`.
void alignWorkerMain(std::shared_ptr<AlignCell> cell)
{
#ifdef Q_OS_WIN
    // A duplicate of this thread's handle, so stopAlignController() can lift the priority back to
    // normal before it joins: a below-normal thread on a saturated CPU may not be scheduled for a
    // long time, and the join runs on the Qt thread.
    HANDLE self = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, 0, FALSE, DUPLICATE_SAME_ACCESS))
        cell->workerHandle.store(self);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // never compete with the call's own threads
#endif
    // A dead worker must leave the reference as it found it: the probe would otherwise go on
    // shifting by the last S with nobody to give it back. inert stops the shifting at once (a
    // plain atomic store, no allocation, so it is safe even when the exception was bad_alloc);
    // a FORCED shift is the operator's constant and stays.
    try {
        AlignWorker w(*cell);
        std::unique_lock<std::mutex> lk(cell->mx);
        while (!cell->stop) {
            if (cell->cv.wait_for(lk, std::chrono::milliseconds(500), [&cell] { return cell->stop; })) break;
            lk.unlock();
            w.tick();
            lk.lock();
        }
    } catch (const std::exception &e) {
        if (!cell->forced) cell->inert.store(true);
        qWarning() << "PublishPipeline: AEC align worker stopped on an exception:" << e.what()
                   << "- the call is unaffected, the controller is off for the rest of it (the shift is back to 0)";
    } catch (...) {
        if (!cell->forced) cell->inert.store(true);
        qWarning() << "PublishPipeline: AEC align worker stopped on an unknown exception - the call is unaffected, the shift is back to 0";
    }
}

// Read a gint64 property the element may not have (-1 when it has none).
qint64 alignReadInt64(GstElement *e, const char *prop)
{
    if (!e) return -1;
    GParamSpec *ps = g_object_class_find_property(G_OBJECT_GET_CLASS(e), prop);
    if (!ps || G_PARAM_SPEC_VALUE_TYPE(ps) != G_TYPE_INT64) return -1;
    gint64 v = -1;
    g_object_get(e, prop, &v, nullptr);
    return v;
}

}   // namespace

void PublishPipeline::armAlignController()
{
    if (!m_align) return;
    std::shared_ptr<AecAlignCell> cell = m_align;
    if (!m_pipeline || !m_farSrc || !m_farProbe || !m_aecEnabled || m_osAecActive || cell->inert.load()) {
        cell->inert.store(true);
        m_align.reset();
        return;
    }
    // Main thread, the one place the controller reads an element: how the two capture sources
    // are buffered and whose clock the pipeline runs on, for the armed line the worker prints.
    GstElement *mic = gst_bin_get_by_name(GST_BIN(m_pipeline), "pub-audiosrc");
    cell->refActualBufUs = alignReadInt64(m_farSrc, "actual-buffer-time");
    cell->refActualLatUs = alignReadInt64(m_farSrc, "actual-latency-time");
    cell->micActualBufUs = alignReadInt64(mic, "actual-buffer-time");
    cell->micActualLatUs = alignReadInt64(mic, "actual-latency-time");
    QString owner = QStringLiteral("unknown");
    if (GstClock *pc = gst_element_get_clock(m_pipeline)) {
        GstClock *rc = gst_element_provide_clock(m_farSrc);
        GstClock *mc = mic ? gst_element_provide_clock(mic) : nullptr;
        if (rc && rc == pc) owner = QStringLiteral("ref(pub-aec-ref)");
        else if (mc && mc == pc) owner = QStringLiteral("mic(pub-audiosrc)");
        else owner = QString::fromUtf8(GST_OBJECT_NAME(pc));
        if (rc) gst_object_unref(rc);
        if (mc) gst_object_unref(mc);
        gst_object_unref(pc);
    }
    cell->clockOwner = owner;
    if (mic) gst_object_unref(mic);
    try {
        cell->worker = std::thread(alignWorkerMain, cell);
    } catch (const std::exception &e) {
        qWarning() << "PublishPipeline: AEC align worker could not start (" << e.what() << ") - the call is unaffected";
        cell->inert.store(true);
        m_align.reset();
    }
}

void PublishPipeline::stopAlignController()
{
    if (!m_align) return;
    std::shared_ptr<AecAlignCell> cell = std::move(m_align);   // m_align is null from here on
    cell->inert.store(true);   // the probes stand down; they keep the cell alive until the pipeline is disposed
    if (!cell->worker.joinable()) return;
    QElapsedTimer t;
    t.start();
    {
        std::lock_guard<std::mutex> lk(cell->mx);
        cell->stop = true;
    }
    cell->cv.notify_all();
#ifdef Q_OS_WIN
    // The worker runs below normal priority and may be starved by the very load this call is
    // under; it has to be scheduled to see the flag, and we are about to wait for it on the Qt
    // thread. Lift it first, so the join waits for at most one estimate (a few ms).
    if (void *h = cell->workerHandle.load()) SetThreadPriority(static_cast<HANDLE>(h), THREAD_PRIORITY_NORMAL);
#endif
    cell->worker.join();
#ifdef Q_OS_WIN
    if (void *h = cell->workerHandle.exchange(nullptr)) CloseHandle(static_cast<HANDLE>(h));   // the thread is gone: nothing else uses it
#endif
    if (t.elapsed() > 15)
        qWarning() << "PublishPipeline: AEC align worker took" << t.elapsed() << "ms to stop";
}

void PublishPipeline::installPreDspTap(GstElement *capsFilter)
{
    if (!capsFilter) return;
    attachAecDump(capsFilter, "mic", m_aecBuildId);
    GstPad *pad = gst_element_get_static_pad(capsFilter, "src");
    if (!pad) {
        qWarning() << "PublishPipeline: pre-DSP level tap not installed (no src pad on pub-aec-caps); the call is unaffected";
        if (m_align) {   // no microphone tap, no controller
            m_align->inert.store(true);
            m_align.reset();
        }
        return;
    }
    // A fresh accumulator for THIS pipeline. start()'s audio-tier retry loop installs a tap per
    // iteration while the previous pipeline is still being NULLed on a detached thread, and two
    // streaming threads must not share the plain sumSq / n fields. The old probe keeps its own
    // copy through the destroy-notified shared_ptr below.
    m_preDsp = std::make_shared<PreDspCell>();
    // The probe owns a heap copy of the shared cell (freed by the destroy notify) and never
    // sees `this`: a buffer racing teardown writes into a cell that is still alive.
    auto *cell = new std::shared_ptr<PreDspCell>(m_preDsp);
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad *, GstPadProbeInfo *info, gpointer user) -> GstPadProbeReturn {
            PreDspCell &c = **static_cast<std::shared_ptr<PreDspCell> *>(user);
            GstBuffer *b = gst_pad_probe_info_get_buffer(info);
            if (!b) return GST_PAD_PROBE_OK;
            GstMapInfo m;
            if (!gst_buffer_map(b, &m, GST_MAP_READ)) return GST_PAD_PROBE_OK;
            // The capsfilter in front of us pins 48k / S16LE / mono (see aecCaps).
            const auto *s = reinterpret_cast<const int16_t *>(m.data);
            const gsize count = m.size / sizeof(int16_t);
            for (gsize i = 0; i < count; ++i) {
                const double v = s[i];
                c.sumSq += v * v;
                c.peak = std::max(c.peak, std::abs(v));
            }
            c.n += static_cast<quint32>(count);
            gst_buffer_unmap(b, &m);
            if (c.n >= 4800) {   // 100 ms at 48 kHz: the interval pub-level (post-DSP) reports on
                const double rms = std::sqrt(c.sumSq / c.n) / 32768.0;
                c.rmsDb.store(rms > 1e-5 ? 20.0 * std::log10(rms) : -100.0, std::memory_order_relaxed);
                const double peak = c.peak / 32768.0;
                c.peakDb.store(peak > 1e-5 ? 20.0 * std::log10(peak) : -100.0,
                               std::memory_order_relaxed);
                c.windows.fetch_add(1, std::memory_order_relaxed);
                c.sumSq = 0.0;
                c.peak = 0.0;
                c.n = 0;
            }
            return GST_PAD_PROBE_OK;
        },
        cell, [](gpointer user) { delete static_cast<std::shared_ptr<PreDspCell> *>(user); });
    // AEC align: the microphone side of the controller, a second probe after the one above
    // (probes run in installation order). Inert, and absent, unless the controller was built.
    if (m_align && !m_align->inert.load()) {
        auto *tap = new MicTap;
        tap->cell = m_align;
        gst_pad_add_probe(pad, static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM),
                          micAlignProbe, tap, [](gpointer user) { delete static_cast<MicTap *>(user); });
    }
    gst_object_unref(pad);
}

void PublishPipeline::restartDummyGrace()
{
    if (!m_pipeline || m_cameraEnabled || !m_dummyValve) return;
    g_object_set(m_dummyValve, "drop", FALSE, nullptr);
    m_dummyHaltTimer.start();   // the same 5 s close as after start() and disableCamera()
    qDebug() << "PublishPipeline: dummy video re-opened for its 5 s grace (pre-built publisher)";
}

void PublishPipeline::disableCamera()
{
    if (!m_pipeline || !m_cameraEnabled) return;
    m_camStartWatchdog.stop();
    m_camFramesNoticePending.store(false, std::memory_order_relaxed);
    // "Keep full frame rate in dim light": put the camera's own setting back.
    // A no-op unless this publisher applied it (CameraExposurePriority.h).
    CameraExposurePriority::release(this, "camera off");

    // 1. Flip valves — dummy frames flow, camera frames stop
    if (m_cameraValve) g_object_set(m_cameraValve, "drop", TRUE, nullptr);
    if (m_dummyValve) g_object_set(m_dummyValve, "drop", FALSE, nullptr);

    // 2. Resume dummy source + convert, RELEASE the camera device. We
    //    drop the camera source all the way to NULL so mfvideosrc's
    //    IMFMediaSource handle is released and the hardware camera LED
    //    goes off. PAUSED would only stop streaming, leaving the device
    //    open and the LED on - which users read as "they can still see
    //    me" even though TalQ has muted video. The COM-init cost
    //    (~1 s) is paid again on the next enableCamera, but mute-toggle
    //    isn't frame-rate-critical and the visible LED-off feedback is
    //    worth the latency.
    gst_element_set_state(m_dummySrc, GST_STATE_PLAYING);
    gst_element_set_state(m_dummyConv, GST_STATE_PLAYING);
    // 0.40.9 — schedule the camera-source NULL transition on a worker.
    // mfvideosrc -> NULL can park for seconds waiting on the source pad's
    // stream lock, which a streaming thread holds while it's inside
    // onBgSample → BackgroundEngine::processFrame (BG-blur ON path). Qt
    // main waiting on that lock = UI non-responding and PiP black.
    // gst_element_call_async runs our state change on GStreamer's
    // element-pool thread; the camera LED still goes off, just a beat
    // after the user clicks hang-up.
    if (m_cameraSrc) {
        gst_element_call_async(m_cameraSrc,
            [](GstElement *elem, gpointer) {
                gst_element_set_state(elem, GST_STATE_NULL);
            },
            nullptr, nullptr);
    }

    m_cameraEnabled = false;
    m_vidqTimer.stop();
    // Re-arm the 5-s dummy-halt timer: the wire stays "alive" through the
    // grace window (so peers/Janus see continuity through the mute), then
    // RTP goes silent. Matches upstream's BlackVideoEnforcer mute timing.
    // Skip during shutdown: cleanup() is about to stop the timer anyway,
    // and starting it from a teardown call site can run on a non-Qt thread.
    if (!m_shuttingDown.load())
        m_dummyHaltTimer.start();
    // Collapse every layer's encoder to a trickle while the camera is off.
    // The transceivers stay alive (black dummy → no renegotiation), but we
    // no longer ship GCC-padded black on any layer. Matches the official
    // NC Talk client / libwebrtc. onGccBitrate() is gated on
    // m_cameraEnabled so GCC cannot push its floor back onto encoders
    // until the camera returns; enableCamera() re-seeds and re-arms GCC.
    for (auto &L : m_layers) {
        if (L.encoder)
            setWebrtcVideoEncoderBitrate(L.encoder, m_useH264, 50000u);
    }
    qDebug() << "PublishPipeline: camera disabled (valve flip, no relink, "
                "dummy resumed, all layers collapsed to ~50 kbps)";
}

void PublishPipeline::pollBus()
{
    if (!m_pipeline) return;
    GstBus *bus = gst_element_get_bus(m_pipeline);
    GstMessage *msg;
    while ((msg = gst_bus_pop(bus)) != nullptr) {
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ELEMENT) {
            const GstStructure *s = gst_message_get_structure(msg);
            const gchar *name = gst_structure_get_name(s);
            if (g_strcmp0(name, "level") == 0) {
                // Two level meters post on this bus: "pub-level" (post-webrtcdsp
                // send leg → mic VU + AEC residual) and "pub-far-ref-level" (the
                // 0.55.3 loopback reference → what the speaker actually plays).
                // Disambiguate by element name; only the send leg drives the UI.
                GstObject *lsrc = GST_MESSAGE_SRC(msg);
                gchar *lname = lsrc ? gst_object_get_name(lsrc) : nullptr;
                const bool isFarRef = lname && g_strcmp0(lname, "pub-far-ref-level") == 0;
                if (lname) g_free(lname);
                GValueArray *rmsArr = nullptr;
                gst_structure_get(s, "rms", G_TYPE_VALUE_ARRAY, &rmsArr, nullptr);
                const double rmsDb = (rmsArr && rmsArr->n_values > 0)
                                         ? g_value_get_double(rmsArr->values) : -100.0;
                if (rmsArr) g_value_array_free(rmsArr);
                if (isFarRef) {
                    // 0.79.0: the ARRIVAL of this message is the reference's heartbeat
                    // (FarRefStallPolicy.h); m_aecFarRefRms is only a cache of its
                    // content. The test blackout swallows the message AND the cache
                    // update so a simulated stall looks exactly like the real one.
                    const qint64 now = m_farRefClock.isValid() ? m_farRefClock.elapsed() : -1;
                    const bool blackedOut = m_farRefCell->testBlackout.load(std::memory_order_relaxed)
                                            && now >= 0 && now >= m_farRefTestBlackoutFromMs;
                    if (!blackedOut) {
                        m_aecFarRefRms = rmsDb;   // reference level only — no UI meter
                        if (now >= 0 && m_farRefPolicy.onMessage(now))
                            qInfo().nospace() << "PublishPipeline: AEC reference RECOVERED — delivering again after "
                                              << m_farRefReopens << " re-open(s), farRefRMS " << rmsDb << " dB";
                        // Its CONTENT, for the silent-while-received-audio-plays check (diagnosis only).
                        if (now >= 0 && m_farRefWatchdog.isActive() && m_farRefSilence.onFarRef(now, rmsDb))
                            qInfo().nospace() << "PublishPipeline: AEC reference carries sound again (level "
                                              << rmsDb << " dB) after reading digital silence while received audio played";
                    }
                } else {
                    m_aecSendRms = rmsDb;
                    // 1.0.7: an in-place mic switch judges the source alive by these messages
                    // ARRIVING (a muted or quiet mic posts them too), never by their level.
                    if (m_micSwitchWatching) m_micLevelAtMs = m_micSwitchClock.elapsed();
                    if (++m_lvlDbg <= 2) {
                        gchar *str = gst_structure_to_string(s);
                        qDebug() << "PublishPipeline: level raw:" << QString::fromUtf8(str).left(300);
                        g_free(str);
                    }
                    // Extract peak level from GValueArray
                    // Range: -100dB (silence) to 0dB (max) → map to 0.0-1.0
                    GValueArray *arr = nullptr;
                    gst_structure_get(s, "peak", G_TYPE_VALUE_ARRAY, &arr, nullptr);
                    if (arr && arr->n_values > 0) {
                        gdouble db = g_value_get_double(arr->values);
                        // Use wider range: -100 to 0
                        double lvl = qBound(0.0, (db + 100.0) / 100.0, 1.0);
                        // Apply curve for better visual response
                        lvl = lvl * lvl;  // square for more dynamic range visibility
                        emit audioLevelUpdated(lvl);
                    }
                    if (arr) g_value_array_free(arr);
                    // ERLE proxy: during a remote-talking / local-silent window a
                    // working canceller keeps the send RMS well below the loopback
                    // reference RMS; if they track, echo is leaking. ~1/sec.
                    // NOT gated on m_aecEnabled alone. When the OS is cancelling we
                    // clear that flag, which would switch off the only instrument that
                    // grades the change — and an empty instrument reports "0 digitally
                    // silent samples", indistinguishable from a canceller working
                    // perfectly. pub-level exists in BOTH arms and sits post-webrtcdsp
                    // either way, so only the printing was suppressed, never the
                    // measurement point.
                    if ((m_aecEnabled || m_osAecActive) && (++m_aecErleDbg % 5 == 0)) {
                        // On the OS path there IS no far-end reference: the tail that
                        // feeds m_aecFarRefRms is deliberately not built, so the member
                        // holds a stale value from a previous call. Emitting that would
                        // be a fabricated measurement, and the runner gates leg validity
                        // on farRef, so a stale number would silently decide whether the
                        // leg counted. -999 is unmistakably "absent" rather than "quiet".
                        //
                        // 0.79.0: a reference that has gone quiet needs the opposite
                        // treatment from an absent one. m_aecFarRefRms is a cache that only
                        // a pub-far-ref-level message updates, so on 2026-10-29 this line
                        // reprinted one frozen -61.159 for 254 s and read as healthy. It
                        // still prints that cache -- every existing consumer averages
                        // farRefRMS, and a -999 here would have biased the AEC harness's
                        // mean and, for a leg whose reference was dead throughout, taken
                        // run_aec_matrix's "absent by design" exemption and COUNTED it
                        // (found by review before it shipped) -- but while the watchdog is
                        // armed it appends the age of the newest message, and marks a
                        // reference with none in the last 2 s `farRefStale=1`. The
                        // appended fields come AFTER the two the harness regex reads, so
                        // its match is unchanged; call_test.cpp excludes stale samples.
                        const bool watched = m_farRefWatchdog.isActive();
                        const double farRef = m_osAecActive ? -999.0 : m_aecFarRefRms;
                        QDebug line = qInfo().nospace();
                        line << "AEC erle-proxy: farRefRMS=" << farRef
                             << "dB postAecSendRMS=" << m_aecSendRms << "dB";
                        if (watched) {
                            line << " farRefAgeMs=" << m_farRefPolicy.messageAgeMs(m_farRefDrainedMs);
                            if (!m_farRefPolicy.referenceAlive(m_farRefDrainedMs)) line << " farRefStale=1";
                        }
                        if (m_preDsp->windows.load(std::memory_order_relaxed) > 0)
                            line << " preDspRMS=" << m_preDsp->rmsDb.load(std::memory_order_relaxed) << "dB"
                                 << " preDspPeak=" << m_preDsp->peakDb.load(std::memory_order_relaxed) << "dB";
                        else
                            line << " preDspRMS=n/a preDspPeak=n/a";
                    }
                }
            }
        } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
            GError *err = nullptr; gchar *dbg = nullptr;
            gst_message_parse_error(msg, &err, &dbg);
            QString errMsg = QString::fromUtf8(err->message);
            QString dbgStr = dbg ? QString::fromUtf8(dbg) : QString();
            // Identify whether the error originated in one of the simulcast
            // branches' encoder/parser/payloader; if so, close only that
            // branch's valve and keep the other layers + the call alive.
            // Mirrors #138 policy: non-main-stream failure must not drop
            // the call.
            GstObject *src = GST_MESSAGE_SRC(msg);
            bool micSrc = false;   // the microphone source (pub-audiosrc), by name as in start()
            if (src) {
                gchar *sn = gst_object_get_name(src);
                micSrc = g_strcmp0(sn, "pub-audiosrc") == 0;
                g_free(sn);
            }
            int branchIdx = -1;
            for (int i = 0; i < (int)m_layers.size(); ++i) {
                const auto &L = m_layers[i];
                if (src == GST_OBJECT(L.encoder) ||
                    src == GST_OBJECT(L.parser)  ||
                    src == GST_OBJECT(L.payloader)) {
                    branchIdx = i;
                    break;
                }
            }
            if (branchIdx >= 0) {
                qWarning().nospace()
                    << "PublishPipeline: simulcast layer '"
                    << m_layers[branchIdx].rid
                    << "' encoder ERROR (" << errMsg
                    << ") — closing branch valve, call stays up";
                setLayerActive(branchIdx, false);
                bool anyAlive = false;
                for (const auto &L : m_layers)
                    if (L.active) { anyAlive = true; break; }
                if (!anyAlive) {
                    // A comms call MUST NOT drop because video ENCODING failed.
                    // The usual cause is NVENC failing to OPEN on a 2-GPU
                    // (Optimus) laptop where the process is pinned to the iGPU
                    // (CUDA_ERROR_NO_DEVICE). We can't predict that reliably, so
                    // we latch "avoid NVENC" on the first failure — the rest of
                    // this session (and, once CallManager persists it, every
                    // future run) builds with Intel QSV / software instead — and
                    // degrade THIS call to audio-only with a message rather than
                    // tearing it down.
                    qWarning().nospace()
                        << "PublishPipeline: all video encoders failed ("
                        << errMsg << ") — call stays up (audio only)";
                    // Escalate the encoder latch so the NEXT call uses a
                    // different one: 1st failure → skip NVENC (use Intel QSV);
                    // 2nd failure (QSV also dead) → force software x264, which
                    // always works. Persisted by CallManager so it sticks.
                    bool latched = false;
                    if (!talqAvoidNvenc().load()) {
                        talqAvoidNvenc().store(true); latched = true;
                    } else if (!talqForceSoftwareVideo().load()) {
                        talqForceSoftwareVideo().store(true); latched = true;
                    }
                    if (latched) emit hwVideoEncoderUnavailable();  // persist
                    emit cameraError(QStringLiteral(
                        "Video can't be sent from this device right now — the "
                        "call continues with audio. Video will use a different "
                        "encoder on your next call."));
                }
            } else if (m_cameraSrc && src == GST_OBJECT(m_cameraSrc)) {
                // The camera SOURCE failed to start (e.g. MediaFoundation
                // "No available video capture device" -- camera missing,
                // busy in another app, or blocked by Windows privacy).
                // NOT fatal to the call: audio + receive-video keep working.
                // But it must NOT stay silent -- route it to cameraError so
                // CallManager can surface "Camera unavailable" to the user
                // (otherwise the self-tile sits on "Starting camera..."
                // forever). cameraError is non-fatal (continues audio-only).
                qWarning() << "PublishPipeline: camera source ERROR --" << errMsg
                           << dbgStr << "(camera unavailable; call stays up)";
                emit cameraError(errMsg.isEmpty()
                                 ? tr("Camera unavailable") : errMsg);
            } else if (micSrc && (m_micSwitchWatching
                                  || (m_running && m_micSwitchedInPlace
                                      && err->domain == GST_RESOURCE_ERROR
                                      && err->code == GST_RESOURCE_ERROR_OPEN_READ_WRITE))) {
                // 1.0.7: the new device of an in-place switch did not open (wasapi2 posts
                // "Failed to open device ..." from the source, continue-on-error being off), or
                // capture failed right after the swap. That source captures nothing from here
                // on -- and when its clock is the pipeline's, nothing in the publisher advances
                // -- so the mic goes back to the rebuild now. failMicSwitch only emits;
                // CallManager defers the rebuild, so nothing is torn down under this loop.
                //
                // An OPEN error counts after the watch too. The watch's "confirmed" only proves
                // the OLD context still captures: the set only queues the new context's
                // activation on wasapi2's single process-wide device-manager thread, behind
                // whatever else waits there (a speaker switch in the same applyDeviceSelection
                // pass queues the reference re-open and every subscriber sink), so a slow
                // activation -- a returning Bluetooth headset's profile switch -- can outlast it.
                // When that context then fails, wasapi2 posts this error, starts no silence
                // fallback, and the source captures nothing from then on; taking it here puts the
                // mic back on the rebuild at once instead of leaving it to whatever notices the
                // silence later.
                // In 1.28.9 RESOURCE/OPEN_READ_WRITE comes only from
                // gst_wasapi2_rbuf_post_open_error: Open, Acquire, process_start, UpdateDevice.
                // Only on a pipeline that HAS switched in place: Acquire runs from caps
                // negotiation on the source's streaming thread, after set_state has returned,
                // so a startup open failure can reach this loop with m_running already true, and
                // taking it would rebuild onto the same failing device again and again.
                // failMicSwitch works after the watch has ended (endMicSwitchWatch is idempotent).
                // Inside the watch any error still counts, READ included: with continue-on-error
                // off, wasapi2 posts it and then captures nothing -- no silence fallback (its
                // fallback timer runs only with continue-on-error on) -- so counting it rebuilds
                // at once instead of after the 4 s silence check. Narrowing this to
                // OPEN_READ_WRITE would also be safe: the silence check would still catch a READ
                // failure, only later.
                // Any other pub-audiosrc ERROR stays log-only (the else below).
                qWarning() << (m_micSwitchWatching
                                   ? "PublishPipeline: microphone source ERROR during an in-place switch --"
                                   : "PublishPipeline: microphone source OPEN ERROR after an in-place switch --")
                           << errMsg << dbgStr;
                failMicSwitch(errMsg.isEmpty() ? QStringLiteral("the microphone source failed") : errMsg);
            } else if (m_farSrc && src == GST_OBJECT(m_farSrc)) {
                // #52: the AEC reference source failed (a device gone or changed under it).
                // It captures nothing from here on; without this the watchdog noticed only
                // after 8 s with no level message, all of it echo. The next watchdog tick
                // re-opens it (FarRefStallPolicy::onSourceError: budget and spacing still hold).
                const bool taken = m_farRefPolicy.onSourceError();
                qWarning() << "PublishPipeline: AEC reference source ERROR --" << errMsg << dbgStr
                           << (taken ? "(re-opening at the next watchdog tick)" : "(already being handled)");
            } else {
                qWarning() << "PublishPipeline ERROR:" << errMsg << dbgStr;
                // Non-branch error (e.g., webrtcbin transport): log only,
                // legacy behavior. Camera stays alive.
            }
            g_clear_error(&err); g_free(dbg);
        } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_CLOCK_LOST) {
            // 0.79.0: wasapi2src provides a pipeline clock, and cycling the AEC reference
            // (reopenFarRefSource) posts this when ITS clock is the selected one. Measured on
            // the build box: the pipeline clock keeps advancing across the cycle (no jump),
            // so nothing is done about it; it is logged so a field log shows whether it
            // happened and what the source was. Capped, in case a device flaps.
            if (m_clockLostLogged++ < 5) {
                GstObject *csrc = GST_MESSAGE_SRC(msg);
                gchar *cn = csrc ? gst_object_get_name(csrc) : nullptr;
                qInfo().nospace() << "PublishPipeline: pipeline clock LOST from "
                                  << (cn ? cn : "?") << " (logged only; the clock keeps running)";
                if (cn) g_free(cn);
            }
        }
        gst_message_unref(msg);
    }
    gst_object_unref(bus);
    // The bus is empty now: this is the reading the reference watchdog judges staleness
    // against (FarRefStallPolicy.h). If the main thread stalls and pollBus does not run,
    // this stands still and so does the staleness.
    if (m_farRefClock.isValid()) m_farRefDrainedMs = m_farRefClock.elapsed();
    // Same for an in-place microphone switch's silence check (onMicSwitchWatchTick).
    if (m_micSwitchWatching) m_micDrainedAtMs = m_micSwitchClock.elapsed();
}

void PublishPipeline::sendStatusMessage(const QByteArray &json)
{
    if (!m_statusDataChannel || !m_running) return;
    // m_running only says the pipeline started. The channel opens later (once Janus has
    // answered and SCTP is up) and may never open; a message before that is dropped, not
    // queued: mute state also travels on signalling (broadcastMediaState), and speaking is
    // a passing state.
    GstWebRTCDataChannelState st = GST_WEBRTC_DATA_CHANNEL_STATE_CONNECTING;
    g_object_get(m_statusDataChannel, "ready-state", &st, nullptr);
    if (st != GST_WEBRTC_DATA_CHANNEL_STATE_OPEN) return;
    gst_webrtc_data_channel_send_string(m_statusDataChannel, json.constData());
}

// --- GStreamer callbacks (marshal to Qt thread) ---

void PublishPipeline::onNegotiationNeeded(GstElement *, gpointer userData)
{
    auto *self = static_cast<PublishPipeline *>(userData);
    QPointer<PublishPipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard]() {
        if (!guard) return;
        auto *self = guard.data();
        if (!self->m_webrtcbin) return;
        qDebug() << "PublishPipeline: negotiation needed, creating offer";
        GstPromise *promise = gst_promise_new_with_change_func(onOfferCreated, self, nullptr);
        g_signal_emit_by_name(self->m_webrtcbin, "create-offer", nullptr, promise);
    }, Qt::QueuedConnection);
}

void PublishPipeline::onIceCandidate(GstElement *, guint mlineIndex, gchar *candidate, gpointer userData)
{
    auto *self = static_cast<PublishPipeline *>(userData);
    QString c = QString::fromUtf8(candidate);
    int ml = static_cast<int>(mlineIndex);
    QPointer<PublishPipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, c, ml]() {
        if (!guard) return;
        emit guard->iceCandidateReady(c, ml, QString("0"));
    }, Qt::QueuedConnection);
}

// #9 simulcast SDP munge — rewritten 2026-05-23 against authoritative source
// (nextcloud/spreed simplewebrtc/peer.js::mungeSdpForSimulcasting, lifted from
// janus.js, MIT). HPB has consumed this exact format from Chrome publishers
// for years, so Janus's core SDP parser will populate the SIM substream map
// and Talk JS's selectStream {substream:N} will switch layers.
//
// Why the May 22 attempts failed ("No MCU client found"):
//   * missing per-SSRC msid / mslabel / label (HPB's parser drops the publisher
//     when an a=ssrc-group:SIM block lacks the full attribute set)
//   * left a=rid / a=simulcast / extmap-2 in place, producing a rid+SIM hybrid
//     that no Talk client ever emits and HPB doesn't validate
//   * attempted to also replace the local description (webrtcbin rejects a
//     post-hoc SDP whose ssrc-group lines don't match its internal sender state)
//
// New approach: SIGNALING-ONLY munge — webrtcbin's local description stays
// exactly as webrtcbin generated it (3 rid-style RTP senders, internal state
// pristine). We rewrite ONLY the SDP string sent to HPB. The 3 layer SSRCs
// already on the wire are the ones we declare in the SIM group, so Janus's
// substream map points to real streams. No RTX/FID groups — our publisher
// doesn't emit RTX (verified — no rtprtxsend in PublishPipeline).
// 0.41.0-beta — ensure the Opus media block carries the voice-mode +
// FEC fmtp parameters so the PEER also encodes that way (our local
// `opusenc` settings only affect what WE transmit, not what arrives).
// libwebrtc-based voice clients commonly set useinbandfec=1 + usedtx=0 + maxaveragebitrate
// explicitly for the same reason. Looks for the existing `a=fmtp:<pt>`
// line for the Opus payload type and rewrites it; if missing, inserts
// one after the matching `a=rtpmap:<pt> opus/...` line.
static QString mungeOpusFmtp(const QString &sdp)
{
    const QStringList lines = sdp.split('\n');
    int opusPt = -1;
    for (const QString &line : lines) {
        const QString t = line.trimmed();
        // a=rtpmap:111 opus/48000/2
        if (t.startsWith(QStringLiteral("a=rtpmap:"))
            && t.contains(QStringLiteral(" opus/"), Qt::CaseInsensitive)) {
            const int colon = t.indexOf(':');
            const int space = t.indexOf(' ', colon + 1);
            if (colon > 0 && space > colon) {
                opusPt = t.mid(colon + 1, space - colon - 1).toInt();
                break;
            }
        }
    }
    if (opusPt < 0) return sdp;          // no Opus → nothing to munge

    const QString fmtpKey = QStringLiteral("a=fmtp:%1 ").arg(opusPt);
    const QString rtpmapKey = QStringLiteral("a=rtpmap:%1 ").arg(opusPt);
    const QString opusParams = QStringLiteral(
        "useinbandfec=1;usedtx=0;maxaveragebitrate=48000;minptime=10;stereo=0");

    QStringList out;
    out.reserve(lines.size() + 1);
    bool replaced = false, insertedAfter = false;
    for (const QString &line : lines) {
        const QString t = line.trimmed();
        if (!replaced && t.startsWith(fmtpKey)) {
            // Replace the params after "a=fmtp:<pt> " entirely. Keep
            // identical line endings.
            const int suffix = line.size() - t.size();   // \r\n etc.
            QString rewritten = fmtpKey + opusParams;
            if (suffix > 0) rewritten += line.right(suffix);
            out << rewritten;
            replaced = true;
            continue;
        }
        out << line;
        if (!replaced && !insertedAfter && t.startsWith(rtpmapKey)) {
            // Insert a new fmtp line directly after the rtpmap. CRLF if
            // we see one anywhere; LF otherwise.
            const bool crlf = line.endsWith('\r');
            out << QString(fmtpKey + opusParams + (crlf ? "\r" : ""));
            insertedAfter = true;
        }
    }
    return out.join('\n');
}

static QString mungeOfferForSimulcast(
        const QString &sdp, quint32 ssrcL, quint32 ssrcM, quint32 ssrcH)
{
    const QStringList lines = sdp.split('\n');
    QString cname, videoMsid;
    int ridExtmapId = -1;

    bool seenVideo = false;
    for (const QString &line : lines) {
        const QString t = line.trimmed();
        if (t.startsWith("m=")) seenVideo = t.startsWith("m=video");
        if (cname.isEmpty() && t.startsWith("a=ssrc:")) {
            const int ci = t.indexOf("cname:");
            if (ci >= 0)
                cname = t.mid(ci + 6).section(' ', 0, 0).trimmed();
        }
        if (seenVideo && videoMsid.isEmpty() && t.startsWith("a=msid:"))
            videoMsid = t.mid(7).trimmed();
        if (seenVideo && t.contains(
                QLatin1String("urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id"))) {
            // a=extmap:<id> urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id
            const QRegularExpression rx(QStringLiteral("a=extmap:(\\d+)"));
            const auto m = rx.match(t);
            if (m.hasMatch()) ridExtmapId = m.captured(1).toInt();
        }
    }
    if (cname.isEmpty()) cname = QStringLiteral("talqsim");
    if (videoMsid.isEmpty())
        videoMsid = QStringLiteral("talq-stream talq-track");
    // msid format: "<mslabel> <label>" (RFC 5576 / draft-ietf-mmusic-msid).
    const QStringList msidParts = videoMsid.split(' ');
    const QString mslabel = msidParts.value(0);
    const QString label   = msidParts.size() > 1 ? msidParts.value(1) : mslabel;

    QStringList block;
    block << QStringLiteral("a=ssrc-group:SIM %1 %2 %3\r")
                 .arg(ssrcL).arg(ssrcM).arg(ssrcH);
    for (quint32 s : { ssrcL, ssrcM, ssrcH }) {
        block << QStringLiteral("a=ssrc:%1 cname:%2\r").arg(s).arg(cname);
        block << QStringLiteral("a=ssrc:%1 msid:%2\r").arg(s).arg(videoMsid);
        block << QStringLiteral("a=ssrc:%1 mslabel:%2\r").arg(s).arg(mslabel);
        block << QStringLiteral("a=ssrc:%1 label:%2\r").arg(s).arg(label);
    }

    const QString ridExtmapLine = ridExtmapId >= 0
        ? QStringLiteral("a=extmap:%1 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id")
              .arg(ridExtmapId)
        : QString();

    QStringList out;
    out.reserve(lines.size() + block.size());
    bool inVideo = false, inserted = false;
    for (const QString &line : lines) {
        const QString t = line.trimmed();
        if (t.startsWith("m=")) {
            if (inVideo && !inserted) { out << block; inserted = true; }
            inVideo = t.startsWith("m=video");
        }
        if (inVideo) {
            if (t.startsWith("a=rid:") || t.startsWith("a=simulcast:"))
                continue;
            if (!ridExtmapLine.isEmpty() && t == ridExtmapLine)
                continue;
            // Drop any phantom a=ssrc / a=ssrc-group webrtcbin emitted —
            // we control the SSRC-group declaration via `block`.
            if (t.startsWith("a=ssrc:") || t.startsWith("a=ssrc-group:"))
                continue;
        }
        out << line;
    }
    if (inVideo && !inserted) {
        // Video is the last m-section. webrtcbin's SDP ends with the SDP
        // terminator (trailing blank line); appending the SIM block AFTER
        // that blank line breaks HPB's parser (RFC 4566: no blank lines
        // mid-SDP). Strip trailing empties first.
        while (!out.isEmpty() && out.last().trimmed().isEmpty())
            out.removeLast();
        out << block;
    }
    QString result = out.join('\n');
    // Ensure proper SDP terminator (final CRLF).
    if (!result.endsWith('\n')) result.append('\n');
    return result;
}

void PublishPipeline::onOfferCreated(GstPromise *promise, gpointer userData)
{
    auto *self = static_cast<PublishPipeline *>(userData);

    const GstStructure *reply = gst_promise_get_reply(promise);
    GstWebRTCSessionDescription *offer = nullptr;
    gst_structure_get(reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &offer, nullptr);

    if (!offer) {
        qWarning() << "PublishPipeline: failed to create offer";
        gst_promise_unref(promise);
        return;
    }

    if (!self->m_webrtcbin) {
        gst_webrtc_session_description_free(offer);
        gst_promise_unref(promise);
        return;
    }
    g_signal_emit_by_name(self->m_webrtcbin, "set-local-description", offer, nullptr);

    gchar *sdpText = gst_sdp_message_as_text(offer->sdp);
    QString sdp = QString::fromUtf8(sdpText);
    g_free(sdpText);
    gst_webrtc_session_description_free(offer);
    gst_promise_unref(promise);

    // #9 simulcast SIM-group munge (signaling-only). Janus's videoroom needs
    // a=ssrc-group:SIM in the offer to build the substream map; rid-only
    // offers leave the map empty and selectStream{substream:N} no-ops.
    // Local description stays untouched (webrtcbin's internal RTP sender
    // state must match what it generated); we rewrite only the wire SDP.
    if (self->m_simulcast && self->m_layers.size() >= 3) {
        const quint32 sL = self->m_layers[0].ssrc;
        const quint32 sM = self->m_layers[1].ssrc;
        const quint32 sH = self->m_layers[2].ssrc;
        const QString mungedSdp = mungeOfferForSimulcast(sdp, sL, sM, sH);
        if (mungedSdp.isEmpty() || !mungedSdp.contains("a=ssrc-group:SIM")) {
            // Silently shipping the un-munged offer here would put the
            // publisher back into the exact pre-fix state: rid-only offer,
            // empty substream map at Janus, selectStream no-op, every
            // receiver stuck at 180p — but with no visible error so the
            // user wouldn't know why their quality is degraded. Surface it.
            const QString why = QStringLiteral(
                "Simulcast SDP munge produced %1 — refusing to publish "
                "rid-only offer (would silently break substream switching). "
                "Please report this build.")
                .arg(mungedSdp.isEmpty() ? "empty output" : "no SIM line");
            qWarning().noquote() << "PublishPipeline #9 FATAL:" << why;
            // Emit error on the Qt thread and bail before localOfferReady
            // fires — better to fail the call than degrade silently.
            QPointer<PublishPipeline> gd(self);
            QMetaObject::invokeMethod(self, [gd, why]() {
                if (gd) emit gd->error(why);
            }, Qt::QueuedConnection);
            return;
        }
        qInfo().nospace() << "PublishPipeline #9: signaling munged offer "
                          << "with SIM(" << sL << "," << sM << "," << sH
                          << ") — length " << sdp.length() << " -> "
                          << mungedSdp.length();
        sdp = mungedSdp;
    }

    // 0.41.0-beta — Opus voice-mode fmtp munge (applies whether or not
    // simulcast is on). Idempotent and harmless if Opus isn't offered.
    sdp = mungeOpusFmtp(sdp);

    qDebug() << "PublishPipeline: offer created, SDP length=" << sdp.length() << "\n" << sdp;

    // Validate SDP has at least one media line — empty offers get rejected by MCU
    if (!sdp.contains("m=audio") && !sdp.contains("m=video")) {
        qWarning() << "PublishPipeline: offer has no media lines, not sending (audio source may have failed)";
        return;
    }

    // #132 simulcast diag — log just the a=simulcast line so the field log
    // confirms the publisher is offering simulcast (compact one-liner; not
    // a full SDP dump).
    for (const QString &line : sdp.split('\n')) {
        QString t = line.trimmed();
        if (t.startsWith("a=simulcast:")) {
            qInfo() << "PublishPipeline:" << t;
            break;
        }
    }

    QPointer<PublishPipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, sdp]() {
        if (!guard) return;
        emit guard->localOfferReady(sdp);
    }, Qt::QueuedConnection);
}

void PublishPipeline::onIceStateChanged(GObject *obj, GParamSpec *, gpointer userData)
{
    auto *self = static_cast<PublishPipeline *>(userData);
    GstWebRTCICEConnectionState state;
    g_object_get(obj, "ice-connection-state", &state, nullptr);
    const char *names[] = {"new", "checking", "connected", "completed", "failed", "disconnected", "closed"};
    int idx = static_cast<int>(state);
    QString stateName = (idx < 7) ? names[idx] : "unknown";
    QPointer<PublishPipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, stateName]() {
        if (!guard) return;
        qDebug() << "PublishPipeline: ICE ->" << stateName;
        // Once ICE settles, say WHICH path won. A call that works proves
        // nothing about whether the proxied relay carried it or a direct UDP
        // route did -- and on a restricted network that is exactly the question.
        if (stateName == QLatin1String("connected")
            || stateName == QLatin1String("completed")) {
            // Token copied HERE, on the Qt thread, while the object is known
            // alive. The callback below runs on a GStreamer thread and must not
            // touch the pipeline at all; it only forwards plain values and an
            // expiry test that is evaluated back on the Qt thread.
            PublishPipeline *self2 = guard;
            std::weak_ptr<char> alive = self2->m_aliveToken;
            const bool proxied = self2->m_mediaProxyConfigured;
            talq::querySelectedCandidatePair(
                guard->m_webrtcbin, QStringLiteral("PublishPipeline:"),
                [alive, self2, proxied](const talq::SelectedPair &sp) {
                    if (!sp.valid) return;
                    const QString ty = sp.localType;
                    const QString rp = sp.relayProtocol;
                    // "via proxy" only where a proxy could possibly have been
                    // involved: libnice consults it for TURN over TCP/TLS and
                    // nowhere else, so a plain TURN/UDP relay is not proxied
                    // even on a machine that has one configured.
                    const bool via = proxied && sp.relayCouldUseProxy();
                    // qApp outlives every pipeline, so the hop itself is safe;
                    // the token decides whether the receiver still exists, and
                    // it is tested on the receiver's own thread.
                    QMetaObject::invokeMethod(qApp, [alive, self2, ty, rp, via]() {
                        if (alive.expired()) return;
                        emit self2->mediaPathResolved(ty, rp, via);
                    }, Qt::QueuedConnection);
                });
        }
        emit guard->iceStateChanged(stateName);
    }, Qt::QueuedConnection);
}

void PublishPipeline::onIceGatheringStateChanged(GObject *obj, GParamSpec *, gpointer userData)
{
    auto *self = static_cast<PublishPipeline *>(userData);
    GstWebRTCICEGatheringState state;
    g_object_get(obj, "ice-gathering-state", &state, nullptr);
    if (state != GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE) return;
    QPointer<PublishPipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard]() {
        if (!guard) return;
        qDebug() << "PublishPipeline: ICE gathering complete";
        emit guard->iceGatheringComplete();
    }, Qt::QueuedConnection);
}

namespace {
// Heap context for the publisher get-stats promise: ONLY a copy of the
// shared-ptr packets-sent cell — no `self` pointer. The async reply callback
// writes the cell and never touches the PublishPipeline, so a late reply that
// races teardown is harmless (the cell outlives the pipeline). Freed by the
// promise's GDestroyNotify.
struct PubStatsCtx {
    std::shared_ptr<std::atomic<quint64>> cell;
    std::shared_ptr<talq::webrtcStats::Shared> netq;
};
void pubStatsCtxFree(gpointer p) { delete static_cast<PubStatsCtx *>(p); }
} // namespace

void PublishPipeline::pollOutboundRtp()
{
    if (!m_webrtcbin || m_shuttingDown.load()) return;
    // webrtcbin "get-stats" is async: it replies via a GstPromise carrying a
    // GstStructure of all RTC stats. onStatsReady parses it on a GStreamer
    // thread, sums every outbound-rtp leg's packets-sent, and writes the shared
    // cell that CallManager's PublisherStallPolicy reads on the next 2 s tick.
    auto *ctx = new PubStatsCtx{ m_outboundPacketsSent, m_netq };
    GstPromise *promise =
        gst_promise_new_with_change_func(onStatsReady, ctx, pubStatsCtxFree);
    g_signal_emit_by_name(m_webrtcbin, "get-stats", nullptr, promise);

    // 1.0.7 [TXSTATS]: every 10 s on this 2 s tick. The first line comes 10 s after the first poll.
    if (!m_txStatsClock.isValid()) {
        m_txStatsClock.start();
        m_netqElapsed.start();
    } else if (m_txStatsClock.elapsed() >= 10000) {
        m_txStatsClock.restart();
        requestTxStats();
        talq::webrtcStats::Report now;
        { std::lock_guard<std::mutex> lock(m_netq->mx); now = m_netq->report; }
        const qint64 elapsed = m_netqElapsed.restart();
        std::array<QString, 3> wireKbps;
        for (int i = 0; i < 3; ++i) {
            if (!m_vidq->installed[WireL + i].load(std::memory_order_relaxed) || elapsed <= 0) {
                wireKbps[i] = QStringLiteral("n/a");
                continue;
            }
            const quint64 total = m_vidq->wireTotals[i].load(std::memory_order_relaxed);
            wireKbps[i] = total >= m_netqWirePrevious[i]
                ? QString::number((total - m_netqWirePrevious[i]) * 8.0 / elapsed, 'f', 1)
                : QStringLiteral("n/a");
            m_netqWirePrevious[i] = total;
        }
        guint bwe = 0;
        if (m_gccbwe) g_object_get(m_gccbwe, "estimated-bitrate", &bwe, nullptr);
        qInfo().noquote().nospace()
            << "[NETQ] TX audioKbps=" << talq::webrtcStats::kbps(now.txAudio.bytes, m_netqPrevious.txAudio.bytes, elapsed)
            << " audioPackets=" << talq::webrtcStats::delta(now.txAudio.packets, m_netqPrevious.txAudio.packets)
            << " remoteLost=" << talq::webrtcStats::show(now.remoteAudio.lost)
            << " remoteLostDelta=" << talq::webrtcStats::delta(now.remoteAudio.lost, m_netqPrevious.remoteAudio.lost)
            << " remoteJitterMs=" << talq::webrtcStats::millis(now.remoteAudio.jitterSec)
            << " remoteRttMs=" << talq::webrtcStats::millis(now.remoteRttSec)
            << " remoteFractionLost=" << talq::webrtcStats::show(now.remoteFractionLost)
            << " twccBitrateSent=" << talq::webrtcStats::show(now.twccBitrateSent)
            << " twccBitrateRecv=" << talq::webrtcStats::show(now.twccBitrateRecv)
            << " twccPacketsSent=" << talq::webrtcStats::show(now.twccPacketsSent)
            << " twccPacketsRecv=" << talq::webrtcStats::show(now.twccPacketsRecv)
            << " twccLossPct=" << talq::webrtcStats::show(now.twccLossPct)
            << " gccKbps=" << (m_gccbwe ? QString::number(bwe / 1000.0, 'f', 1) : QStringLiteral("n/a"))
            << " valves=" << (m_layers[0].valve ? (m_layers[0].active ? "on" : "off") : "n/a")
            << "/" << (m_layers[1].valve ? (m_layers[1].active ? "on" : "off") : "n/a")
            << "/" << (m_layers[2].valve ? (m_layers[2].active ? "on" : "off") : "n/a")
            << " wireLkbps=" << wireKbps[0] << " wireMkbps=" << wireKbps[1]
            << " wireHkbps=" << wireKbps[2];
        m_netqPrevious = now;
    }
}

namespace {
// [TXSTATS] task context: the shared cell plus the SSRC labels, copied on the Qt thread (the task
// never touches the PublishPipeline). rid points at m_layers' string literals.
struct TxStatsCtx {
    std::shared_ptr<PublishPipeline::TxStatsCell> cell;
    std::array<guint32, 3>      layerSsrc{};   // 0 = no such branch (single-stream builds one)
    std::array<const char *, 3> layerRid{};
    guint32                     audioSsrc = 0;
};
// Once per process, loudly: a stats shape this code does not expect would otherwise leave no
// [TXSTATS] line at all, which reads exactly like "nothing is being sent". Every later 10 s
// request still tries again; only the warning is once.
void txStatsUnavailable(const char *why)
{
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true))
        qWarning() << "PublishPipeline: [TXSTATS] skipped --" << why << "(warned once; later requests retry)";
}
} // namespace

void PublishPipeline::requestTxStats()
{
    // Not from webrtcbin's get-stats (onStatsReady). In 1.28.9 it reports a sink pad's RTP only for
    // the SSRC in that pad's caps (gstwebrtcstats.c: _get_codec_stats_from_pad, then
    // webrtc_stats_get_from_transport_for_one_ssrc), and our video pad's caps come from rtpfunnel,
    // which never carries one: get-stats has the audio SSRC and none of the three layers. (The
    // stall watchdog's packets-sent sum in onStatsReady is therefore the audio leg's -- read from
    // the 1.28.9 sources, not observed.) Its numbers come from what is read here instead: the
    // internal RTPSession's per-source stats, where 1.28.9 also files each receiver-report block
    // under the SSRC it is about (rtp_session_process_rb), so every layer has its own loss and
    // round-trip time. With max-bundle everything is in session 0. Read on GStreamer's pool
    // thread, not here: the session lock is taken for every RTP packet sent.
    if (!m_webrtcbin || m_shuttingDown.load()) return;
    auto *ctx = new TxStatsCtx{ m_txStats, {}, {}, m_audioSsrc };
    for (int i = 0; i < 3; ++i) {
        ctx->layerSsrc[i] = m_layers[i].ssrc;
        ctx->layerRid[i] = m_simulcast ? m_layers[i].rid : "single";   // one non-simulcast branch: not a layer
    }
    gst_element_call_async(m_webrtcbin,
        [](GstElement *webrtc, gpointer user) {
            const TxStatsCtx &ctx = *static_cast<TxStatsCtx *>(user);
            GstElement *rtpbin = gst_bin_get_by_name(GST_BIN(webrtc), "rtpbin");
            if (!rtpbin) { txStatsUnavailable("webrtcbin has no child named rtpbin"); return; }
            GObject *session = nullptr;
            g_signal_emit_by_name(rtpbin, "get-internal-session", 0u, &session);
            gst_object_unref(rtpbin);
            if (!session) { txStatsUnavailable("rtpbin has no RTP session 0"); return; }
            GstStructure *st = nullptr;
            g_object_get(session, "stats", &st, nullptr);
            g_object_unref(session);
            if (!st) { txStatsUnavailable("the RTP session returned no stats"); return; }
            // rtpsession files source-stats only as a GValueArray (deprecated since GLib 2.32, with no
            // GArray form to ask for), so the deprecation is silenced here. The type is named by its
            // function, not G_TYPE_VALUE_ARRAY: that macro warns through a #pragma, which the block
            // below cannot silence.
            GValueArray *srcs = nullptr;
            G_GNUC_BEGIN_IGNORE_DEPRECATIONS
            gst_structure_get(st, "source-stats", g_value_array_get_type(), &srcs, nullptr);
            G_GNUC_END_IGNORE_DEPRECATIONS
            gst_structure_free(st);
            if (!srcs) { txStatsUnavailable("the RTP session stats have no source-stats"); return; }
            std::lock_guard<std::mutex> lk(ctx.cell->mx);
            bool anyInternal = false;
            for (guint i = 0; i < srcs->n_values; ++i) {
                const GstStructure *s = gst_value_get_structure(&srcs->values[i]);
                gboolean internal = FALSE;
                guint ssrc = 0;
                if (!s || !gst_structure_get_boolean(s, "internal", &internal) || !internal
                    || !gst_structure_get_uint(s, "ssrc", &ssrc))
                    continue;   // a remote source (Janus), not one we send
                anyInternal = true;
                guint64 sent = 0;
                guint nack = 0, pli = 0;
                gst_structure_get_uint64(s, "packets-sent", &sent);
                gst_structure_get_uint(s, "recv-nack-count", &nack);   // NACK messages about this SSRC
                gst_structure_get_uint(s, "recv-pli-count", &pli);
                // The newest receiver-report block about this SSRC (Janus's view of our uplink).
                // packets-lost is cumulative and signed; fraction-lost is /256 over the RR's own
                // interval; round-trip is 16.16 s, 0 until Janus has echoed one of our SRs.
                gboolean haveRb = FALSE;
                gint lost = 0;
                guint fraction = 0, rtt1616 = 0;
                gst_structure_get_boolean(s, "have-rb", &haveRb);
                if (haveRb) {
                    gst_structure_get_int(s, "rb-packetslost", &lost);
                    gst_structure_get_uint(s, "rb-fractionlost", &fraction);
                    gst_structure_get_uint(s, "rb-round-trip", &rtt1616);
                }
                PublishPipeline::TxStatsCell::Prev &prev = ctx.cell->prev[ssrc];
                const quint64 dSent = sent - qMin<quint64>(sent, prev.sent);
                const quint32 dNack = nack - qMin<quint32>(nack, prev.nack);
                const quint32 dPli  = pli - qMin<quint32>(pli, prev.pli);
                const qint64  dLost = qint64(lost) - prev.lost;
                prev = PublishPipeline::TxStatsCell::Prev{ sent, nack, pli, qint64(lost) };
                // Quiet only when nothing moved: an SSRC that sent, or was NACKed or reported
                // lossy, always gets its line, so a missing layer means a layer not sending.
                if (dSent == 0 && dNack == 0 && dPli == 0 && dLost == 0) continue;
                QByteArray label;
                for (int l = 0; l < 3; ++l)
                    if (ctx.layerSsrc[l] && ctx.layerSsrc[l] == ssrc) label = QByteArray("video ") + ctx.layerRid[l];
                if (label.isEmpty()) label = (ssrc == ctx.audioSsrc) ? QByteArray("audio") : QByteArray("other");
                QDebug line = qInfo().nospace().noquote();
                line << "[TXSTATS] " << label.constData() << " ssrc=" << ssrc
                     << " sent=" << sent << "(+" << dSent << ")"
                     << " nack=" << nack << "(+" << dNack << ")"
                     << " pli=" << pli << "(+" << dPli << ")";
                if (!haveRb) {
                    line << " rr=none";
                } else {
                    line << " rr lost=" << lost << "(" << (dLost >= 0 ? "+" : "") << dLost << ")"
                         << " fraction=" << QString::number(fraction * 100.0 / 256.0, 'f', 1) << "%";
                    if (rtt1616) line << " rtt=" << qRound(rtt1616 * 1000.0 / 65536.0) << "ms";
                    else         line << " rtt=?";
                }
            }
            G_GNUC_BEGIN_IGNORE_DEPRECATIONS
            g_value_array_free(srcs);
            G_GNUC_END_IGNORE_DEPRECATIONS
            if (!anyInternal) txStatsUnavailable("session 0 lists none of our own (internal) sources");
        },
        ctx,
        [](gpointer user) { delete static_cast<TxStatsCtx *>(user); });
}

void PublishPipeline::onStatsReady(GstPromise *promise, gpointer userData)
{
    // Runs on a GStreamer thread. Touches ONLY the shared cell (which outlives
    // the pipeline) — never `this` — so a late reply during teardown is safe.
    auto *ctx = static_cast<PubStatsCtx *>(userData);
    std::shared_ptr<std::atomic<quint64>> cell = ctx->cell;

    const GstStructure *reply = gst_promise_get_reply(promise);
    if (reply) {
        auto report = talq::webrtcStats::parse(reply);
        std::lock_guard<std::mutex> lock(ctx->netq->mx);
        ctx->netq->report = report;
    }
    guint64 sumPacketsSent = 0;
    bool found = false;
    bool sawOutboundRtp = false;
    if (reply) {
        // TALQ_DEBUG_STATS=1: the raw reply, the first and the 8th (~16 s in, once
        // media flows), so a parser is written against what this build really says.
        if (const char *dbg = std::getenv("TALQ_DEBUG_STATS"); dbg && *dbg == '1') {
            static std::atomic<int> replies{0};
            if (const int nth = ++replies; nth == 1 || nth == 8) {
                gchar *s = gst_structure_to_string(reply);
                qDebug().noquote() << "PublishPipeline: get-stats reply #" + QString::number(nth) + " ="
                                   << s;
                g_free(s);
            }
        }
        // The report is a flat structure whose fields are themselves
        // GstStructures, one per stat object. SUM packets-sent across EVERY
        // outbound-rtp entry (audio + each simulcast layer): a single layer's
        // BWE valve close must NOT read as a stall, only ALL legs going quiet.
        const int n = gst_structure_n_fields(reply);
        for (int i = 0; i < n; ++i) {
            const gchar *name = gst_structure_nth_field_name(reply, i);
            const GValue *val = gst_structure_get_value(reply, name);
            if (!val || !GST_VALUE_HOLDS_STRUCTURE(val)) continue;
            const GstStructure *s = static_cast<const GstStructure *>(
                g_value_get_boxed(val));
            if (!s) continue;
            GstWebRTCStatsType type;
            if (gst_structure_get(s, "type", GST_TYPE_WEBRTC_STATS_TYPE, &type, nullptr)
                && type == GST_WEBRTC_STATS_OUTBOUND_RTP) {
                sawOutboundRtp = true;
                guint64 ps = 0;
                if (gst_structure_get_uint64(s, "packets-sent", &ps)) {
                    sumPacketsSent += ps;
                    found = true;
                }
            }
        }
    }
    gst_promise_unref(promise);

    if (found) {
        cell->store(sumPacketsSent, std::memory_order_relaxed);
    } else if (sawOutboundRtp) {
        // An outbound-rtp object exists but its packets-sent could not be read:
        // a stat-shape mismatch on this libgstwebrtc would leave the watchdog
        // silently INERT (never sees packets rise -> never arms -> never fires).
        // Surface once, loudly, so it is caught rather than a silent no-op.
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true))
            qWarning() << "PublishPipeline: outbound-rtp stat has no readable "
                          "packets-sent — publisher stall watchdog is INERT "
                          "(libgstwebrtc stat-shape mismatch)";
    }
}

GstFlowReturn PublishPipeline::onPreviewSample(GstAppSink *sink, gpointer userData)
{
    auto *self = static_cast<PublishPipeline *>(userData);
    // Gated RCA logging — TALQ_DEBUG_PIPELINE=1. See note in enableCamera.
    if (const char *dbg = std::getenv("TALQ_DEBUG_PIPELINE"); dbg && *dbg == '1') {
        static std::atomic<int> count{0};
        const int n = ++count;
        if (n <= 5 || n % 100 == 0) {
            if (FILE *f = std::fopen("C:/temp/talq-pipe.log", "a")) {
                std::fprintf(f, "onPreviewSample n=%d self=%p\n", n, (void*)self);
                std::fclose(f);
            }
        }
    }
    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;

    // 0.52.13 — bump the frame-PROGRESS counter the stall-aware watchdog reads.
    // Do NOT stop the watchdog here: it now self-manages via progress, so a single
    // leaked frame can no longer cancel recovery of a subsequent stall (the exact
    // signature of the Intel MF/D3D-during-share freeze). Atomic; cheap.
    self->m_camFrameCount.fetch_add(1, std::memory_order_relaxed);
    self->m_camFirstFrameSeen.store(true, std::memory_order_relaxed);
    // First frame since the camera (re)started: tell CallManager on the main
    // thread. The load keeps the per-frame cost a plain read.
    if (self->m_camFramesNoticePending.load(std::memory_order_relaxed)
        && self->m_camFramesNoticePending.exchange(false)) {
        QPointer<PublishPipeline> g(self);
        QMetaObject::invokeMethod(self, [g]() {
            if (g && g->m_cameraEnabled) emit g->cameraFramesFlowing();
        }, Qt::QueuedConnection);
    }

    // #20 Phase 3.3b — the BG engine now runs UPSTREAM of m_tee (in
    // onBgSample), so by the time pixels reach the preview branch they
    // are already the processed BGRx the receivers will see. Self-PiP
    // is therefore a straight feedFrame of whatever came off the tee:
    // identical to the legacy pre-3.3a path, no per-frame map / Qt-hop
    // / QImage conversion required.
    // Bounded hand-off — see FrameHandoff.h. Self-preview frames are posted at
    // camera rate; unbounded they pile up alongside the remote-video and
    // share-preview paths on a main thread that has stopped keeping up.
    if (!self->m_previewHandoff.tryAcquire()) {
        gst_sample_unref(sample);
        const long long d = self->m_previewHandoff.dropped();
        if (talq::FrameHandoffGate::isLogWorthy(d))
            qWarning() << "PublishPipeline: self-preview behind — dropped" << d
                       << "frame(s) to bound memory";
        return GST_FLOW_OK;
    }
    QPointer<PublishPipeline> guard(self);
    talq::leak::previewPosted.fetch_add(1, std::memory_order_relaxed);
    QMetaObject::invokeMethod(self, [guard, sample]() {
        if (guard) {
            if (guard->m_localVideoProvider)
                guard->m_localVideoProvider->feedFrame(sample);
            guard->m_previewHandoff.release();
        }
        gst_sample_unref(sample);
        talq::leak::previewDelivered.fetch_add(1, std::memory_order_relaxed);
    }, Qt::QueuedConnection);

    return GST_FLOW_OK;
}

// #20 Phase 3.3b — bridge appsink callback.
// Sits between m_videoCapsFilter and m_tee. Every captured camera frame
// passes here BEFORE the encoder/preview branches. Two regimes:
//
//   Off-mode (engine null or Mode::None): zero-cost push-through. We
//   keep the original GstBuffer and forward it to m_bgAppsrc — same
//   pixels, same PTS+duration, no engine, no Qt-thread hop.
//
//   On-mode  (Blur / Image): call BackgroundEngine::processFrame on this
//   streaming thread. As of 0.40.1 the engine internally routes the
//   work to its own worker QThread (BackgroundWorker) so we briefly
//   block on the worker — never on Qt main. The 0.40.0 stable hopped
//   to Qt main via BlockingQueuedConnection and could deadlock the UI
//   when Qt main needed the GST stream lock during call setup.
//
// PTS preservation is critical — both rtpgccbwe (BWE pacing) and the
// receiver-side jitter buffer use it to detect timing drift. Anything
// other than verbatim original timestamps will look like a wandering
// clock and confuse rate control.
GstFlowReturn PublishPipeline::onBgSample(GstAppSink *sink, gpointer userData)
{
    auto *self = static_cast<PublishPipeline *>(userData);
    // Gated RCA logging — TALQ_DEBUG_PIPELINE=1. See note in enableCamera.
    if (const char *dbg = std::getenv("TALQ_DEBUG_PIPELINE"); dbg && *dbg == '1') {
        static std::atomic<int> count{0};
        const int n = ++count;
        if (n <= 5 || n % 100 == 0) {
            if (FILE *f = std::fopen("C:/temp/talq-pipe.log", "a")) {
                std::fprintf(f, "onBgSample n=%d self=%p\n", n, (void*)self);
                std::fclose(f);
            }
        }
    }
    if (!self) return GST_FLOW_ERROR;
    if (self->m_shuttingDown.load(std::memory_order_relaxed)) {
        // Drain so the streaming thread doesn't back up while the
        // pipeline is tearing down.
        if (GstSample *drop = gst_app_sink_try_pull_sample(sink, 0))
            gst_sample_unref(drop);
        return GST_FLOW_OK;
    }

    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;
    GstBuffer *inBuf = gst_sample_get_buffer(sample);
    if (!inBuf) { gst_sample_unref(sample); return GST_FLOW_OK; }

    const bool engineOn = self->m_backgroundEngine
        && self->m_backgroundEngine->mode() != BackgroundEngine::Mode::None;

    GstAppSrc *src = GST_APP_SRC(self->m_bgAppsrc);
    if (!src) { gst_sample_unref(sample); return GST_FLOW_ERROR; }

    // ---------- Off-mode: zero-allocation push-through ----------
    if (!engineOn) {
        // 0.40.13 — push_SAMPLE not push_buffer. The appsrc's static
        // caps property is "video/x-raw,format=BGRx" with NO width /
        // height / framerate; push_buffer leaves those caps in place
        // downstream, so the preview-convert and preview-appsink see
        // unbounded caps and either fixate to garbage or never get a
        // useful caps event at all (this is why onPreviewSample never
        // fires in release builds). push_sample forwards the sample's
        // full caps (the camera's actual BGRx + concrete dims +
        // framerate), letting downstream negotiate cleanly. Same
        // ownership model: push_sample is transfer-none, we unref
        // the sample after.
        GstFlowReturn fr = gst_app_src_push_sample(src, sample);
        gst_sample_unref(sample);
        self->m_bgBridgeFramesPassThrough.fetch_add(1, std::memory_order_relaxed);
        talq::leak::bgPassThrough.fetch_add(1, std::memory_order_relaxed);
        return fr;
    }

    // ---------- On-mode: GL compositor round-trip ----------
    // 0.60.5 — time the WHOLE on-mode section. This is the true cost of the
    // BG bridge to the camera's streaming thread (map + copy + engine + push),
    // and therefore the true duration of the GST_PAD_STREAM_LOCK hold. It is
    // the number that decides whether this path can freeze the app, and until
    // 0.60.5 nothing anywhere in the background path was timed at all — which
    // is precisely why the freeze survived three releases as a theory.
    QElapsedTimer bridgeTimer;
    bridgeTimer.start();
    struct BridgeTimerScope {
        QElapsedTimer &t;
        ~BridgeTimerScope() {
            talq::bg::Stats::record(talq::bg::Stats::BridgeTotal,
                                    t.nsecsElapsed() / 1000);
        }
    } bridgeScope{bridgeTimer};   // records on EVERY return path below

    // Snapshot caps + wrap the BGRx pixels into a QImage for the engine
    // (zero-copy since 0.60.6 — see the BgFrameHold note below).
    GstCaps *caps = gst_sample_get_caps(sample);
    GstStructure *s = caps ? gst_caps_get_structure(caps, 0) : nullptr;
    int width = 0, height = 0;
    const gchar *format = s ? gst_structure_get_string(s, "format") : nullptr;
    if (s) { gst_structure_get_int(s, "width", &width); gst_structure_get_int(s, "height", &height); }

    if (!format || g_strcmp0(format, "BGRx") != 0 || width <= 0 || height <= 0) {
        // Caps shifted off BGRx — push the original sample through so
        // downstream still sees concrete caps with dims (BG-blur OFF
        // path uses the same trick; see comment there). Surface once.
        if (!self->m_previewEngineDegraded.exchange(true, std::memory_order_relaxed)) {
            qWarning() << "PublishPipeline: BG bridge sees non-BGRx caps "
                          "(" << (format ? format : "<null>") << "); push-through fallback";
        }
        GstFlowReturn fr = gst_app_src_push_sample(src, sample);
        gst_sample_unref(sample);
        return fr;
    }

    GstClockTime pts = GST_BUFFER_PTS(inBuf);
    GstClockTime dts = GST_BUFFER_DTS(inBuf);
    GstClockTime dur = GST_BUFFER_DURATION(inBuf);

    // 0.60.6 — ZERO-COPY into the engine. This used to `wrap.copy()` every
    // frame (3.7 MB at 720p, 30×/s) purely so the buffer could be unmapped
    // before returning. Instead the QImage now OWNS the mapped sample via a
    // cleanup function: unmap + unref run when the last QImage ref drops
    // (worker thread after compose, or this thread when the mailbox
    // overwrites a dropped frame — GstBuffer/GstSample are unref-safe from
    // any thread). At most two camera buffers are held at once (mailbox
    // input slot + the worker's in-flight frame), for one worker period;
    // the mailbox slots are cleared at every reset/release, so no buffer
    // outlives a producer boundary. The const-data QImage ctor keeps the
    // image read-only — any write attempt detaches a copy first, so the
    // engine can never scribble on a live GStreamer buffer.
    struct BgFrameHold { GstSample *sample; GstBuffer *buf; GstMapInfo map; };
    QImage rgbaSnapshot;
    {
        GstMapInfo map;
        if (!gst_buffer_map(inBuf, &map, GST_MAP_READ)) {
            // Map failed — push the original sample through with caps.
            GstFlowReturn fr = gst_app_src_push_sample(src, sample);
            gst_sample_unref(sample);
            return fr;
        }
        if (qint64(map.size) < qint64(width) * height * 4) {
            gst_buffer_unmap(inBuf, &map);
            GstFlowReturn fr = gst_app_src_push_sample(src, sample);
            gst_sample_unref(sample);
            return fr;
        }
        auto *hold = new BgFrameHold{sample, inBuf, map};
        rgbaSnapshot = QImage(
            static_cast<const uchar *>(map.data), width, height, width * 4,
            QImage::Format_RGB32,
            [](void *p) {
                auto *h = static_cast<BgFrameHold *>(p);
                gst_buffer_unmap(h->buf, &h->map);
                gst_sample_unref(h->sample);
                delete h;
            },
            hold);
    }
    // Keep `caps` valid until after we build outSample: gst_sample_get_caps
    // returns a borrowed pointer, so take our own ref. The sample itself now
    // belongs to rgbaSnapshot's cleanup (no unref here — see above).
    GstCaps *outCaps = gst_caps_ref(caps);

    // 0.40.1 — BackgroundEngine::processFrame is thread-safe and routes the
    // work to its own worker thread, so we call it directly from this
    // GStreamer streaming thread with no Qt-main hop. The 0.40.0 stable used
    // Qt::BlockingQueuedConnection to Qt main here, which deadlocked the UI
    // whenever Qt main needed the GST stream lock during call setup (task #32).
    //
    // 0.60.5 — and it no longer blocks on the WORKER either. We are inside a
    // GstAppSink callback holding the camera pad's GST_PAD_STREAM_LOCK; until
    // 0.60.4 this call parked here for the whole segment()+composite round
    // trip (measured p50 58 ms / max 579 ms per frame at 720p on an idle Iris
    // Xe), pinning that lock and transitively wedging every Qt-main
    // gst_element_set_state() on the camera. processFrame now submits and
    // returns whatever composite is ready. See BackgroundEngine.h.
    QImage processed;
    if (BackgroundEngine *engine = self->m_backgroundEngine) {
        processed = engine->processFrame(rgbaSnapshot);
    } else {
        processed = rgbaSnapshot;
    }

    if (processed.isNull() || processed.width() != width || processed.height() != height) {
        // The engine could not produce a usable frame. We reached this branch
        // only because a background is ON (engineOn, above), so we must NOT
        // fall back to `rgbaSnapshot` — that is the user's real, sharp,
        // fully-decodable room, and pushing it here sends it through the tee
        // to the encoder and out to every peer and every recorder. That is
        // what this code did through 0.60.4.
        //
        // DROP the frame instead. The receiver holds its last picture for
        // 33 ms; the engine's own mosaic fallback covers every case it can
        // see, so landing here at all means something is badly wrong (a
        // resolution change mid-flight is the benign one). Latency is
        // cosmetic; a leaked frame is unrecoverable.
        if (!self->m_bgLeakGuardWarned.exchange(true, std::memory_order_relaxed)) {
            qWarning() << "PublishPipeline: BG engine returned an unusable frame while a "
                          "background is ON (got"
                       << (processed.isNull() ? QSize() : processed.size())
                       << "want" << QSize(width, height)
                       << ") — DROPPING the frame rather than sending the raw camera";
        }
        self->m_bgBridgeFramesDropped.fetch_add(1, std::memory_order_relaxed);
        gst_caps_unref(outCaps);
        return GST_FLOW_OK;
    }
    if (processed.format() != QImage::Format_RGB32) {
        // Engine should already return BGRx-aliased RGB32, but be safe.
        processed.convertTo(QImage::Format_RGB32);
    }

    // 0.60.6 — ZERO-COPY out. The composite's pixels are wrapped, not
    // copied: a heap QImage (shallow, refcount +1) keeps them alive until
    // the last downstream element unrefs the buffer, however long the
    // encoder queue holds it. GST_MEMORY_FLAG_READONLY is load-bearing —
    // the mailbox re-serves the SAME QImage while the worker is behind
    // (that is the designed all-skip-P-frame behaviour), so an in-place
    // writer downstream would corrupt a frame other consumers still hold;
    // READONLY forces any such element through gst_buffer_make_writable's
    // copy instead. The pre-0.60.6 line-by-line memcpy survives as the
    // fallback for a padded-stride QImage, which none of the three
    // producers (compositor readback, mosaic, 32-bit QImage ctors — all
    // width*4) actually emit.
    const gsize bytes = gsize(width) * height * 4;
    GstBuffer *outBuf = nullptr;
    if (processed.bytesPerLine() == qsizetype(width) * 4) {
        auto *ref = new QImage(processed);
        outBuf = gst_buffer_new_wrapped_full(
            GST_MEMORY_FLAG_READONLY,
            const_cast<uchar *>(ref->constBits()), bytes, 0, bytes,
            ref, [](gpointer p) { delete static_cast<QImage *>(p); });
        if (!outBuf) delete ref;
    }
    if (!outBuf) {
        outBuf = gst_buffer_new_allocate(nullptr, bytes, nullptr);
        if (!outBuf) { gst_caps_unref(outCaps); return GST_FLOW_ERROR; }  // 1.0 audit: was leaking outCaps
        GstMapInfo om;
        if (!gst_buffer_map(outBuf, &om, GST_MAP_WRITE)) {
            gst_buffer_unref(outBuf);
            gst_caps_unref(outCaps);   // 1.0 audit: was leaking outCaps on this error path
            return GST_FLOW_ERROR;
        }
        // QImage::bits() may have row padding; copy line-by-line to
        // honour the appsrc's tight BGRx stride (width*4).
        const int srcStride = processed.bytesPerLine();
        const int rowBytes  = width * 4;
        const uchar *srcPtr = processed.constBits();
        guint8 *dstPtr      = om.data;
        for (int y = 0; y < height; ++y) {
            memcpy(dstPtr + y * rowBytes, srcPtr + y * srcStride, rowBytes);
        }
        gst_buffer_unmap(outBuf, &om);
    }
    GST_BUFFER_PTS(outBuf)      = pts;
    GST_BUFFER_DTS(outBuf)      = dts;
    GST_BUFFER_DURATION(outBuf) = dur;

    // 0.40.14 — push_SAMPLE not push_buffer. Same fix as the off-mode
    // path: bg-appsrc's static caps have no width/height, so push_buffer
    // leaves downstream negotiating against unbounded caps. Constructing
    // a sample with the actual input caps (BGRx + concrete dims) makes
    // downstream see proper caps and the preview branch fires. In the
    // field, PiP was black on 0.40.13 because BG-blur was ON, hitting this
    // path — the 0.40.13 fix only covered the off-mode path.
    GstSample *outSample = gst_sample_new(outBuf, outCaps, nullptr, nullptr);
    gst_buffer_unref(outBuf);     // sample owns its ref
    gst_caps_unref(outCaps);      // sample owns its ref
    GstFlowReturn fr = gst_app_src_push_sample(src, outSample);
    gst_sample_unref(outSample);
    self->m_bgBridgeFramesProcessed.fetch_add(1, std::memory_order_relaxed);
    return fr;
}

GstElement *PublishPipeline::onRequestAuxSender(GstElement *, GObject *,
                                                gpointer userData)
{
    auto *self = static_cast<PublishPipeline *>(userData);
    if (self->m_shuttingDown.load()) return nullptr;
    GstElement *gcc = gst_element_factory_make("rtpgccbwe", nullptr);
    if (!gcc) {
        qWarning() << "PublishPipeline: rtpgccbwe unavailable — encoder "
                      "stays at fixed bitrate";
        return nullptr;
    }
    // GCC floor for the camera publish path. History:
    //   0.30.x      300k — too low, gave the *hypothesis* that encoder
    //                       starvation caused the field 30/10 dup-pad chop.
    //   0.31.0/0.31.1 1.2M — shipped on that hypothesis; snow-proxy passed
    //                       at this floor, but field evidence later showed
    //                       the chop was actually camera-mode drift
    //                       (cleared on TalQ restart), not the floor —
    //                       and 1.2M is too high as a minimum for
    //                       moderate uplinks: it clamps GCC above what
    //                       the wire can carry, so excess bytes drop and
    //                       the receiver sees decoder artifacts even
    //                       though distinct ≈ delivered (a field case).
    //   0.31.2+      600k — libwebrtc / usual call-app 720p30 floor: enough
    //                       to encode moving content at acceptable
    //                       quality, low enough that a marginal uplink
    //                       doesn't sustain constant loss. GCC remains
    //                       free to ramp up to m_maxBitrate when the
    //                       link allows.
    // Ceiling = server video cap. Seed the estimate with our start bitrate
    // (treated as the target until feedback arrives). guint props.
    g_object_set(gcc,
                 "min-bitrate", (guint)600000,
                 "max-bitrate", (guint)self->m_maxBitrate,
                 "estimated-bitrate", (guint)self->m_initBitrate,
                 nullptr);
    g_signal_connect(gcc, "notify::estimated-bitrate",
                     G_CALLBACK(onGccBitrate), self);
    self->m_gccbwe = gcc;
    qInfo().nospace() << "PublishPipeline: rtpgccbwe attached (min 600k, max "
                      << self->m_maxBitrate << ", start "
                      << self->m_initBitrate << ")";
    return gcc;  // webrtcbin takes ownership
}

void PublishPipeline::setScreenShareSuppression(bool on)
{
    if (on == m_screenShareSuppress) return;
    m_screenShareSuppress = on;
    // Apply the new effective ceiling to the live valves NOW (don't wait for the
    // next BWE tick). On a not-yet-started pipeline the valves are null, so this
    // is a no-op and start()'s build-time gate (effectiveLayerCeiling) applies.
    const int ceil = effectiveLayerCeiling();
    setLayerActive(1, ceil >= 1);
    setLayerActive(2, ceil >= 2);
    qInfo().nospace() << "PublishPipeline: screen share "
                      << (on ? "active -> camera simulcast LOW only"
                             : "ended -> camera simulcast restored")
                      << " (ceiling " << ceil << ", tier cap "
                      << m_loadCapMaxLayer << ")";
    // When un-suppressing, the next onGccBitrate tick re-confirms m/h against
    // the live network estimate; the optimistic re-open above is corrected then.
}

void PublishPipeline::setLayerActive(int i, bool on)
{
    if (i < 0 || i >= (int)m_layers.size()) return;
    auto &L = m_layers[i];
    if (L.active == on) return;
    if (L.valve) g_object_set(L.valve, "drop", on ? FALSE : TRUE, nullptr);
    L.active = on;
    qInfo().nospace() << "PublishPipeline: simulcast layer '" << L.rid
                      << "' -> " << (on ? "ACTIVE" : "MUTED")
                      << " (BWE gate)";
}

void PublishPipeline::applyBweToLayers(int estimateBps)
{
    // 0.52.6 — a 0 / non-positive estimate means GCC has NO estimate yet (RTCP
    // feedback hasn't flowed, or the receiver isn't reporting transport-cc for our
    // send) — it does NOT mean "0 bandwidth". onGccBitrate already early-returns on
    // est==0, so a 0 here only ever arrives from setLoadCaps()/setScreenShareSuppression()
    // re-gating with the last-known estimate that was NEVER set. Treat it as FULL
    // bandwidth so the BWE gate doesn't MUTE every upper layer down to 180p on a
    // perfectly healthy link that merely hasn't fed back (field 0.52.5: Kalin's GCC
    // read 0 the whole call → setLoadCaps→applyBweToLayers(0) muted h+m even with the
    // load-floor holding ceil 2, so he sent 180p; then both ends collapsed). The
    // effectiveLayerCeiling (tier/load-floor/screen-share) still caps above this and
    // m_maxBitrate still caps the encoder bytes; a REAL >0 estimate gates normally.
    if (estimateBps <= 0)
        estimateBps = m_originalMaxBitrate > 0 ? m_originalMaxBitrate : 9'000'000;
    m_lastBweEstimateBps = estimateBps;   // remembered so a load-ceiling change re-gates
    // Threshold rationale: each layer's effective wire cost exceeds its
    // nominal target by ~25% (RTP/RTCP overhead, FEC pacing slack).
    // Sums-of-active-layers we want to fit under: l alone ~200k,
    // l+m ~800k, l+m+h ~3 700k. Close-thresholds chosen below the next
    // sum-up; reopen with +200k hysteresis.
    constexpr int kCloseH      = 1'800'000;
    constexpr int kCloseM      =   600'000;
    constexpr int kHysteresis  =   200'000;
    // 0.51.14 anti-flap: an estimate hovering near a threshold flipped a layer
    // ACTIVE/MUTED every few seconds (each flip = keyframe + visible quality
    // jump). The gate DROPS fast but only RE-ADDS after the estimate stays above
    // re-open this long. See BweLayerGate.h. (A tester's ~1.9 Mbps field repro.)
    // 0.52.4: the dwell is now HEADROOM-SCALED (bweReopenDwellMs) — a flat 4 s
    // latched the high layer off for seconds after a single dip on a healthy LAN
    // ("stuck at 180p, won't climb back"); near a threshold it stays the full 4 s.
    if (!m_bweClock.isValid()) m_bweClock.start();
    const long long now    = m_bweClock.elapsed();
    const long long dwellH = talq::bweReopenDwellMs(estimateBps, kCloseH);
    const long long dwellM = talq::bweReopenDwellMs(estimateBps, kCloseM);

    // Effective cap = MIN(network, encode-load): a layer sends only if BOTH the
    // BWE estimate AND the encode-load cap (m_loadCapMaxLayer) allow it, so the
    // CPU veto can't be overridden by a healthy network estimate.
    const int ceil = effectiveLayerCeiling();   // tier cap AND screen-share overlay
    // Keep the gate's notion of 'active' in sync with the real valve state —
    // other axes (screen-share suppression, load ceiling) also flip layers.
    m_bweGate[2].active = m_layers[2].active;
    m_bweGate[1].active = m_layers[1].active;
    const bool wantH = talq::bweGateLayer(m_bweGate[2], estimateBps, kCloseH,
                                          kHysteresis, ceil >= 2, now, dwellH);
    const bool wantM = talq::bweGateLayer(m_bweGate[1], estimateBps, kCloseM,
                                          kHysteresis, ceil >= 1, now, dwellM);

    // Log the estimate exactly when a layer flips (low-noise; setLayerActive
    // also logs the rid). Makes the next field log show the gate's behavior +
    // confirm the dwell tamed the flap.
    if (wantH != m_layers[2].active || wantM != m_layers[1].active) {
        qInfo().nospace() << "PublishPipeline: BWE gate @ " << (estimateBps / 1000)
                          << " kbps -> H=" << wantH << " M=" << wantM
                          << " (ceil " << ceil << ", reopen-dwell H="
                          << dwellH << " M=" << dwellM << "ms)";
    }
    // 'l' always stays on — our minimum-viable channel.
    setLayerActive(2, wantH);
    setLayerActive(1, wantM);

    // 0.52.5 — sender-visible floor signal. Edge-triggered: are we pinned at the
    // capability floor because load/BWE wanted us LOWER than it? Only meaningful
    // when the floor is an actual cap (m_layerFloor < 2 → a non-Capable/software
    // box); a Capable HW box floors at 2 and never trips this.
    const bool atFloor = (m_layerFloor < 2) && !m_screenShareSuppress
                       && (qMin(m_loadCapMaxLayer, m_dynLoadCeiling) < m_layerFloor);
    if (atFloor != m_sendFlooredLatch) {
        m_sendFlooredLatch = atFloor;
        emit sendQualityFloored(atFloor);
    }
}

void PublishPipeline::setLoadCaps(int layerCeiling, int fps)
{
    layerCeiling = qBound(0, layerCeiling, 2);
    fps          = qBound(10, fps, 60);

    if (layerCeiling != m_dynLoadCeiling) {
        m_dynLoadCeiling = layerCeiling;
        // Re-gate the valves under the new ceiling now (don't wait for the next
        // GCC tick). applyBweToLayers MINs the network estimate with
        // effectiveLayerCeiling(), so a tighter ceiling closes h/m immediately
        // and a looser one re-opens only as far as the last estimate allows.
        applyBweToLayers(m_lastBweEstimateBps);
    }
    if (fps != m_loadFps) {
        m_loadFps = fps;
        applySharedFramerate(fps);
    }
}

void PublishPipeline::applySharedFramerate(int fps)
{
    // DISABLED (0.51.5). The old body retargeted m_sharedCaps' framerate live on
    // the assumption that "framerate is timing metadata, the encoders won't
    // reconfigure." That assumption is FALSE on this pipeline: setting the shared
    // capsfilter to a new framerate forces a renegotiation the encoder branch
    // can't satisfy, and it threw NOT_NEGOTIATED (-4) on pub-dummyvideo /
    // bg-appsrc / enc-queue, WEDGING the whole video path → the camera froze on
    // BOTH ends (and the wedged-but-still-fed bg-appsrc was the memory leak fixed
    // in 0.51.4). Proven from Kalin's and a tester's log: "load controller set send
    // framerate 20 fps" was immediately followed by those three NOT_NEGOTIATED
    // errors. The encode-load controller now sheds via simulcast LAYERS only
    // (setLayerActive → valve drop, which renegotiates nothing). A real fps knob
    // would use videorate's `max-rate` property against a non-fixed-framerate
    // capsfilter (no caps renegotiation); deferred until it can be live-tested.
    //
    // C2/#29 — that knob, implemented. With TALQ_FPS_ADAPT=1 the framerate caps
    // were built as a RANGE [1,30], so setting the shared videorate's max-rate
    // drops frames within the range — NO caps renegotiation, no NOT_NEGOTIATED.
    // Default-OFF (caps stay fixed 30/1) so this ships dormant for field
    // validation before becoming default-on; when off we no-op (layer-shed only).
    // max-rate=0 disables the cap (full ~30 fps).
    if (!m_fpsAdaptActive || !m_sharedRate) { Q_UNUSED(fps); return; }
    const int maxRate = (fps > 0 && fps < 30) ? fps : 0;
    g_object_set(m_sharedRate, "max-rate", maxRate, nullptr);
    qInfo() << "PublishPipeline: send-FPS adapt -> videorate max-rate" << maxRate;
}

GstPadProbeReturn PublishPipeline::onEncodeProbe(GstPad *, GstPadProbeInfo *info,
                                                 gpointer user)
{
    // Runs on a GStreamer streaming thread. Touches ONLY the shared cell (which
    // outlives the pipeline) — never `this`. The constrained-baseline encoders
    // emit no B-frames, so a frame's sink→src delta ≈ its encode latency.
    auto *c = static_cast<EncProbeCtx *>(user);
    if (!c || !(GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER))
        return GST_PAD_PROBE_OK;
    if (c->layer < 0 || c->layer >= (int)c->cell->sinkNs.size())
        return GST_PAD_PROBE_OK;
    const long long now = (long long)g_get_monotonic_time() * 1000;   // µs → ns
    if (!c->isSrc) {
        c->cell->sinkNs[c->layer].store(now, std::memory_order_relaxed);
    } else {
        const long long in = c->cell->sinkNs[c->layer].load(std::memory_order_relaxed);
        if (in > 0) {
            const long long d = now - in;
            // Ignore >500 ms deltas: those are queue stalls / first-frame warmup,
            // not encode cost, and would spike the usage falsely.
            if (d > 0 && d < 500000000LL)
                c->cell->busyNs.fetch_add(d, std::memory_order_relaxed);
        }
        // Send-fps badge: layer 0 is always active (the only branch in solo
        // mode), so it alone counts encoded frames for the measured send fps.
        if (c->layer == 0)
            c->cell->framesEncoded.fetch_add(1, std::memory_order_relaxed);
    }
    return GST_PAD_PROBE_OK;
}

double PublishPipeline::encodeUsage()
{
    const long long now  = (long long)g_get_monotonic_time() * 1000;
    const long long busy = m_encodeLoad->busyNs.exchange(0, std::memory_order_relaxed);
    const long long wall = (m_encodeLoadLastReadNs > 0) ? (now - m_encodeLoadLastReadNs) : 0;
    m_encodeLoadLastReadNs = now;
    if (wall <= 0) return 0.0;
    const double u = double(busy) / double(wall);
    return u < 0.0 ? 0.0 : u;
}

int PublishPipeline::sendFps()
{
    // Same monotonic clock as encodeUsage() (g_get_monotonic_time(), µs -> ns).
    // DRAINS the layer-0 frame counter — call exactly once per stats tick.
    const long long now    = (long long)g_get_monotonic_time() * 1000;
    const long long frames = m_encodeLoad->framesEncoded.exchange(0, std::memory_order_relaxed);
    const long long elapsed = (m_sendFpsLastReadNs > 0) ? (now - m_sendFpsLastReadNs) : 0;
    m_sendFpsLastReadNs = now;
    return talq::fpsFromCount(frames, elapsed);
}

GstPadProbeReturn PublishPipeline::onEncQueueProbe(GstPad *, GstPadProbeInfo *info,
                                                   gpointer user)
{
    // Runs on a GStreamer streaming thread (bg-appsrc's for the sink pad, the queue's own for the
    // src pad). Touches ONLY the shared cell, never `this`: one relaxed add per frame.
    auto *c = static_cast<EncQueueProbeCtx *>(user);
    if (!c || !c->cell) return GST_PAD_PROBE_OK;
    long long n = 0;
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER)
        n = 1;
    else if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER_LIST)
        n = (long long)gst_buffer_list_length(GST_PAD_PROBE_INFO_BUFFER_LIST(info));
    if (n > 0)
        (c->isSrc ? c->cell->encQueueOut : c->cell->encQueueIn).fetch_add(n, std::memory_order_relaxed);
    return GST_PAD_PROBE_OK;
}

void PublishPipeline::addVidqProbe(GstElement *element, const char *padName, int point, bool cameraCaps)
{
    if (!element) return;
    GstPad *pad = gst_element_get_static_pad(element, padName);
    if (!pad) return;
    auto *ctx = new VidqProbeCtx{m_vidq, point, cameraCaps};
    const auto flags = GstPadProbeType(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST
                                     | (cameraCaps ? GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM : 0));
    if (gst_pad_add_probe(pad, flags, onVidqProbe, ctx,
                          [](gpointer p) { delete static_cast<VidqProbeCtx *>(p); }))
        m_vidq->installed[point].store(true, std::memory_order_relaxed);
    else
        delete ctx;
    gst_object_unref(pad);
}

GstPadProbeReturn PublishPipeline::onVidqProbe(GstPad *pad, GstPadProbeInfo *info, gpointer user)
{
    auto &ctx = *static_cast<VidqProbeCtx *>(user);
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
        GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
        if (ctx.cameraCaps && GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
            GstCaps *caps = nullptr;
            gst_event_parse_caps(event, &caps);
            gchar *shown = caps ? gst_caps_to_string(caps) : nullptr;
            qInfo().noquote().nospace() << "[VIDQ] cameraCaps=" << (shown ? shown : "n/a");
            g_free(shown);
        }
        return GST_PAD_PROBE_OK;
    }
    quint64 buffers = 0, bytes = 0;
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER) {
        GstBuffer *b = GST_PAD_PROBE_INFO_BUFFER(info);
        if (b) { buffers = 1; bytes = gst_buffer_get_size(b); }
    } else if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
        GstBufferList *list = GST_PAD_PROBE_INFO_BUFFER_LIST(info);
        if (list) {
            buffers = gst_buffer_list_length(list);
            for (guint i = 0; i < buffers; ++i)
                bytes += gst_buffer_get_size(gst_buffer_list_get(list, i));
        }
    }
    if (ctx.cameraCaps && buffers && !ctx.firstBufferSeen) {
        GstCaps *caps = gst_pad_get_current_caps(pad);
        gchar *shown = caps ? gst_caps_to_string(caps) : nullptr;
        qInfo().noquote().nospace() << "[VIDQ] cameraCaps=" << (shown ? shown : "n/a");
        g_free(shown);
        if (caps) gst_caps_unref(caps);
        ctx.firstBufferSeen = true;
    }
    if (buffers) {
        ctx.cell->counts[ctx.point].fetch_add(ctx.point >= WireL ? bytes : buffers,
                                               std::memory_order_relaxed);
        if (ctx.point >= WireL)
            ctx.cell->wireTotals[ctx.point - WireL].fetch_add(bytes, std::memory_order_relaxed);
    }
    return GST_PAD_PROBE_OK;
}

void PublishPipeline::onVidqOverrun(GstElement *, gpointer user)
{
    auto &cell = **static_cast<std::shared_ptr<VidqCell> *>(user);
    cell.overruns.fetch_add(1, std::memory_order_relaxed);
    cell.overrunsTotal.fetch_add(1, std::memory_order_relaxed);
}

namespace {
QString vidqProperty(GstElement *element, const char *name)
{
    if (!element) return QStringLiteral("n/a");
    GParamSpec *spec = g_object_class_find_property(G_OBJECT_GET_CLASS(element), name);
    if (!spec) return QStringLiteral("n/a");
    GValue value = G_VALUE_INIT;
    g_value_init(&value, G_PARAM_SPEC_VALUE_TYPE(spec));
    g_object_get_property(G_OBJECT(element), name, &value);
    QString result = QStringLiteral("n/a");
    if (G_VALUE_HOLDS_UINT64(&value)) result = QString::number(g_value_get_uint64(&value));
    else if (G_VALUE_HOLDS_UINT(&value)) result = QString::number(g_value_get_uint(&value));
    g_value_unset(&value);
    return result;
}
}

void PublishPipeline::logVidq()
{
    if (!m_cameraEnabled || !m_pipeline) { m_vidqTimer.stop(); return; }
    const qint64 elapsed = m_vidqInterval.restart();
    auto read = [this](int point) -> QString {
        if (!m_vidq->installed[point].load(std::memory_order_relaxed)) return QStringLiteral("n/a");
        return QString::number(m_vidq->counts[point].exchange(0, std::memory_order_relaxed));
    };
    auto wire = [this, elapsed](int point) -> QString {
        if (!m_vidq->installed[point].load(std::memory_order_relaxed) || elapsed <= 0)
            return QStringLiteral("n/a");
        return QString::number(m_vidq->counts[point].exchange(0, std::memory_order_relaxed)
                               * 8.0 / elapsed, 'f', 1);
    };
    qInfo().noquote().nospace()
        << "[VIDQ] sec=" << ++m_vidqSeconds
        << " camera=" << read(CameraSrc) << " rateIn=" << read(RateIn)
        << " rateOut=" << read(RateOut) << " rateDrop=" << vidqProperty(m_sharedRate, "drop")
        << " rateDuplicate=" << vidqProperty(m_sharedRate, "duplicate")
        << " tee=" << read(TeeSink) << " queueIn=" << read(QueueIn)
        << " queueOut=" << read(QueueOut)
        << " queueOverrun=" << (m_encQueue ? QString::number(m_vidq->overruns.exchange(0)) : QStringLiteral("n/a"))
        << " queueLevel=" << vidqProperty(m_encQueue, "current-level-buffers")
        << " encL=" << read(EncoderL) << " encM=" << read(EncoderM)
        << " encH=" << read(EncoderH) << " funnel=" << read(FunnelOut)
        << " wireLkbps=" << wire(WireL) << " wireMkbps=" << wire(WireM)
        << " wireHkbps=" << wire(WireH);
    if (m_vidqSeconds >= 30 && qEnvironmentVariableIntValue("TALQ_VIDQ_ALWAYS") != 1)
        m_vidqTimer.stop();
}

PublishPipeline::EncQueueFlow PublishPipeline::encQueueFlow()
{
    // Same monotonic clock as encodeUsage() and sendFps(). The two counters are drained one after
    // the other, so a frame crossing the queue between the two reads lands in the next window --
    // one frame of noise; the caller clamps in - out at 0.
    const long long now = (long long)g_get_monotonic_time() * 1000;
    EncQueueFlow f;
    f.in  = m_encodeLoad->encQueueIn.exchange(0, std::memory_order_relaxed);
    f.out = m_encodeLoad->encQueueOut.exchange(0, std::memory_order_relaxed);
    f.elapsedNs = (m_encQueueFlowLastReadNs > 0) ? (now - m_encQueueFlowLastReadNs) : 0;
    m_encQueueFlowLastReadNs = now;
    return f;
}

quint64 PublishPipeline::takeEncQueueOverruns()
{
    return m_vidq->overrunsTotal.exchange(0, std::memory_order_relaxed);
}

bool PublishPipeline::buildFarEndTail()
{
    // 0.55.3 AEC — the far-end REFERENCE for webrtcdsp is a WASAPI render
    // LOOPBACK capture of the actual output endpoint (wasapi2src loopback=true on
    // the SAME device the remote audio plays to). Loopback records exactly what
    // the speakers emit — AFTER Windows' master/per-app volume and device APOs —
    // on the render device's own clock. THAT is the signal the microphone
    // re-captures, so AEC3 can model and subtract it. This replaces two broken
    // references: the pre-sink decoded copy (wrong gain — failed at loud volume)
    // and, since 0.52.4, a silent keepalive (no reference at all → AEC did
    // nothing, which is why "use headphones" was the only workaround). Remote
    // audio still plays out the per-subscriber wasapi2sink (SubscribeWebrtcSrc) —
    // that stays the load-bearing audible path; this loopback branch is
    // REFERENCE-ONLY and ends in a fakesink, so any hiccup here degrades AEC,
    // never audio. Built in THIS pipeline (one clock with the mic→webrtcdsp leg)
    // BEFORE webrtcdsp configures, so the probe (talq-aec-probe) exists for the
    // dsp's name lookup; a build failure degrades to AEC-off (never a call drop).
    if (!m_pipeline) return false;
    m_farMixer = nullptr;   // no mixer in the loopback design (addFarEndPeer no-ops)
    m_farSrc           = gst_element_factory_make("wasapi2src",     "pub-aec-ref");
    GstElement *conv   = gst_element_factory_make("audioconvert",   "pub-far-conv");
    GstElement *res    = gst_element_factory_make("audioresample",  "pub-far-res");
    GstElement *caps   = gst_element_factory_make("capsfilter",     "pub-far-caps");
    m_farProbe         = gst_element_factory_make("webrtcechoprobe","talq-aec-probe");
    GstElement *lvl    = gst_element_factory_make("level",          "pub-far-ref-level");
    m_farSink          = gst_element_factory_make("fakesink",       "pub-far-sink");
    if (!m_farSrc || !conv || !res || !caps || !m_farProbe || !m_farSink) {
        qWarning() << "PublishPipeline: AEC loopback-reference element unavailable — AEC off";
        for (GstElement *e : { m_farSrc, conv, res, caps, m_farProbe, lvl, m_farSink })
            if (e) gst_object_unref(e);
        m_farSrc = m_farProbe = m_farSink = nullptr;
        return false;
    }
    // Loopback capture of the SAME render endpoint the remote audio plays to
    // (m_farOutputDeviceId == the user's selected output device, the one the
    // per-sub sinks use; empty = default endpoint). low-latency keeps the
    // reference close to real time; silence-on-device-mute keeps the timeline
    // continuous if muted; do-timestamp stamps on the shared publisher clock so
    // the probe's running-time aligns with the mic leg's webrtcdsp.
    g_object_set(m_farSrc, "loopback", TRUE, "low-latency", TRUE,
                 "loopback-silence-on-device-mute", TRUE, "do-timestamp", TRUE, nullptr);
    if (!m_farOutputDeviceId.isEmpty())
        g_object_set(m_farSrc, "device", m_farOutputDeviceId.toUtf8().constData(), nullptr);
    // TALQ_AEC_REF_CLOCK=retimestamp (default OFF; Option B in the 2026-10-30 AEC study):
    // the loopback source's timeline is a once-anchored sample counter that is only re-synced
    // after a whole ring buffer (gst audiobasesrc "skew" slaving, the default), so against the
    // mic's clock it drifts continuously and then jumps. re-timestamp stamps every buffer from
    // the pipeline clock instead, and provide-clock=FALSE stops this extra source from competing
    // to be the pipeline's clock.
    if (qgetenv("TALQ_AEC_REF_CLOCK") == "retimestamp") {
        GObjectClass *kls = G_OBJECT_GET_CLASS(m_farSrc);
        if (g_object_class_find_property(kls, "slave-method") && g_object_class_find_property(kls, "provide-clock")) {
            g_object_set(m_farSrc, "provide-clock", FALSE, "slave-method", 1 /* RE_TIMESTAMP */, nullptr);
            qInfo() << "PublishPipeline: TALQ_AEC_REF_CLOCK=retimestamp - reference source: provide-clock=0, slave-method=re-timestamp";
        } else {
            qWarning() << "PublishPipeline: TALQ_AEC_REF_CLOCK=retimestamp ignored (source has no slave-method/provide-clock)";
        }
    }
    GstCaps *c = gst_caps_from_string(
        "audio/x-raw,rate=48000,format=S16LE,channels=1,layout=interleaved");
    g_object_set(caps, "caps", c, nullptr);
    gst_caps_unref(c);
    if (lvl)   // ERLE-proxy meter on the reference (post-probe); see pollBus
        g_object_set(lvl, "post-messages", TRUE, "interval", (guint64)200000000, nullptr);
    // Reference-only sink: consume as the live loopback delivers (sync=FALSE —
    // the source is already device-paced), never gate PLAYING (async=FALSE),
    // retain nothing. A fakesink accepts any caps, so the NOT_NEGOTIATED collapse
    // the real 0.51.x sink hit can't happen here.
    g_object_set(m_farSink, "sync", FALSE, "async", FALSE,
                 "enable-last-sample", FALSE, "silent", TRUE, nullptr);

    // ---- TALQ_AEC_REF: reference-alignment mode (docs/aec-reference-alignment-plan.md)
    //
    // webrtcechoprobe is designed to sit BEFORE the audio sink: it predicts when the
    // mic will hear a buffer as (running_time + pipeline_latency). Our reference is a
    // render LOOPBACK, captured AFTER playback — the mic is hearing it AT capture time,
    // so the correct prediction here is (running_time + ~0). Feeding a post-playback
    // signal to an element that adds pipeline_latency DOUBLE-COUNTS the playback path
    // and pushes the reference LATER than the echo it must cancel.
    //
    // Direction is what makes that serious: a canceller buffers a reference arriving
    // EARLY, but a reference arriving AFTER its own echo is unusable — there is nothing
    // left to subtract from. AEC3's delay estimator absorbs a bounded offset; a
    // systematic push the non-causal way eats straight into achievable ERLE.
    //
    // "loopback-comp" pre-compensates: subtract the pipeline's reported latency from
    // each PTS so the probe adding it back lands where the mic actually hears it.
    // DEFAULT IS UNCHANGED ("loopback") — this ships inert until a floor-checked sweep
    // says otherwise. Two changes have already been measured inert this cycle.
    const QByteArray refMode = qEnvironmentVariableIsSet("TALQ_AEC_REF")
                             ? qgetenv("TALQ_AEC_REF") : QByteArray("loopback");
    const bool comp = refMode == "loopback-comp";
    if (!comp && refMode != "loopback") {
        qWarning() << "PublishPipeline: unknown TALQ_AEC_REF" << refMode
                   << "- using the default loopback reference";
    }

    // ---- the probes on the reference's src pad, in INSTALLATION order (which is the order they run):
    //   [test label skew] -> [dump "ref"] -> [the align tap, which also applies the shift] -> [dump "refshift"]
    // so the first dump and the estimator both see the labels the SOURCE delivered (the dump used to be
    // taken after the legacy shift, which made its offsets differ from the in-process ones), and the
    // second dump sees what the canceller is handed: aec-lead.py --ref refshift-N measures the lead
    // with the shift in it, independent of the controller's own bookkeeping.
    //
    // "AEC align" (AecAlignCell): when the controller is built there is ONE tap here, always
    // installed. Per buffer it converts the label to running time, feeds the 8 kHz ring, counts
    // reference activity, publishes where the reference ends, then applies the shift -- only when
    // it is not 0, so in the good state no buffer is ever touched. A constant shift is a FORCED
    // one (below); without the controller (TALQ_AEC_ALIGN=off, or AEC not ours to run) the legacy
    // loopback-comp probe is the only thing installed, exactly as before.
    GstPad *refSrc = gst_element_get_static_pad(caps, "src");
    {
        const talq::AlignParams sk = talq::AlignParams::fromEnvironment();
        if (refSrc && sk.labelSkewMs != 0.0) {
            auto *k = new RefSkewTap;
            k->skewNs = static_cast<qint64>(std::llround(sk.labelSkewMs * 1.0e6));
            k->atMs = static_cast<qint64>(std::llround(sk.labelSkewAtMs));
            const QByteArray raw = qgetenv("TALQ_TEST_REF_LABEL_SKEW_MS");
            if (const int bi = raw.indexOf("BACK_MS="); bi >= 0) {
                bool ok = false;
                const double v = raw.mid(bi + 8).toDouble(&ok);
                if (ok && v >= 0.0) k->backMs = static_cast<qint64>(std::llround(v));
            }
            qWarning().nospace() << "PublishPipeline: AEC align TEST HOOK TALQ_TEST_REF_LABEL_SKEW_MS=" << qgetenv("TALQ_TEST_REF_LABEL_SKEW_MS")
                                 << " - the reference's SOURCE labels are moved " << sk.labelSkewMs << " ms later from "
                                 << k->atMs << " ms after its first buffer"
                                 << (k->backMs >= 0 ? QStringLiteral(" until %1 ms").arg(k->backMs) : QString());
            gst_pad_add_probe(refSrc, GST_PAD_PROBE_TYPE_BUFFER, refSkewProbe, k,
                              [](gpointer p) { delete static_cast<RefSkewTap *>(p); });
        }
    }
    attachAecDump(caps, "ref", m_aecBuildId);   // no-op unless TALQ_AEC_DUMP_DIR is set
    if (m_align) {
        AecAlignCell &ac = *m_align;
        // A FORCED shift is a constant from the first buffer with no query and no controller
        // action (the controller only observes): TALQ_AEC_REF=loopback-comp with
        // TALQ_AEC_REF_SHIFT_MS=<0..500> as before, and now TALQ_AEC_REF_SHIFT_MS alone. Without
        // a usable SHIFT_MS, loopback-comp keeps its first-buffer latency query.
        int forcedMs = -1;
        bool badEnv = false;
        if (qEnvironmentVariableIsSet("TALQ_AEC_REF_SHIFT_MS")) {
            bool ok = false;
            const int ms = qEnvironmentVariable("TALQ_AEC_REF_SHIFT_MS").toInt(&ok);
            if (ok && ms >= 0 && ms <= 500) forcedMs = ms; else badEnv = true;
        }
        if (forcedMs >= 0) {
            ac.forced = true;
            ac.forcedArgMs = forcedMs;
            ac.shiftNs.store(static_cast<qint64>(forcedMs) * 1000000LL);
            qInfo() << "PublishPipeline: AEC ref shift FORCED to" << forcedMs
                    << "ms (TALQ_AEC_REF_SHIFT_MS) - pipeline latency query bypassed";
        } else {
            if (badEnv && !comp)   // with loopback-comp the first buffer reports it, as before
                qWarning() << "PublishPipeline: ignoring out-of-range TALQ_AEC_REF_SHIFT_MS"
                           << qgetenv("TALQ_AEC_REF_SHIFT_MS") << "- expected 0..500";
            if (comp) {
                ac.forced = true;
                ac.forcedArgMs = -2;
            }
        }
        if (refSrc) {
            auto *t = new FarRefTap;
            t->cell = m_align;
            t->pipeline = m_pipeline;   // borrowed; the probe never outlives the pipeline
            t->queryPending = ac.forcedArgMs == -2;
            gst_pad_add_probe(refSrc, static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM),
                              farRefProbe, t, [](gpointer p) { delete static_cast<FarRefTap *>(p); });
        } else {
            qWarning() << "PublishPipeline: AEC align - no src pad on the far caps filter; the controller is off for this call";
            ac.inert.store(true);
            m_align.reset();
        }
    } else if (comp) {
        // Pre-controller behaviour, unchanged: subtract a constant from each PTS so the probe,
        // which adds the pipeline's latency back, lands where the mic hears the reference.
        if (refSrc) {
            auto *t = new FarRefTap;
            t->pipeline = m_pipeline;   // borrowed; the probe never outlives the pipeline
            gst_pad_add_probe(refSrc, GST_PAD_PROBE_TYPE_BUFFER, farRefProbe, t,
                              [](gpointer p) { delete static_cast<FarRefTap *>(p); });
        } else {
            qWarning() << "PublishPipeline: TALQ_AEC_REF=loopback-comp - no src pad on "
                          "the far caps filter; falling back to uncompensated loopback";
        }
    } else if (qEnvironmentVariableIsSet("TALQ_AEC_REF_SHIFT_MS")) {
        // Alone, SHIFT_MS rides on the align controller's forced-shift path. Without the controller
        // (TALQ_AEC_ALIGN=off keeps today's exact path, or the direct AEC3 engine, or no webrtcdsp) it
        // is not applied, and a bench leg must not read it as if it were.
        qWarning() << "PublishPipeline: TALQ_AEC_REF_SHIFT_MS" << qgetenv("TALQ_AEC_REF_SHIFT_MS")
                   << "is NOT applied: the AEC align controller is not built for this call (TALQ_AEC_ALIGN=off, the"
                      " direct AEC3 engine, or no webrtcdsp); add TALQ_AEC_REF=loopback-comp to force the shift without it";
    }
    // The same dump again, AFTER whatever moved the labels (installed last, so it runs last). Only
    // when something can move them; otherwise it would duplicate "ref".
    if (m_align || comp) attachAecDump(caps, "refshift", m_aecBuildId);   // no-op unless TALQ_AEC_DUMP_DIR is set
    if (refSrc) gst_object_unref(refSrc);

#if defined(TALQ_WITH_AEC3)
    // AEC3 DIRECT: the far branch must also feed OUR AudioProcessing, or it has no
    // reference to subtract and cancels nothing. Same 10 ms framing as the near leg —
    // AEC3 accepts no other size, and the two streams must be fed in lockstep.
    GstElement *farSplit = nullptr;
    if (qgetenv("TALQ_AEC_ENGINE") == "aec3") {
        farSplit = gst_element_factory_make("audiobuffersplit", "pub-far-aec3-split");
        if (farSplit) {
            g_object_set(farSplit, "output-buffer-duration", 1, 100, nullptr);
            if (GstPad *fsp = gst_element_get_static_pad(farSplit, "src")) {
                gst_pad_add_probe(fsp, GST_PAD_PROBE_TYPE_BUFFER,
                    [](GstPad *, GstPadProbeInfo *info, gpointer user) -> GstPadProbeReturn {
                        auto *self = static_cast<PublishPipeline *>(user);
                        // Null until start() finishes building it; probes only fire
                        // once PLAYING, so this is a guard rather than a race.
                        if (!self->m_aec3) return GST_PAD_PROBE_OK;
                        GstBuffer *b = gst_pad_probe_info_get_buffer(info);
                        if (!b) return GST_PAD_PROBE_OK;
                        GstMapInfo m;
                        if (gst_buffer_map(b, &m, GST_MAP_READ)) {
                            if (m.size == (gsize)talq::Aec3Processor::kFrameSamples * 2)
                                self->m_aec3->pushFarEnd(reinterpret_cast<const int16_t *>(m.data));
                            gst_buffer_unmap(b, &m);
                        }
                        return GST_PAD_PROBE_OK;
                    }, this, nullptr);
                gst_object_unref(fsp);
            }
            qInfo() << "PublishPipeline: far-end reference will also feed the direct AEC3 engine";
        } else {
            qWarning() << "PublishPipeline: audiobuffersplit unavailable on the far leg — "
                          "the AEC3 engine would have no reference; it will cancel nothing";
        }
    }
    GstElement *chain[] = { m_farSrc, conv, res, caps, farSplit, m_farProbe, lvl, m_farSink };
#else
    GstElement *chain[] = { m_farSrc, conv, res, caps, m_farProbe, lvl, m_farSink };
#endif
    for (GstElement *e : chain) if (e) gst_bin_add(GST_BIN(m_pipeline), e);

    // Linked from the same list that was added to the bin. The previous form spelled
    // the order out twice in gst_element_link_many() calls, which silently left the
    // optional AEC3 split ADDED BUT UNLINKED — an orphan whose probe would never fire,
    // so the engine would have had no far-end reference and cancelled nothing while
    // looking correctly wired.
    bool ok = true;
    GstElement *prev = nullptr;
    for (GstElement *e : chain) {
        if (!e) continue;                       // lvl and farSplit are both optional
        if (prev && !gst_element_link(prev, e)) { ok = false; break; }
        prev = e;
    }
    if (!ok) {
        qWarning() << "PublishPipeline: AEC loopback-reference link failed — AEC off";
        for (GstElement *e : chain) if (e) gst_bin_remove(GST_BIN(m_pipeline), e);
        m_farSrc = m_farProbe = m_farSink = nullptr;
        return false;
    }
    qInfo().nospace() << "PublishPipeline: AEC loopback reference built "
                         "(wasapi2src loopback → webrtcechoprobe talq-aec-probe → fakesink), device="
                      << (m_farOutputDeviceId.isEmpty() ? QStringLiteral("<default>")
                                                        : m_farOutputDeviceId);
    // Instrument (read-only): webrtcechoprobe hands the canceller the reference whose
    // PTS + L matches the mic frame, where L is the LATENCY event value the pipeline sends
    // upstream through the probe. L is the whole publisher's latency and can step when the
    // camera or a share starts, so log every value that reaches the probe. A field log then
    // shows L on machines whose encoder runs on the CPU (which no bench of ours has seen).
    //
    // With the AEC align controller built, the same handler also stores that L for it and
    // measures the plugin's own `delay` (the upstream latency query the plugin makes), so the
    // lead = D + S - L + delay is computed from the values the plugin really uses.
    if (GstPad *pp = gst_element_get_static_pad(m_farProbe, "src")) {
        auto *lt = new std::shared_ptr<AecAlignCell>(m_align);   // null when the controller is not built
        gst_pad_add_probe(pp, GST_PAD_PROBE_TYPE_EVENT_UPSTREAM,
            [](GstPad *pad, GstPadProbeInfo *info, gpointer user) -> GstPadProbeReturn {
                // TALQ_AEC_PROBE_L_MS=<ms> (default OFF; Option B): the probe ADDS the pipeline's
                // LATENCY to a reference that was already captured after playback, which counts
                // the playback path twice. Replace the value it will see (0 = add nothing).
                static const int overrideMs = qEnvironmentVariableIsSet("TALQ_AEC_PROBE_L_MS")
                                                  ? qEnvironmentVariableIntValue("TALQ_AEC_PROBE_L_MS") : -1;
                GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
                if (ev && GST_EVENT_TYPE(ev) == GST_EVENT_LATENCY) {
                    AlignCell *ac = static_cast<std::shared_ptr<AlignCell> *>(user)->get();
                    if (ac && ac->inert.load()) ac = nullptr;
                    GstClockTime lat = GST_CLOCK_TIME_NONE;
                    gst_event_parse_latency(ev, &lat);
                    QString delayText;
                    if (ac) {
                        // L as the plugin will see it (after the override), and the plugin's delay.
                        const qint64 seen = overrideMs >= 0 ? static_cast<qint64>(overrideMs) * 1000000LL
                                          : (GST_CLOCK_TIME_IS_VALID(lat) ? static_cast<qint64>(lat) : -1);
                        // The delay goes first and L is published after it (release), so a reader
                        // that sees L also sees the delay measured with it.
                        alignMeasureProbeDelay(*ac, pad);
                        ac->latencyNs.store(seen, std::memory_order_release);
                        delayText = QStringLiteral("; probe delay = %1 ms (%2)")
                                        .arg(ac->delayMs.load())
                                        .arg(ac->delayMeasured.load() ? QStringLiteral("measured") : QStringLiteral("assumed"));
                    }
                    qInfo().nospace() << "PublishPipeline: AEC probe got a LATENCY event, L = "
                                      << (GST_CLOCK_TIME_IS_VALID(lat) ? qint64(lat / GST_MSECOND) : qint64(-1))
                                      << " ms (added to the loopback reference's timeline)"
                                      << (overrideMs >= 0 ? QStringLiteral(" - replaced by %1 ms (TALQ_AEC_PROBE_L_MS)").arg(overrideMs)
                                                          : QString())
                                      << delayText;
                    if (overrideMs >= 0) {
                        gst_event_unref(ev);
                        GST_PAD_PROBE_INFO_DATA(info) = gst_event_new_latency(static_cast<GstClockTime>(overrideMs) * GST_MSECOND);
                    }
                }
                return GST_PAD_PROBE_OK;
            }, lt, [](gpointer user) { delete static_cast<std::shared_ptr<AecAlignCell> *>(user); });
        gst_object_unref(pp);
    }
    return true;
}

GstElement *PublishPipeline::addFarEndPeer(const QString &peerId)
{
    QMutexLocker farLk(&m_farPeerMutex);                      // serialise vs remove/teardown
    if (!m_farMixer || !m_pipeline) return nullptr;           // AEC tail not up
    if (auto *ex = m_farPeerAppsrcs.value(peerId)) return ex; // idempotent per peer
    GstElement *src = gst_element_factory_make("appsrc", nullptr);
    if (!src) return nullptr;
    GstCaps *c = gst_caps_from_string(
        "audio/x-raw,rate=48000,format=S16LE,channels=1,layout=interleaved");
    // CRITICAL (0.52.3 — "no remote audio" fix). This appsrc feeds pub-far-mix
    // (audiomixer), whose tail ends in a REAL wasapi2sink that reports a positive
    // min-latency (~21 ms). A live appsrc with max-latency UNSET advertises
    // max-latency = 0 in the latency query, so the live aggregator computes
    // max(0) < min(21 ms) → "Impossible to configure latency" / "min > max" →
    // the mixer never sets its running time and STOPS producing. Since (post the
    // single-clock-AEC rework) remote playout flows ONLY through this mixer → the
    // shared sink, that wedge means the user hears NOTHING while the VU meter —
    // tapped on the subscriber chain BEFORE this appsrc — still moves. Give the
    // source a finite, generous latency window (>= the sink min) so the
    // aggregator can always reconcile. leaky+bounded so a stalled reference can
    // never back-pressure the decoder. (do-timestamp keeps real-time alignment;
    // max-latency only bounds the negotiation, it does not add real delay.)
    g_object_set(src, "is-live", TRUE, "format", GST_FORMAT_TIME,
                 "do-timestamp", TRUE, "caps", c,
                 "min-latency", (gint64)0, "max-latency", (gint64)100 * GST_MSECOND,
                 "max-bytes", (guint64)(64 * 1024), "leaky-type", 2 /*downstream*/,
                 nullptr);
    gst_caps_unref(c);
    gst_bin_add(GST_BIN(m_pipeline), src);
    GstPad *sp = gst_element_get_static_pad(src, "src");
    GstPad *mp = gst_element_request_pad_simple(m_farMixer, "sink_%u");
    const bool ok = sp && mp && (gst_pad_link(sp, mp) == GST_PAD_LINK_OK);
    if (sp) gst_object_unref(sp);
    if (mp) gst_object_unref(mp);
    if (!ok) {
        qWarning() << "PublishPipeline: far-end peer link failed" << peerId.left(12);
        gst_bin_remove(GST_BIN(m_pipeline), src);
        return nullptr;
    }
    gst_element_sync_state_with_parent(src);
    m_farPeerAppsrcs.insert(peerId, src);
    qInfo() << "PublishPipeline: far-end peer added to AEC reference mix" << peerId.left(12);
    return src;
}

void PublishPipeline::setFarEndOutputDevice(const QString &deviceId)
{
    // The loopback reference must capture the SAME endpoint the remote audio
    // plays to. Stored here and applied when buildFarEndTail() creates the
    // loopback wasapi2src; empty = the default render endpoint. Called BEFORE
    // start(); a change of the in-app speaker during the call goes through
    // retargetFarEndOutputDevice() instead.
    //
    // A change of the Windows DEFAULT device while the reference follows the
    // default is handled by followDefaultOutputChange(); the watchdog
    // (armFarRefWatchdog() / FarRefStallPolicy.h) stays as the backstop for any
    // other way the loopback can go quiet.
    m_farOutputDeviceId = deviceId;
}

void PublishPipeline::followDefaultOutputChange()
{
    // Measured (2026-12-12, 8 default-output switches on a two-speaker laptop, AEC on):
    // playback moves to the new default at once, but a loopback opened on the default
    // keeps capturing the OLD endpoint and its level messages stop within ~1 s. Only the
    // watchdog's re-open (8 s of silence) brought it back, and for those seconds the
    // canceller had no far end: the send level rose by ~40 dB on the new speaker. A fresh
    // Open resolves the CURRENT default, so re-open now instead of waiting for the stall.
    //
    // Only when the reference follows the default: a speaker picked in the app is a fixed
    // endpoint id, which a default change does not move (retargetFarEndOutputDevice does).
    if (!m_farOutputDeviceId.isEmpty()) return;
    GstElement *src = nullptr;
    {
        QMutexLocker farLk(&m_farPeerMutex);
        src = m_farSrc;
    }
    // No software reference: AEC off, the OS cancelling, no tail, or no armed watchdog.
    if (m_shuttingDown.load() || !m_pipeline || !src || !m_farRefCell->alive.load()) return;
    // A re-open already running may have resolved the default before this change: the
    // first watchdog tick after it returns opens again, on the default as of then.
    if (m_farRefCell->inFlight.load(std::memory_order_acquire)) {
        m_farRefRetargetPending = true;
        qInfo() << "PublishPipeline: default output changed during an AEC reference re-open; re-opening once it returns";
        return;
    }
    qInfo() << "PublishPipeline: default output changed; re-opening the AEC reference (pub-aec-ref) on the new default";
    reopenFarRefSource(/*deviceSwitch=*/true);
}

void PublishPipeline::retargetFarEndOutputDevice(const QString &deviceId)
{
    if (deviceId == m_farOutputDeviceId) return;
    m_farOutputDeviceId = deviceId;   // also what a rebuilt publisher's buildFarEndTail() opens
    GstElement *src = nullptr;
    {
        QMutexLocker farLk(&m_farPeerMutex);
        src = m_farSrc;
    }
    // No software reference to move: AEC off, the OS cancelling, a tail that failed to
    // build, or a watchdog that never armed (a re-open needs its live cell).
    if (m_shuttingDown.load() || !m_pipeline || !src || !m_farRefCell->alive.load()) return;
    const QString shown = deviceId.isEmpty() ? QStringLiteral("<default>") : deviceId;
    // One re-open at a time: a second would only park another pool thread behind the
    // element's state lock, and could finish first with the older id. A switch arriving
    // while one runs is applied by the first watchdog tick after it returns, with whatever
    // id is newest by then.
    if (m_farRefCell->inFlight.load(std::memory_order_acquire)) {
        m_farRefRetargetPending = true;
        qInfo() << "PublishPipeline: output device changed during an AEC reference re-open; re-aiming at"
                << shown << "once it returns";
        return;
    }
    qInfo() << "PublishPipeline: output device changed; re-aiming the AEC reference (pub-aec-ref) at" << shown;
    reopenFarRefSource(/*deviceSwitch=*/true);
}

void PublishPipeline::removeFarEndPeer(const QString &peerId)
{
    QMutexLocker farLk(&m_farPeerMutex);   // serialise vs add/teardown
    GstElement *src = m_farPeerAppsrcs.take(peerId);
    if (!src) return;                 // unknown peer / AEC off
    if (!m_pipeline) return;          // pipeline gone → the appsrc died with it
    // NULL the appsrc first so any in-flight subscriber push short-circuits
    // (push_sample returns FLUSHING, no UAF), then release its audiomixer request
    // pad and remove it from the bin (gst_bin_remove drops the bin's ref).
    gst_element_set_state(src, GST_STATE_NULL);
    if (GstPad *sp = gst_element_get_static_pad(src, "src")) {
        if (GstPad *mp = gst_pad_get_peer(sp)) {
            gst_pad_unlink(sp, mp);
            if (m_farMixer) gst_element_release_request_pad(m_farMixer, mp);
            gst_object_unref(mp);
        }
        gst_object_unref(sp);
    }
    gst_bin_remove(GST_BIN(m_pipeline), src);
    qInfo() << "PublishPipeline: far-end peer removed from AEC mix" << peerId.left(12);
}

void PublishPipeline::onGccBitrate(GObject *gcc, GParamSpec *, gpointer userData)
{
    auto *self = static_cast<PublishPipeline *>(userData);
    if (!self || self->m_shuttingDown.load()) return;
    // Camera off: disableCamera() has clamped all encoders to an idle
    // trickle for the black dummy (NC Talk parity). Don't let GCC re-raise
    // them; enableCamera() clears per-layer deadband so live targets
    // re-apply immediately.
    if (!self->m_cameraEnabled) return;
    guint est = 0;
    g_object_get(gcc, "estimated-bitrate", &est, nullptr);
    if (est == 0) return;

    // Test hook (#132 / BWE auto-cap test): when this env var is present, the
    // value replaces the real estimate so the harness can deterministically step
    // through BWE thresholds and watch the layer-gate close h then m AND drive the
    // auto-cap latch/restore. Applied BEFORE the clamp + raw capture so it drives
    // the auto-cap's decision (which evaluates the RAW estimate). Production unset.
    {
        QByteArray ov = qgetenv("TALQ_TEST_BWE_OVERRIDE_KBPS");
        if (!ov.isEmpty()) {
            bool okI = false;
            int kb = ov.toInt(&okI);
            if (okI && kb > 0) est = (guint)(kb * 1000);
        }
    }

    // RAW (un-clamped) link estimate — the sustained-low auto-cap MUST evaluate
    // this, NOT the clamped value. Once the cap latches m_maxBitrate low, clamping
    // est to m_maxBitrate would pin every future sample below the restore
    // threshold so the cap could never lift → video stuck low for the whole call
    // even after the link recovered (field: 1080p → low → stayed low, Kalin↔a far-region tester).
    const int rawBps = (int)est;
    if (est > (guint)self->m_maxBitrate) est = (guint)self->m_maxBitrate;  // encoder-bitrate path only

    QPointer<PublishPipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, estBps = (int)est, rawBps]() {
        if (!guard) return;

        // 0.41.6-beta — sustained-low BWE auto-cap. If the estimate
        // stays below half of the originally-chosen max for 15 s, we
        // assume the link can't sustain the configured ceiling and
        // clamp m_maxBitrate to (estimate × 1.2). When the estimate
        // recovers above 70 % of the original we restore. Protects
        // against the mid-call freeze where GCC keeps probing a
        // saturated uplink, packet loss climbs, both ends stall.
        // Sustained-low BWE auto-cap — pure logic in BweAutoCap.h (unit-tested,
        // tests/bwe_auto_cap_test.cpp). It evaluates the RAW (un-clamped) estimate
        // so the cap can actually RESTORE when the link recovers; the prior inline
        // version clamped est first, so once capped the estimate could never reach
        // the restore threshold → stuck low for the whole call (field: 1080p→low to
        // a distant peer). A restore dwell inside the helper prevents flap.
        if (guard->m_originalMaxBitrate > 0) {
            if (!guard->m_bweClock.isValid()) guard->m_bweClock.start();
            const bool wasCapped = guard->m_bweAutoCap.active();
            guard->m_maxBitrate  = guard->m_bweAutoCap.onTick(
                rawBps, guard->m_originalMaxBitrate, guard->m_bweClock.elapsed());
            const bool nowCapped = guard->m_bweAutoCap.active();
            if (nowCapped && !wasCapped)
                qWarning().nospace()
                    << "PublishPipeline: BWE sustained low (" << (rawBps / 1000)
                    << " kbps) — auto-capping max to " << (guard->m_maxBitrate / 1000) << " kbps.";
            else if (!nowCapped && wasCapped)
                qInfo().nospace()
                    << "PublishPipeline: BWE recovered (" << (rawBps / 1000)
                    << " kbps sustained) — restored max to " << (guard->m_maxBitrate / 1000) << " kbps.";
        }

        // Single-stream (stable) build: GCC drives the lone encoder's
        // bitrate directly, exactly like 0.32.0 — the layer gate + nominal
        // pinning below are simulcast-only behaviors. Deadband avoids
        // hammering the HW encoder with tiny updates.
        if (!guard->m_simulcast) {
            auto &L = guard->m_layers[0];
            if (L.encoder && qAbs(L.lastAppliedBitrate - estBps) >= 50'000) {
                setWebrtcVideoEncoderBitrate(L.encoder, guard->m_useH264,
                                              (guint)estBps);
                L.lastAppliedBitrate = estBps;
            }
            return;
        }

        // Drive the layer gate first — opening/closing layers changes
        // the aggregate target before we set per-encoder bitrates.
        guard->applyBweToLayers(estBps);

        // Per-layer encoder bitrate stays at nominal target (not GCC-divided).
        // The deadband prevents the HW encoder from getting hammered with
        // tiny bitrate updates that fail with MFX_ERR_INCOMPATIBLE_VIDEO_PARAM.
        for (auto &L : guard->m_layers) {
            if (!L.active || !L.encoder) continue;
            if (qAbs(L.lastAppliedBitrate - L.nominalBitrate) < 50'000) continue;
            setWebrtcVideoEncoderBitrate(L.encoder, guard->m_useH264,
                                          (guint)L.nominalBitrate);
            L.lastAppliedBitrate = L.nominalBitrate;
        }
    }, Qt::QueuedConnection);
}
