#pragma once

// Receive-only video/audio for the Talk MCU, built on gst-plugins-rs
// `webrtcsrc` instead of a hand-driven webrtcbin. webrtcsrc owns
// webrtcbin internally and gets the receive negotiation (RTX/FEC,
// transceivers, jitterbuffer, decode, threading) right — the exact
// things the old SubscribePipeline kept failing at. We feed it the
// Nextcloud-spreed↔Janus signalling through a custom GObject that
// implements gst-plugins-rs' `Signallable` interface; this class is the
// Qt bridge for that signaller and exposes the SAME surface CallManager
// already used for SubscribePipeline (drop-in).

#include <QObject>
#include <QHash>
#include <QTimer>
#include <QString>
#include <QList>
#include <QPair>
#include <QMutex>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>
#include <gst/gst.h>
#include <gst/webrtc/webrtc.h>
#include <gst/app/gstappsink.h>
#include "core/FrameHandoff.h"
#include "SignalingClient.h"

class VideoFrameProvider;

class SubscribeWebrtcSrc : public QObject
{
    Q_OBJECT
public:
    explicit SubscribeWebrtcSrc(const QString &remoteSessionId, QObject *parent = nullptr);
    ~SubscribeWebrtcSrc() override;

    bool start(const QString &stunServer, const QList<TurnServer> &turnServers,
               const QString &audioOutputDeviceId = {});
    void stop();

    // Move this peer's audio playback to another output endpoint without tearing the subscription down.
    // Empty = the system default. Returns false when no audio sink is live yet (the next audio pad then opens deviceId).
    // Also false when the live sink cannot switch in place (not a wasapi2sink): it plays on where it is.
    bool setAudioOutputDevice(const QString &deviceId);

    // Where this peer's audio should play, shared with the GStreamer pool-thread task that
    // moves a live sink. That task holds its own shared_ptr and never touches `this`, so a
    // teardown that overtakes it is harmless. Public only so the .cpp's file-scope helper
    // can name it.
    struct AudioOutputCell {
        std::mutex wantedMx;   // guards `wanted`; never held while calling into a sink
        QByteArray wanted;     // WASAPI endpoint id; empty = the system default
        std::mutex applyMx;    // one device set at a time (applyAudioOutput in the .cpp)
    };

    // 0.51.x AEC single-pipeline fix: when set BEFORE start(), the decoded audio
    // branch pushes 48k/S16LE/mono into THIS external appsrc (the publisher
    // pipeline's far-end mixer) and does NOT create its own wasapi2sink — so
    // playback runs through the one shared, probed sink that lives in the
    // publisher pipeline (probe + webrtcdsp on one clock = the actual fix). The
    // appsrc is owned by the publisher pipeline; we ref it for our streaming-
    // thread pushes and unref on teardown (after disconnecting the appsink).
    // Null (default) keeps the legacy per-subscriber wasapi2sink playback.
    void setFarEndAppsrc(GstElement *appsrc);
    void setRemoteOffer(const QString &sdp);
    void addIceCandidate(const QString &candidate, int sdpMLineIndex, const QString &sdpMid);
    // Diagnostics for a subscriber that never decodes: how many remote
    // candidates were handed to this subscriber (queued or delivered), and
    // webrtcbin's ICE connection state as last reported ("none" before any).
    // 2026-10-06: ICE sat at "new" and no remote candidate was ever received or
    // added. Candidates inside the offer SDP are not counted here.
    int remoteCandidatesGiven() const { return m_remoteCandidatesGiven.load(std::memory_order_relaxed); }
    QString iceStateName() const;
    // Milliseconds since the offer was handed to webrtcsrc (the moment the
    // handshake starts), or -1 while it has not been. Drives the ICE-"new"
    // watchdog (core/SubscriberIceStallPolicy.h).
    qint64 offerAgeMs() const;
    bool isRunning() const { return m_running; }
    VideoFrameProvider *videoProvider() const { return m_videoProvider; }
    QString videoCodec() const { return m_videoCodec; }
    QString videoDecoder() const { return QStringLiteral("webrtcsrc"); }
    // Live receive-video diagnostics (#111/#112): decoded frames/sec
    // actually arriving from this peer, and the mean buffer-PTS gap
    // between them. fps≈1 with gap≈1000 ms ⇒ the sender is only emitting
    // ~1 fps; fps≈1 with gap≈33 ms ⇒ frames are dropped on receive.
    int rxVideoFps() const { return m_rxFps.load(std::memory_order_relaxed); }
    int rxPtsGapMs() const { return m_rxPtsGapMs.load(std::memory_order_relaxed); }
    // Distinct-content fps: how many of the delivered frames were actually
    // a new picture. delivered≈30 but distinct≈1 ⇒ the decoder is
    // concealing (repeating the last good frame) — the "perfect frozen
    // image" symptom, quantified. delivered≈distinct ⇒ decode is fine and
    // the fault is elsewhere (sender rate, render). THE decisive number.
    int rxDistinctVideoFps() const { return m_rxDistinctFps.load(std::memory_order_relaxed); }
    // Decoded frame resolution of the substream the SFU is currently
    // forwarding (changes live when the active simulcast layer switches).
    int rxWidth()  const { return m_rxWidth.load(std::memory_order_relaxed); }
    int rxHeight() const { return m_rxHeight.load(std::memory_order_relaxed); }

    // Per-tile signal-quality glyph support. Mirrors PublishPipeline's
    // outbound-RTP stats pattern exactly (see pollOutboundRtp/onStatsReady
    // there): pollInboundRtp() fires an async webrtcbin "get-stats" each 2 s
    // CallManager stats tick; the reply is parsed on a GStreamer thread and
    // written into m_inboundStats (a shared_ptr cell that outlives this
    // object, never touching `this`), then read back HERE on the Qt main
    // thread one tick later. CallManager buckets the delta through
    // SignalQualityPolicy and publishes the result onto CallParticipant.
    // Public (not just the getters below) so the .cpp's file-scope get-stats
    // context struct can hold a shared_ptr to it without befriending.
    struct InboundStatsCell {
        std::atomic<quint64> packetsLost{0};
        std::atomic<quint64> packetsReceived{0};
        std::atomic<quint64> jitterUs{0};   // latest jitter sample, microseconds
        std::atomic<bool>    valid{false};  // true once a reply has been parsed
    };
    void pollInboundRtp();
    quint64 rxPacketsLost() const {
        return m_inboundStats->packetsLost.load(std::memory_order_relaxed);
    }
    quint64 rxPacketsReceived() const {
        return m_inboundStats->packetsReceived.load(std::memory_order_relaxed);
    }
    // Latest "jitter" sample (ms) across this peer's inbound-rtp entries
    // (max — the worst of audio/video/simulcast legs — since jitter isn't
    // meaningfully summable the way packet counts are).
    double rxJitterMs() const {
        return m_inboundStats->jitterUs.load(std::memory_order_relaxed) / 1000.0;
    }
    // True once at least one get-stats reply has been successfully parsed
    // (packets-lost + packets-received both readable) since this object was
    // constructed. False means "no data yet" — SignalQualityPolicy holds
    // rather than guesses while this is false.
    bool rxStatsValid() const {
        return m_inboundStats->valid.load(std::memory_order_relaxed);
    }

signals:
    void localAnswerReady(const QString &sdp);
    void iceCandidateReady(const QString &candidate, int sdpMLineIndex, const QString &sdpMid);
    void iceGatheringComplete();
    void iceStateChanged(const QString &state);
    void mediaStateReceived(const QString &type);     // unused via webrtcsrc (signaling drives mute)
    void peerClientInfo(const QString &client, const QString &version);
    // Decoded remote-mic peak level (0..1) from a `level` element on this
    // peer's playback chain — drives the per-peer VU meter in the call UI.
    // Without it the remote mic indicator never moved (only the self meter,
    // fed by the publisher's level element, did).
    void audioLevelUpdated(double level);
    void error(const QString &message);
    // The playback sink failed AFTER setAudioOutputDevice moved it: most likely the new
    // endpoint would not open, and this peer is now silent until something re-points it
    // (setAudioOutputDevice again, e.g. back to the default) or rebuilds the subscriber.
    // Emitted at most once per switch and INSTEAD of error(), whose handler only
    // acts on decoder faults; any other sink error still goes to error() as before.
    void audioOutputFailed(const QString &message);
    void sessionEnded();   // SFU ended this feed; CallManager re-subscribes

private:
    void cleanup();
    // GstRSWebRTCSignallableIface implementor (registered once at runtime).
    GObject *makeSignaller();
    void onVideoSample(GstSample *sample);
    // Emit session-started + session-description(offer) into the signaller
    // once BOTH webrtcsrc has emitted "start" and we hold the Janus offer.
    // Drives the answerer handshake; safe to call from either thread.
    void feedOfferToSignaller();

    // webrtcsrc→signaller signal handlers (it emits these ON the signaller;
    // we connect, run before the Rust no-op default, forward to spreed).
    static gboolean sigStart(GObject *signaller, gpointer self);
    static gboolean sigStop(GObject *signaller, gpointer self);
    static gboolean sigSendSdp(GObject *signaller, const gchar *sessionId,
                               GstWebRTCSessionDescription *desc, gpointer self);
    static gboolean sigSendIce(GObject *signaller, const gchar *sessionId,
                               const gchar *candidate, guint mlineIndex,
                               const gchar *mid, gpointer self);
    static gboolean sigEndSession(GObject *signaller, const gchar *sessionId, gpointer self);
    // Signaller emits this with webrtcsrc's internal webrtcbin. Lets us
    // drive ICE directly on webrtcbin if the send-ice signal path is
    // unreliable from C (it lacks .run_last() unlike send-sdp).
    static void onWebrtcbinReady(GObject *signaller, const gchar *peerId,
                                 GstElement *webrtcbin, gpointer self);
    static void onWebrtcbinLocalIce(GstElement *webrtcbin, guint mlineIndex,
                                    gchar *candidate, gpointer self);
    // webrtcsrc's internal webrtcbin owns the real ICE connection state.
    // Without this, iceStateChanged is never emitted and CallManager never
    // leaves "Connecting" even though media is flowing.
    static void onWebrtcbinIceConnState(GstElement *webrtcbin,
                                        GParamSpec *pspec, gpointer self);
    static void onPadAdded(GstElement *src, GstPad *pad, gpointer self);
    static GstFlowReturn onVideoNewSample(GstAppSink *sink, gpointer self);
    // 0.51.x AEC single-pipeline fix: pulls each decoded sample and pushes it to
    // m_farAppsrcExt (the publisher pipeline's far-end mixer) — this IS the
    // playout path now (no per-subscriber wasapi2sink). Streaming thread.
    static GstFlowReturn onAecPlayoutSample(GstAppSink *sink, gpointer self);
    // Async get-stats reply for pollInboundRtp() — runs on a GStreamer thread.
    // Touches ONLY the shared cell passed via the promise's userData (never
    // `this`), exactly like PublishPipeline::onStatsReady, so a late reply
    // racing this subscriber's teardown/rebuild can't UAF.
    static void onInboundStatsReady(GstPromise *promise, gpointer userData);

    QString m_remoteSessionId;
    QString m_sessionId = QStringLiteral("talq");  // our id within the signaller
    GstElement *m_pipeline = nullptr;
    GstElement *m_webrtcsrc = nullptr;
    GstElement *m_webrtcbin = nullptr;  // weak: webrtcsrc-owned, via webrtcbin-ready
    GObject *m_signaller = nullptr;
    GstElement *m_videoConvert = nullptr;
    // The decoded-video appsink. Created + stored on the GStreamer STREAMING thread
    // in onPadAdded; its "new-sample" handler is disconnected from the Qt MAIN thread
    // in cleanup(). 0.52.17: we now hold OUR OWN ref on it (taken in onPadAdded under
    // m_videoSinkMutex, dropped in cleanup after the disconnect) so the pipeline's
    // detached NULL/unref worker can't free it under cleanup's signal-disconnect —
    // that borrowed-pointer UAF faulted in libgobject on hangup (the 0.52.16
    // deleteLater() fix was downstream of this and didn't cover it).
    GstElement *m_videoAppsink = nullptr;
    // The audio playback sink(s) onPadAdded built, each with OUR ref, published and
    // cleared under m_videoSinkMutex exactly like m_videoAppsink. Kept so
    // setAudioOutputDevice can move a live sink to another endpoint, and so the bus
    // watch can tell a playback-device error from any other. Normally one.
    std::vector<GstElement *> m_audioSinks;
    std::shared_ptr<AudioOutputCell> m_audioOutput{std::make_shared<AudioOutputCell>()};
    std::atomic<bool> m_audioSwitched{false};        // setAudioOutputDevice moved a live sink
    std::atomic<bool> m_audioFailureReported{false}; // audioOutputFailed already emitted for the latest switch
    // Serializes onPadAdded's pad-attach (the gst_bin_add_many into m_pipeline + the
    // m_videoAppsink / m_audioSinks ref-store, video AND audio) against cleanup's
    // snapshot+null of those and m_pipeline. Held by both sides so a streaming-thread pad-add
    // can't attach into / ref past a pipeline the main thread is tearing down.
    std::mutex  m_videoSinkMutex;
    // Set true at the very top of cleanup(); onPadAdded bails immediately if set, so a
    // late streaming-thread pad event can't build/attach a new appsink into a pipeline
    // the main thread is already tearing down. Mirrors PublishPipeline::m_shuttingDown.
    std::atomic<bool> m_shuttingDown{false};
    VideoFrameProvider *m_videoProvider = nullptr;
    // Keyframe-stall watchdog: if no frame decodes shortly after ICE connects,
    // the first IDR was lost and the tile sits frozen on "Starting…" — re-request
    // a keyframe (PLI) every 2.5 s up to 5× until the first frame arrives.
    QTimer            *m_keyframeWatchdog = nullptr;   // child of this (main thread)
    std::atomic<bool>  m_decodedAnyFrame{false};       // set on the streaming thread
    int                m_keyframePliRetriesLeft = 0;
    // D1 — PERSISTENT mid-call decode-liveness watchdog (the bootstrap watchdog
    // above disarms after the first frame). Runs for the whole connection: if
    // frames keep arriving but the decoder is CONCEALING (distinct-content fps
    // collapses while delivered fps stays up) or the inter-frame gap blows out,
    // re-request a keyframe to recover without waiting for the ~12s full rebuild.
    QTimer            *m_livenessWatchdog = nullptr;
    // Receive-side jitterbuffer statistics, logged every 10 s ("[RXSTATS]"). The
    // log had no loss, lateness or retransmission figures for the receive path
    // at all, so a stretch of choppy audio could not be explained afterwards.
    // Main thread only (the timer lives on it).
    struct JbPrev { quint64 pushed = 0, lost = 0, late = 0, dup = 0, rtx = 0, rtxOk = 0; };
    QTimer            *m_rxStatsTimer = nullptr;
    QHash<quintptr, JbPrev> m_jbPrev;                   // keyed by the jitterbuffer element
    void               logReceiveStats();
    int                m_livenessBadTicks = 0;
    int                m_livenessPliCooldown = 0;   // ticks remaining before another forced keyframe
    // 0.51.x AEC single-pipeline fix: external appsrc (publisher pipeline's
    // far-end mixer) that decoded audio is pushed into INSTEAD of a per-sub
    // wasapi2sink. Refed in setFarEndAppsrc, unrefed in cleanup (after the
    // appsink is disconnected) so a late streaming-thread push can't UAF it.
    // The streaming-thread push (onAecPlayoutSample) reads this while the Qt
    // thread swaps it (setFarEndAppsrc re-points to a new publisher mixer on a
    // publisher rebuild). Guarded by m_farAppsrcMutex: the reader takes a ref
    // UNDER the lock so the writer's unref can't free it mid-push (an atomic
    // pointer can't fix this — load + ref aren't one atomic step).
    GstElement *m_farAppsrcExt   = nullptr;
    std::mutex  m_farAppsrcMutex;
    GstElement *m_aecPlayoutSink = nullptr;  // the appsink feeding m_farAppsrcExt
    // RX video-rate probe (#111): measures the cadence of decoded frames
    // actually arriving from webrtcsrc, with their buffer-PTS deltas.
    // Distinguishes "sender only emits ~1 fps" (ptsΔ ≈ frame interval, e.g.
    // ~1000 ms) from "receiver/decoder drops frames" (ptsΔ ≈ 33 ms but few
    // pulled). Logged once per ~1 s window.
    qint64  m_rxWinStartUs = 0;   // streaming-thread only
    int     m_rxFrames     = 0;   // streaming-thread only
    quint64 m_rxLastPtsNs  = 0;   // streaming-thread only
    quint64 m_rxDtSumNs    = 0;   // streaming-thread only
    quint64 m_rxLastHash   = 0;   // streaming-thread only — last frame fingerprint
    int     m_rxDistinct   = 0;   // streaming-thread only — distinct frames in window
    std::atomic<int> m_rxFps{0};         // delivered fps, published to UI thread
    std::atomic<int> m_rxPtsGapMs{0};    // mean PTS gap ms, published to UI thread
    std::atomic<int> m_rxDistinctFps{0}; // distinct-content fps, published to UI thread
    std::atomic<int> m_rxWidth{0};       // decoded frame width (active substream)
    std::atomic<int> m_rxHeight{0};      // decoded frame height (active substream)
    // RX audio-level probe: accumulates the playback `level` element's peak dB
    // over a ~5 s window and logs one line. Distinguishes remote audio that is
    // FLOWING BUT SILENT (peak stuck at the floor — a sender publishing nothing,
    // e.g. a virtual mixer endpoint that opens cleanly and carries no voice)
    // from audio that never arrived at all (no line logged). Those two cases
    // look identical in a "their audio arrived, I heard nothing" report, and
    // neither was answerable from the log before. Bus-watch thread only
    // (gst_bus_add_watch dispatches on the main context) — no atomics needed.
    qint64 m_rxAudWinStartUs = 0;      // bus-watch thread only
    int    m_rxAudMsgs       = 0;      // bus-watch thread only
    double m_rxAudPeakDb     = -120.0; // bus-watch thread only — window maximum
    // Bounds the decoded-frame hand-off to the Qt main thread. Without it a
    // main thread that cannot keep up (weak box software-decoding a 1080p
    // screen share) accumulates one full GstSample per frame until the process
    // is OOM-killed. Per-subscriber so a struggling peer can't starve others.
    talq::FrameHandoffGate m_videoHandoff;
    // Inbound-RTP stats cell for the per-tile signal-quality glyph (struct
    // defined in the public section above). A SHARED-PTR cell (not raw
    // members) so pollInboundRtp's async reply callback NEVER dereferences
    // `this` — it writes only the cell, which outlives this object if a late
    // reply races teardown. Same discipline as PublishPipeline's
    // m_outboundPacketsSent cell.
    std::shared_ptr<InboundStatsCell> m_inboundStats{std::make_shared<InboundStatsCell>()};
    QString m_videoCodec;
    bool m_running = false;
    bool m_offerDelivered = false;     // session-started+session-description emitted
    bool m_webrtcStarted = false;      // webrtcsrc emitted "start" on the signaller
    std::atomic<int> m_lastIceConnState{-1};   // de-dup webrtcbin ice-connection-state notify (GStreamer thread; read by iceStateName())
    std::atomic<int> m_remoteCandidatesGiven{0};   // addIceCandidate() calls, see remoteCandidatesGiven()
    std::atomic<qint64> m_offerDeliveredMs{0};     // wall-clock ms the offer reached webrtcsrc; 0 = not yet
    QString m_pendingOffer;            // Janus offer SDP, held until both ready
    QList<QPair<int, QString>> m_pendingRemoteIce;  // mline, candidate
    QMutex m_feedMutex;                // serialises feedOfferToSignaller (2 threads)
    guint m_busWatchId = 0;
};
