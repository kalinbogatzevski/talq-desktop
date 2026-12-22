#include "core/SubscribeWebrtcSrc.h"
#include "core/RtcpVideoFirst.h"
#include <QCoreApplication>
#include <gst/rtp/gstrtpbuffer.h>  // GST_RTP_BUFFER_FLAG_RETRANSMISSION (#217 test drop)
#include "core/VideoFrameProvider.h"
#include "core/LeakStats.h"
#include "core/TurnList.h"
#include "core/AudioDeviceLog.h"
#include "core/AudioSinkDiscont.h"
#include <QDateTime>
#include <QDebug>
#include <QPointer>
#include <QRegularExpression>
#include <QSettings>
#include <QUrl>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>   // 0.51.x AEC: push decoded audio to the publisher far-end mixer
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>

// ── Custom Signallable GObject ────────────────────────────────────────
// gst-plugins-rs webrtcsrc takes a construct-only `signaller` GObject
// implementing the `GstRSWebRTCSignallableIface` interface (from
// gst-plugin-webrtc src/signaller/iface.rs, plugin 0.15.0).
//
// CRUCIAL: the interface vtable (SignallableInterface) holds *Rust* `fn`
// pointers taking *Rust* types — `fn(&Signallable, &str, ...)` where
// `&str` is a 2-word fat pointer and `Option<String>` a 3-word struct,
// using the Rust (not extern "C") calling convention. A C struct/function
// can NEVER be ABI-compatible with that, so writing the vtable from C
// segfaults the moment webrtcsrc calls `(vtable.send_sdp)(...)`. The Rust
// defaults are confirmed empty no-ops, so we DO NOT touch the vtable
// (NULL interface_init keeps the safe defaults) and drive the whole
// handshake through GObject *signals*, which marshal via GValue/GType —
// a stable C ABI. webrtcsrc EMITS start/stop/send-session-description/
// send-ice/end-session ON the signaller (we connect); we EMIT
// session-started→session-description(offer)→handle-ice back into it.
// All logic stays in SubscribeWebrtcSrc; the GObject is a bare shell.
namespace {

struct TalqSig      { GObject parent; };
struct TalqSigClass { GObjectClass parent; };

enum { PROP_0, PROP_MANUAL_SDP_MUNGING };

void talqsig_get_property(GObject *, guint prop_id, GValue *value, GParamSpec *pspec)
{
    if (prop_id == PROP_MANUAL_SDP_MUNGING) g_value_set_boolean(value, FALSE);
    else G_OBJECT_WARN_INVALID_PROPERTY_ID(nullptr, prop_id, pspec);
}
void talqsig_set_property(GObject *, guint, const GValue *, GParamSpec *) {}

void talqsig_class_init(gpointer g_class, gpointer)
{
    auto *oc = G_OBJECT_CLASS(g_class);
    oc->get_property = talqsig_get_property;
    oc->set_property = talqsig_set_property;
    // Interface property — an implementor MUST override it or g_object_get
    // on the signaller criticals. read-only, always FALSE (webrtcsrc owns
    // SDP munging).
    g_object_class_override_property(oc, PROP_MANUAL_SDP_MUNGING,
                                     "manual-sdp-munging");
}

// GLib does NOT copy an interface's default vtable into a *static C*
// implementor — with a NULL interface_init our SignallableInterface
// slots stay g_malloc0'd (NULL). webrtcsrc's Rust RUN_LAST class
// handlers do `(vtable.start)(this)` etc., so a NULL slot is an
// instant 0xC0000005. We can't synthesise those slots from C (they
// take Rust types / Rust ABI), but the Rust default_init already
// filled the interface's DEFAULT vtable with the safe Rust no-op
// fns. Copy those pointer VALUES (just pointers — copying is
// ABI-neutral; we never call them ourselves) into our vtable.
//
// gst-plugins-rs 0.15.0 SignallableInterface = GTypeInterface + these
// exactly 5 fn-ptr slots, in this order (src/signaller/iface.rs). We
// copy by field, NOT memcpy+g_type_query: g_type_query does not work
// on interface types (class_size==0 → size underflow → the gigabyte
// memcpy that WAS this crash, between ck1 and ck2).
struct SignallableVtableABI {
    GTypeInterface parent;
    gpointer start;
    gpointer stop;
    gpointer send_sdp;
    gpointer add_ice;
    gpointer end_session;
};

void talqsig_iface_init(gpointer g_iface, gpointer)
{
    GType it = g_type_from_name("GstRSWebRTCSignallableIface");
    if (!it) return;
    gpointer dflt = g_type_default_interface_peek(it);
    if (!dflt) dflt = g_type_default_interface_ref(it);  // populate + keep
    if (!dflt) return;
    auto *d = static_cast<SignallableVtableABI*>(dflt);
    auto *m = static_cast<SignallableVtableABI*>(g_iface);
    m->start       = d->start;        // = Rust Signallable::start (no-op)
    m->stop        = d->stop;
    m->send_sdp    = d->send_sdp;
    m->add_ice     = d->add_ice;
    m->end_session = d->end_session;
}

GType talq_signaller_get_type()
{
    static gsize t = 0;
    if (g_once_init_enter(&t)) {
        GType base = g_type_register_static_simple(
            G_TYPE_OBJECT, "TalqWebrtcSignaller",
            sizeof(TalqSigClass), (GClassInitFunc)talqsig_class_init,
            sizeof(TalqSig), nullptr, (GTypeFlags)0);
        GType iface = g_type_from_name("GstRSWebRTCSignallableIface");
        if (iface) {
            // interface_init copies the Rust no-op default vtable into our
            // per-type vtable (GLib won't, and a zeroed vtable = NULL-call
            // crash). We never synthesise the slots ourselves.
            GInterfaceInfo info = { talqsig_iface_init, nullptr, nullptr };
            g_type_add_interface_static(base, iface, &info);
        } else {
            qWarning() << "SubscribeWebrtcSrc: GstRSWebRTCSignallableIface "
                          "missing — libgstrswebrtc not loaded";
        }
        g_once_init_leave(&t, base);
    }
    return t;
}

// webrtcsrc's turn-servers / video-codecs / audio-codecs are
// "GstValueArray of gchararray", NOT a GStrv. Passing a char** to
// g_object_set makes GLib read garbage as the array length (the 51 GB
// g_malloc abort). Build a proper GST_TYPE_ARRAY GValue instead.
void setStringArrayProp(GstElement *e, const char *prop,
                        const QList<QByteArray> &vals)
{
    GValue arr = G_VALUE_INIT;
    g_value_init(&arr, GST_TYPE_ARRAY);
    GValue s = G_VALUE_INIT;
    g_value_init(&s, G_TYPE_STRING);
    for (const QByteArray &v : vals) {
        g_value_set_string(&s, v.constData());
        gst_value_array_append_value(&arr, &s);
    }
    g_value_unset(&s);
    g_object_set_property(G_OBJECT(e), prop, &arr);
    g_value_unset(&arr);
}

// DTLS-SRTP deep-dive: dump only the negotiation-critical SDP lines
// (no ICE pwd / no full SDP). a=setup decides the DTLS client/server
// role — if offer and answer pick the SAME role, DTLS deadlocks and
// srtp never keys. ssrc/rtpmap reveal the SSRC-caps mismatch.
void logSdpKeys(const char *tag, const QString &sdp)
{
    const auto lines = sdp.split('\n');
    for (const auto &raw : lines) {
        const QString l = raw.trimmed();
        if (l.startsWith("m=") || l.startsWith("a=setup") ||
            l.startsWith("a=fingerprint") || l.startsWith("a=ice-ufrag") ||
            l.startsWith("a=mid") || l.startsWith("a=group") ||
            l.startsWith("a=rtpmap") || l.startsWith("a=ssrc") ||
            l.startsWith("a=sendrecv") || l.startsWith("a=recvonly") ||
            l.startsWith("a=sendonly") || l.startsWith("a=inactive") ||
            l.startsWith("a=rtcp-mux") || l.startsWith("a=bundle-only") ||
            l.startsWith("a=rtcp-fb") || l.startsWith("a=fmtp"))   // what keyframe requests / NACK may use
            qDebug().noquote() << "  [" << tag << "]" << l.left(90);
    }
}

// Points `sink` at the endpoint `cell` currently wants. Blocks until wasapi2's I/O thread
// acknowledges the set (an INFINITE wait inside the element), so it runs only on a streaming
// thread for a sink that is not open yet, or on GStreamer's pool thread for a live one, never
// on the Qt main thread. GStreamer 1.28's wasapi2sink treats a "device" change while it is
// open as a live switch: it builds the new WASAPI context in the background, swaps it in and
// restarts streaming, so the pipeline keeps running (read in the 1.28.1 source, not tested).
//
// The pool runs tasks in parallel and in no fixed order, so two quick switches could land
// last-pick-first. Each set therefore applies the id wanted when it RUNS, one set at a time:
// whichever runs last applies the newest pick.
void applyAudioOutput(SubscribeWebrtcSrc::AudioOutputCell &cell, GstElement *sink)
{
    if (!g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "device"))
        return;   // the autoaudiosink fallback picks its own device
    std::lock_guard<std::mutex> one(cell.applyMx);
    QByteArray id;
    {
        std::lock_guard<std::mutex> lk(cell.wantedMx);
        id = cell.wanted;
    }
    // NULL for the system default, explicitly: leaving the property alone would keep
    // whatever endpoint the sink was on.
    g_object_set(sink, "device", id.isEmpty() ? nullptr : id.constData(), nullptr);

    // [AUDDEV] (diagnosis only): read back what the sink now holds, here where the set ran,
    // never on the Qt thread (the element keeps its lock through a live switch). NULL = the
    // default was requested. These reads are cheap; the endpoint-name lookup (COM, the audio
    // service) and the log line run on GStreamer's pool thread, so the sink's start is not
    // held up by them.
    gchar *dev = nullptr;
    g_object_get(sink, "device", &dev, nullptr);
    gint64 bufferUs = -1, latencyUs = -1;
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "buffer-time")
        && g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "latency-time"))
        g_object_get(sink, "buffer-time", &bufferUs, "latency-time", &latencyUs, nullptr);
    struct BoundCtx {
        QByteArray tag, id, factory;
        gint64 bufferUs, latencyUs;
    };
    auto *bound = new BoundCtx{ {}, (dev && *dev) ? QByteArray(dev) : QByteArray(), {}, bufferUs, latencyUs };
    g_free(dev);
    if (GstElementFactory *f = gst_element_get_factory(sink))
        bound->factory = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f));
    {
        std::lock_guard<std::mutex> lk(cell.wantedMx);
        bound->tag = cell.tag;
    }
    {
        std::lock_guard<std::mutex> lk(cell.boundMx);
        cell.boundShown = bound->id.isEmpty() ? QByteArrayLiteral("<default>") : bound->id;
        cell.bufferTimeUs = bufferUs;
        cell.latencyTimeUs = latencyUs;
    }
    gst_element_call_async(sink,
        [](GstElement *, gpointer user) {
            const BoundCtx &b = *static_cast<BoundCtx *>(user);
            // For "<default>": the default render endpoint's name as of now.
            const QString name = talq::audioEndpointFriendlyName(b.id, /*render=*/true);
            QString shown = b.id.isEmpty() ? QStringLiteral("<default>") : QString::fromUtf8(b.id);
            if (!name.isEmpty())
                shown += b.id.isEmpty() ? QStringLiteral(" (now \"%1\")").arg(name) : QStringLiteral(" \"%1\"").arg(name);
            qInfo().noquote().nospace() << "[AUDDEV] playback " << QString::fromUtf8(b.tag) << ": "
                                        << QString::fromUtf8(b.factory) << " device=" << shown
                                        << " buffer-time=" << b.bufferUs << "us latency-time=" << b.latencyUs << "us"
                                        << " resyncWatch=" << (talq::audioSinkDiscontWatchActive() ? "on" : "off");
        },
        bound, [](gpointer user) { delete static_cast<BoundCtx *>(user); });
}

bool isWasapi2Sink(GstElement *e)
{
    GstElementFactory *f = gst_element_get_factory(e);
    return f && g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)), "wasapi2sink") == 0;
}

// ── Loss-driven keyframe requests (1.0.7) ────────────────────────────
// Before this, a keyframe was requested only at connect, by the bootstrap watchdog, and by the
// liveness watchdog once a picture had been FROZEN for ~6 s. A picture scrambled by a lost
// packet but still moving waited for the sender's next periodic keyframe, about 2 s. Ivan's
// 720p layer arrived with 7.9% loss that Janus could not repair, so that wait came round all
// the time.
//
// Where the losses are seen (read in the 1.28.9 sources, not yet confirmed on the wire):
// webrtcbin runs rtpbin with do-lost=TRUE, so each receive jitterbuffer pushes a
// "GstRTPPacketLost" event downstream for every packet it gives up on, after any
// retransmission attempts. rtpptdemux forwards it on the payload's pad, rtpulpfecdec forwards
// it unless FEC repaired the packet, and webrtcsrc links that webrtcbin pad straight into
// decodebin3, whose parsebin plugs the depayloader. So the depayloader's sink pad sees exactly
// the losses nothing could repair. A GstForceKeyUnit pushed UPSTREAM from that pad takes the
// path rtph264depay's own request-keyframe uses: rtpptdemux adds "payload", rtpssrcdemux adds
// "ssrc", and rtpsession turns it into RTCP feedback for that SSRC.
//
// It must go out as a PLI, not a FIR (seen live 2026-12-02 against Janus 1.4.1, read in its
// source). A recvonly subscriber's RTCP carries no sender SSRC Janus knows, so Janus picks the
// stream from the first receiver SSRC it finds (janus_rtcp_get_receiver_ssrc): a report block,
// a NACK's media SSRC or a PLI's. It does not look inside a FIR, so an early-feedback RTCP that
// holds only a FIR is dropped as "unknown SSRC" without a log line and the sender never hears
// of it. rtpsession sends a FIR when all-headers is TRUE and the caps carry "ccm fir" (Janus
// always offers it), a PLI otherwise, so every keyframe request here and in SubscribePipeline
// says all-headers=FALSE. TalQ desktop senders hid this for years: their periodic keyframe came
// within a second or two anyway. A phone sends one only when asked (TalQ Android, libwebrtc).
//
// Each request costs the sender an IDR. Janus also copies a PLI to every simulcast layer of
// the publisher, and an uplink that is losing packets loses big keyframes first. So requests
// are throttled: at least 1500 ms apart. If loss is still there when the next one falls due,
// less than two gaps after the last, the keyframe did not clear it, so the gap doubles, up to
// 8000 ms. It returns to 1500 ms after 10 s without loss. Deliberately NOT rtph264depay's
// request-keyframe (unthrottled, fires on every DISCONT) nor wait-for-keyframe (at 7.9% loss
// the picture would almost never resume).
//
// Loss still there when a request falls due at 8000 ms is continuous, and requests then stop
// until 10 s pass without loss. They cannot repair the picture then: at 7.9% loss a 720p
// keyframe of about 50 packets arrives whole only about 1.6% of the time (0.921^50). A TalQ
// desktop sender's own 30-frame GOP brings a keyframe within about 2 s anyway (a phone does
// not: see "Following a request up" below, which asks once the loss has stopped). And every
// request is one more keyframe on all three layers of a sender that is already losing
// packets: the liveness watchdog's rule, a forced keyframe only burdens a starved sender.
// Sporadic loss keeps the 1.5-8 s requests.
//
// In a group call every viewer of a sender has its own throttle, and Janus delays a request
// that comes within 1 s of the previous one instead of dropping it, so the requests of all
// its viewers add up at the sender. Each sender has about as many viewers as we have remote
// peers (setRemotePeerCount), so the gap is never below 1500 ms per remote peer, with the
// back-off and the pause on top. The total per sender then stays near one per 1.5 s.
//
// The other keyframe requests in this file (ICE-connected, the bootstrap and liveness
// watchdogs) stamp the same throttle, so a loss right after one of them does not ask again;
// they do not count toward the back-off. Expect one extra request when a stopped video stream
// starts again: its first loss passes the throttle. TALQ_NO_LOSS_PLI=1 (any non-zero number)
// switches it off for an A/B; 0 or a non-number leaves it on.
//
// Following a request up. All of the above assumed the sender's next periodic keyframe is
// never far away. TalQ Android (libwebrtc's hardware encoder factory) sends none: its
// periodic interval is 3600 s, so a keyframe comes only when asked. Two cases then left the
// picture scrambled for minutes (2026-12-02: two requests, six lost packets, garbage on
// d3d11h264dec, which conceals nothing, for the remaining three minutes of the call):
//   - a loss inside the hold-off was dropped, and no later loss came to ask again;
//   - the keyframe that answered a request was itself damaged, or never came.
// Both are the same condition: a loss newer than the last keyframe that came through WHOLE.
// A buffer probe on the depayloader's src pad (onDepayBuffer) finds those keyframes, and the
// 2 s pollInboundRtp tick (requestKeyframeIfStillNeeded, main thread) asks again while the
// condition holds: only once 1 s has passed without a loss event (while loss keeps coming
// the loss path above owns the requests), no sooner than the current gap after the last
// request sent, and at most 3 times until a whole keyframe arrives. A request made for a
// loss newer than the last request stands in for the one the hold-off dropped, so it takes
// the same back-off step; one made only because the keyframe is missing does not, a missing
// keyframe is not loss. Once paused, the loss must have stopped for a whole gap (8 s, or
// the per-peer floor), so a lull between two events of a continuous loss does not end the
// pause; the request then goes out about one gap after the loss stopped. With the 2 s tick,
// "1 s after the request" is in practice 1.5-3.5 s; the log line gives the real wait.
//
// "Whole" is judged here, because the depayloader's keyframe flag is not enough (1.28.9
// gstrtph264depay.c): it clears DELTA_UNIT for SPS and PPS too. With one buffer per NAL
// (its default when downstream caps name no alignment, which is how h264parse's template
// reads; not tested, and both framings are handled) the parameter sets of a keyframe whose
// IDR slice was lost still come out flagged as a keyframe. So for H.264 a keyframe opens at an IDR slice
// (NAL type 5) that starts the picture (first_mb_in_slice 0), and counts once the next
// delta buffer arrives with no packet-lost event in between: that covers a first, middle or
// last slice lost, and a single-slice IDR with a lost fragment never comes out at all. VP8
// comes out one frame per buffer, so there the flag itself opens the keyframe. If none of
// this ever matches (another depayloader, another framing), no keyframe is ever noted and
// the cost is 3 extra requests per stream, after which only the loss path above asks.
//
// The sender's own keyframes. The follow-up above is right for a sender with none, and costs
// a sender that has them up to 3 extra IDRs per loss episode: a desktop camera at 15 fps with a
// 2 s GOP brings its next keyframe in a moment anyway, and every extra one is bigger than a
// delta frame on an uplink that is already losing packets. So the cell learns whether the
// sender sends them: every keyframe that comes out of the depayloader (whole or damaged) is
// timed, and a gap between two keyframes with NO request of ours sent inside it is a clean gap.
// Two clean gaps in a row that agree within 25% are the sender's period (a gap that holds a
// request starts the run over: that keyframe may be its answer, not the sender's rhythm). Once
// known, the tick holds its follow-up until one period (plus the same 25%, for jitter) has
// passed since the last keyframe, whole or not, because the next periodic one is due then. It
// asks as before after that, so a sender that stopped sending them costs one period, not the
// repair. One odd gap never ends a learned period; two agreeing clean gaps replace it.
// The loss path (onDepayEvent) is not held, and a keyframe another viewer of the same sender
// asked for looks like the sender's own here; two of them agreeing within 25% is unlikely.
constexpr qint64 kLossQuietUs = 1 * G_USEC_PER_SEC;   // no loss event for this long: the loss has stopped
constexpr int kTickTries = 3;                         // tick requests per missing keyframe
constexpr int kKeyPeriodTolerancePct = 25;            // two gaps "agree", and a period is "up" this much late

bool keyGapsAgree(qint64 a, qint64 b)
{
    const qint64 hi = qMax(a, b);
    return hi > 0 && (hi - qMin(a, b)) * 100 <= hi * kKeyPeriodTolerancePct;
}

// The learned period for the [RXKEY] lines.
QByteArray keyPeriodText(qint64 periodUs)
{
    return periodUs > 0 ? ", sender keyframe period " + QByteArray::number(periodUs / 1000) + " ms"
                        : QByteArray(", sender keyframe period unknown");
}

using LossPliCellPtr = std::shared_ptr<SubscribeWebrtcSrc::LossPliCell>;

void deleteLossPliCell(gpointer p) { delete static_cast<LossPliCellPtr *>(p); }
void deleteLossPliCellClosure(gpointer p, GClosure *) { delete static_cast<LossPliCellPtr *>(p); }

// Remote participants in the call (SubscribeWebrtcSrc::setRemotePeerCount). One for the whole
// process, because it describes the call, not a stream: every subscriber's throttle reads it.
std::atomic<int> s_remotePeers{1};

// Downstream-event probe on a video depayloader's sink pad. Streaming thread (the
// jitterbuffer's output thread). Always returns OK: the depayloader still needs the event to
// turn the hole into a GAP for the decoder.
GstPadProbeReturn onDepayEvent(GstPad *pad, GstPadProbeInfo *info, gpointer user)
{
    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
    if (!ev || GST_EVENT_TYPE(ev) != GST_EVENT_CUSTOM_DOWNSTREAM
        || !gst_event_has_name(ev, "GstRTPPacketLost"))
        return GST_PAD_PROBE_OK;
    SubscribeWebrtcSrc::LossPliCell &cell = **static_cast<LossPliCellPtr *>(user);
    if (cell.stopped.load(std::memory_order_relaxed))
        return GST_PAD_PROBE_OK;
    // A loss while a keyframe is passing (onDepayBuffer) hit that keyframe, or the frame right
    // after it: either way it has not repaired the picture.
    if (cell.keyOpenUs.load(std::memory_order_relaxed) != 0)
        cell.keyHit.store(true, std::memory_order_relaxed);

    const qint64 nowUs = g_get_monotonic_time();
    // Read on every event: the call grows and shrinks while the stream runs.
    const int floorMs = 1500 * qMax(1, s_remotePeers.load(std::memory_order_relaxed));
    quint64 n = 0;                                   // this request's number, taken under the lock
    int nextGapMs = 0;                               // stays 0 when the request is held back
    bool pausing = false;                            // this event started a pause: log it once
    qint64 periodUs = 0;                             // the sender's learned keyframe period, for the log
    {
        std::lock_guard<std::mutex> lk(cell.mx);
        periodUs = cell.periodUs;
        if (cell.lastLossUs != 0 && nowUs - cell.lastLossUs >= 10 * G_USEC_PER_SEC)
            cell.gapMs = 1500;                       // 10 s without loss: start over
        cell.lastLossUs = nowUs;                     // every event, so the 10 s reset is honest
        // The back-off step, but never below the group-call floor. The back-off and the pause
        // below use this same gap, or a floor above the step would keep every due request
        // outside the "two gaps" window and requests would go on at the floor forever.
        const qint64 gapUs = qint64(qMax(cell.gapMs, floorMs)) * 1000;
        // Throttled. Not forgotten: lastLossUs above is now newer than the last whole
        // keyframe, so the tick asks once the gap is over if no keyframe came by then.
        if (cell.lastPliUs != 0 && nowUs - cell.lastPliUs < gapUs)
            return GST_PAD_PROBE_OK;
        // A request is due. Loss less than two gaps after the last loss request means its
        // keyframe did not clear it. Judged only now, when a request is due: one burst brings
        // many lost events within milliseconds, and those must not ratchet the gap by
        // themselves. Counted from lastLossPliUs, so a watchdog's request does not ratchet it.
        const bool stillLossy = cell.lastLossPliUs != 0 && nowUs - cell.lastLossPliUs < 2 * gapUs;
        if (stillLossy && cell.gapMs >= 8000) {
            // Continuous loss: hold the request back (see the top of this section). Both
            // stamps move, so the same test comes round one gap later and the pause lasts as
            // long as the loss; the 10 s reset above re-arms requests.
            cell.lastPliUs = cell.lastLossPliUs = nowUs;
            pausing = !cell.paused;
            cell.paused = true;
        } else {
            if (stillLossy)
                cell.gapMs = qMin(cell.gapMs * 2, 8000);
            cell.lastPliUs = cell.lastLossPliUs = cell.lastReqUs = nowUs;
            cell.paused = false;
            nextGapMs = qMax(cell.gapMs, floorMs);
            // The request the tick follows up and the "keyframe arrived" line answers.
            n = cell.plis.fetch_add(1, std::memory_order_relaxed) + 1;
            cell.awaitUs = nowUs;
            cell.awaitN = n;
        }
    }
    if (nextGapMs == 0) {
        cell.skipped.fetch_add(1, std::memory_order_relaxed);
        if (pausing)
            qInfo().nospace() << cell.logPrefix.constData() << cell.tag.constData()
                              << ": loss continuous, keyframe requests paused until the loss stops"
                              << keyPeriodText(periodUs).constData();
        return GST_PAD_PROBE_OK;
    }
    // FALSE: the request never reached rtpsession, or rtpsession could not use it (unknown
    // SSRC, no PLI/FIR feedback negotiated), so nothing was sent. TRUE is not proof that it
    // went out; webrtcbin's fir-count / pli-count is. Counted in plis either way.
    const gboolean taken = gst_pad_push_event(pad, gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM,
        gst_structure_new("GstForceKeyUnit", "all-headers", G_TYPE_BOOLEAN, FALSE, nullptr)));
    guint seq = 0;
    QByteArray seqText;                              // rtpulpfecdec removes the seqnum it could not repair
    if (const GstStructure *ls = gst_event_get_structure(ev); ls && gst_structure_get_uint(ls, "seqnum", &seq))
        seqText = " seq " + QByteArray::number(seq);
    qInfo().nospace() << cell.logPrefix.constData() << cell.tag.constData() << ": lost packet" << seqText.constData()
                      << " -> keyframe request #" << n
                      << (taken ? "" : " REFUSED upstream (nothing sent)")
                      << ", next one no sooner than " << nextGapMs << " ms"
                      << keyPeriodText(periodUs).constData();
    return GST_PAD_PROBE_OK;
}

// Where the first IDR slice in the first 256 bytes of a depayloader output buffer begins:
// 1 = at the top of the picture (first_mb_in_slice 0, coded as a single 1 bit), 0 = further
// down (the slices before it are missing), -1 = no IDR slice found. rtph264depay puts 4 bytes
// before every NAL: a 00 00 00 01 start code (byte-stream) or its length (avc). 256 bytes
// reach past SPS + PPS when the depayloader merges an access unit into one buffer; with one
// NAL per buffer (what decodebin3 negotiates) only bytes 4 and 5 matter. Copies those bytes
// instead of mapping, so a multi-memory buffer is not merged for it.
int h264IdrStart(GstBuffer *buf)
{
    guint8 d[256];
    const gsize n = gst_buffer_extract(buf, 0, d, sizeof d);
    const bool byteStream = n >= 4 && d[0] == 0 && d[1] == 0 && d[2] == 0 && d[3] == 1;
    gsize pos = 0;
    while (pos + 5 < n) {
        if ((d[pos + 4] & 0x1f) == 5)
            return (d[pos + 5] & 0x80) ? 1 : 0;
        if (byteStream) {
            gsize next = pos + 4;
            while (next + 4 <= n && !(d[next] == 0 && d[next + 1] == 0 && d[next + 2] == 0 && d[next + 3] == 1))
                ++next;
            if (next + 4 > n)
                return -1;
            pos = next;
        } else {
            const gsize len = (gsize(d[pos]) << 24) | (gsize(d[pos + 1]) << 16) | (gsize(d[pos + 2]) << 8) | d[pos + 3];
            if (len == 0 || len > n)
                return -1;                           // not a length, or the next NAL is past what was copied
            pos += 4 + len;
        }
    }
    return -1;
}

// Times a keyframe that began at openUs (whole or damaged) against the one before it, for the
// sender's own period (see "The sender's own keyframes"). Under cell.mx. Returns what to log
// once the lock is released (no [RXKEY] prefix), or nothing.
QByteArray noteKeyframeTiming(SubscribeWebrtcSrc::LossPliCell &cell, qint64 openUs)
{
    const qint64 prevUs = cell.lastKeyAnyUs;
    cell.lastKeyAnyUs = openUs;
    if (prevUs == 0 || openUs <= prevUs)
        return {};
    const qint64 gapUs = openUs - prevUs;
    if (cell.lastReqUs > prevUs) {                   // a request of ours went out inside it: it may be the answer
        cell.cleanGapUs = 0;
        return {};
    }
    const qint64 lastCleanUs = cell.cleanGapUs;
    cell.cleanGapUs = gapUs;
    // Never unlearned by one odd gap: a request of another viewer of the same sender, or the
    // answer to one of ours right behind a periodic keyframe, makes a short one, and the hold
    // is most needed exactly while loss goes on. Two clean gaps in a row that agree replace it;
    // a sender that stopped costs the tick at most one period (requestKeyframeIfStillNeeded).
    if (lastCleanUs == 0 || !keyGapsAgree(lastCleanUs, gapUs))
        return {};
    const bool changed = cell.periodUs == 0 || !keyGapsAgree(cell.periodUs, gapUs);
    cell.periodUs = gapUs;
    if (!changed)
        return {};
    return ": the sender sends keyframes on its own, one every " + QByteArray::number(gapUs / 1000)
           + " ms (clean gaps " + QByteArray::number(lastCleanUs / 1000) + " and "
           + QByteArray::number(gapUs / 1000) + " ms); the follow-up now waits for the next one";
}

// The keyframe open at openUs is complete: the first delta buffer after it came, or another
// keyframe began. It repaired the picture unless a loss fell inside it (onDepayEvent) or it
// began below its first slice. Streaming thread; takes the cell's lock once per keyframe.
void closeKeyframe(SubscribeWebrtcSrc::LossPliCell &cell, qint64 openUs)
{
    cell.keyOpenUs.store(0, std::memory_order_relaxed);
    const bool damaged = cell.keyHit.exchange(false, std::memory_order_relaxed);
    QByteArray learned;
    qint64 awaitedUs = 0, periodUs = 0;
    quint64 awaitedN = 0;
    {
        std::lock_guard<std::mutex> lk(cell.mx);
        learned = noteKeyframeTiming(cell, openUs);
        periodUs = cell.periodUs;
        awaitedUs = cell.awaitUs;
        awaitedN = cell.awaitN;
        if (!damaged) {
            cell.lastKeyUs = openUs;
            cell.awaitUs = 0;
            cell.tickTries = 0;                      // the next missing keyframe gets its own 3 tries
        }
    }
    if (!learned.isEmpty())
        qInfo().nospace() << cell.logPrefix.constData() << cell.tag.constData() << learned.constData();
    if (damaged) {
        // Not a repair. Said only while a request waits for its answer, so it stays rare.
        if (awaitedUs != 0)
            qInfo().nospace() << cell.logPrefix.constData() << cell.tag.constData() << ": a keyframe came after request #"
                              << awaitedN << " but is damaged (a packet of it was lost, or it began below"
                              << " its first slice); still waiting" << keyPeriodText(periodUs).constData();
        return;
    }
    if (awaitedUs != 0)
        qInfo().nospace() << cell.logPrefix.constData() << cell.tag.constData() << ": keyframe arrived "
                          << qMax<qint64>(0, (openUs - awaitedUs) / 1000) << " ms after request #" << awaitedN
                          << keyPeriodText(periodUs).constData();
}

// One buffer out of a video depayloader. Streaming thread. Lock-free for the usual delta
// buffer; takes the cell's lock once per keyframe. See "Following a request up".
void noteDepayBuffer(SubscribeWebrtcSrc::LossPliCell &cell, bool h264, GstBuffer *buf)
{
    if (!buf)
        return;
    if (GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT)) {
        const qint64 openUs = cell.keyOpenUs.load(std::memory_order_relaxed);
        if (openUs != 0)
            closeKeyframe(cell, openUs);             // the first delta buffer after a keyframe
        return;
    }
    // Not a delta buffer. For H.264 that is also SPS or PPS alone, which repair nothing.
    const int idr = h264 ? h264IdrStart(buf) : 1;
    if (idr < 0)
        return;                                      // no picture data
    const qint64 openUs = cell.keyOpenUs.load(std::memory_order_relaxed);
    if (openUs != 0) {
        if (idr != 1)
            return;                                  // a later slice of the open keyframe
        // A new picture at its top while one is open: the sender sent two keyframes with no
        // delta frame between them (a requested one right after a periodic one). The open one
        // is closed first, or it would swallow this one and the keyframe could not be seen.
        closeKeyframe(cell, openUs);
    }
    cell.keyHit.store(idr == 0, std::memory_order_relaxed);
    cell.keyOpenUs.store(g_get_monotonic_time(), std::memory_order_relaxed);
}

// What the src-pad probe carries: the shared cell (never `this`) and which framing to expect.
struct DepayWatch {
    LossPliCellPtr cell;
    bool h264 = false;
};
void deleteDepayWatch(gpointer p) { delete static_cast<DepayWatch *>(p); }

// Buffer probe on a video depayloader's src pad. Streaming thread. The base depayloader may
// push a buffer list instead of single buffers, so both are read. Always returns OK.
GstPadProbeReturn onDepayBuffer(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    const DepayWatch &w = *static_cast<DepayWatch *>(user);
    if (w.cell->stopped.load(std::memory_order_relaxed))
        return GST_PAD_PROBE_OK;
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
        GstBufferList *list = GST_PAD_PROBE_INFO_BUFFER_LIST(info);
        const guint count = list ? gst_buffer_list_length(list) : 0;
        for (guint i = 0; i < count; ++i)
            noteDepayBuffer(*w.cell, w.h264, gst_buffer_list_get(list, i));
    } else if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER) {
        noteDepayBuffer(*w.cell, w.h264, GST_PAD_PROBE_INFO_BUFFER(info));
    }
    return GST_PAD_PROBE_OK;
}

// The follow-up request (see "Following a request up"). Main thread, from the 2 s
// pollInboundRtp tick; touches only the cell. Pushes the same upstream GstForceKeyUnit from
// the same pad as onDepayEvent, counted in plis and logged as a "keyframe request #N" line
// like every other loss request.
void requestKeyframeIfStillNeeded(SubscribeWebrtcSrc::LossPliCell &cell)
{
    if (cell.stopped.load(std::memory_order_relaxed))
        return;
    GstPad *pad = static_cast<GstPad *>(g_weak_ref_get(&cell.depaySink));   // a strong ref, or null
    if (!pad)
        return;                                      // no video depayloader (yet, or any more)
    const qint64 nowUs = g_get_monotonic_time();
    const int floorMs = 1500 * qMax(1, s_remotePeers.load(std::memory_order_relaxed));
    quint64 n = 0, askedN = 0;
    qint64 waitedMs = 0;
    int tryNo = 0, gapMs = 0;
    bool due = false;
    qint64 periodUs = 0, heldMs = 0;                 // the learned keyframe period; how long the follow-up is held back
    bool heldNow = false;                            // this tick held it back for the first time in this loss: log it
    {
        std::lock_guard<std::mutex> lk(cell.mx);
        gapMs = qMax(cell.gapMs, floorMs);
        const qint64 gapUs = qint64(gapMs) * 1000;
        // The loss has stopped: 1 s without an event, but a whole gap once paused. A lull of
        // a second or two between the events of a continuous loss must not end the pause.
        const qint64 quietUs = cell.paused ? gapUs : kLossQuietUs;
        due = cell.lastLossUs != 0 && cell.lastLossUs > cell.lastKeyUs      // a loss no whole keyframe has repaired
              && nowUs - cell.lastLossUs >= quietUs
              && (cell.lastReqUs == 0 || nowUs - cell.lastReqUs >= gapUs)   // floor and back-off
              && cell.tickTries < kTickTries;
        periodUs = cell.periodUs;
        // A sender that sends keyframes on its own: its next one is due a period after the last
        // WHOLE one, so there is nothing to ask for until then. Counted from a whole keyframe, not
        // a damaged one: a run of damaged periodic keyframes would otherwise hold the request
        // back for good while nothing repairs the picture.
        if (due && periodUs != 0 && cell.lastKeyUs != 0) {
            const qint64 dueUs = cell.lastKeyUs + periodUs + periodUs * kKeyPeriodTolerancePct / 100;
            if (nowUs < dueUs) {
                due = false;
                heldMs = (dueUs - nowUs) / 1000;
                heldNow = cell.heldLossUs != cell.lastLossUs;   // said once per loss, the tick runs every 2 s
                cell.heldLossUs = cell.lastLossUs;
            }
        }
        if (due) {
            tryNo = ++cell.tickTries;
            askedN = cell.awaitUs != 0 ? cell.awaitN : 0;
            waitedMs = (nowUs - (cell.awaitUs != 0 ? cell.awaitUs : cell.lastLossUs)) / 1000;
            n = cell.plis.fetch_add(1, std::memory_order_relaxed) + 1;
            if (cell.lastLossUs > cell.lastReqUs) {
                // A loss since the last request sent: this one stands in for the request
                // onDepayEvent held back, so it takes the same back-off step. Otherwise loss
                // every few seconds would be served from here at the low gap for ever and
                // never reach the back-off or the pause. It is always sent, even at 8000 ms:
                // the loss has stopped, which is what the pause was waiting for.
                if (cell.lastLossPliUs != 0 && nowUs - cell.lastLossPliUs < 2 * gapUs)
                    cell.gapMs = qMin(cell.gapMs * 2, 8000);
                cell.lastLossPliUs = nowUs;
                cell.paused = false;
                gapMs = qMax(cell.gapMs, floorMs);   // for the log line
            }
            // No loss since the last request: only the keyframe is missing, and that is not
            // loss, so lastLossPliUs and gapMs stay.
            cell.lastPliUs = cell.lastReqUs = cell.awaitUs = nowUs;
            cell.awaitN = n;
        }
    }
    if (!due) {
        gst_object_unref(pad);
        if (heldNow)
            qInfo().nospace() << cell.logPrefix.constData() << cell.tag.constData()
                              << ": no whole keyframe since the last loss; not asking, the sender's own next one is due in "
                              << heldMs << " ms" << keyPeriodText(periodUs).constData();
        return;
    }
    // Outside the lock: the event runs through webrtcbin on this thread.
    const gboolean taken = gst_pad_push_event(pad, gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM,
        gst_structure_new("GstForceKeyUnit", "all-headers", G_TYPE_BOOLEAN, FALSE, nullptr)));
    gst_object_unref(pad);
    QByteArray why;
    if (askedN != 0)
        why = ": no keyframe 1 s after request #" + QByteArray::number(askedN) + " -- asking again (waited "
              + QByteArray::number(waitedMs) + " ms)";
    else                                             // the loss met a watchdog's hold-off, or the pause
        why = ": loss " + QByteArray::number(waitedMs) + " ms ago was held back and no keyframe came since";
    qInfo().nospace() << cell.logPrefix.constData() << cell.tag.constData() << why.constData()
                      << " -> keyframe request #" << n << ", try " << tryNo << " of " << kTickTries
                      << (taken ? "" : " REFUSED upstream (nothing sent)")
                      << ", next one no sooner than " << gapMs << " ms"
                      << keyPeriodText(periodUs).constData();
}

// TALQ_TEST_KEYREQ_S=<n>, a diagnosis aid (unset: nothing happens). Every n seconds the 2 s
// tick asks for a keyframe, taking turns between the two ways TalQ asks: pushed upstream from
// the depayloader's sink pad (the loss requests and their follow-up) and sent to the whole
// pipeline (ICE-connected and the watchdogs). Each request arms the "keyframe arrived" answer,
// so one test call shows whether each way reaches the sender and whether its answer is seen.
void testKeyframeRequest(SubscribeWebrtcSrc::LossPliCell &cell, GstElement *pipeline, int everyS)
{
    if (cell.stopped.load(std::memory_order_relaxed))
        return;
    const qint64 nowUs = g_get_monotonic_time();
    quint64 n = 0;
    {
        std::lock_guard<std::mutex> lk(cell.mx);
        if (cell.lastReqUs != 0 && nowUs - cell.lastReqUs < qint64(everyS) * 1000000)
            return;
        n = cell.plis.fetch_add(1, std::memory_order_relaxed) + 1;
        cell.lastPliUs = cell.lastReqUs = cell.awaitUs = nowUs;
        cell.awaitN = n;
    }
    const bool viaDepay = (n % 2) == 1;
    GstEvent *ev = gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM,
        gst_structure_new("GstForceKeyUnit", "all-headers", G_TYPE_BOOLEAN, FALSE, nullptr));
    gboolean taken = FALSE;
    if (viaDepay) {
        GstPad *pad = static_cast<GstPad *>(g_weak_ref_get(&cell.depaySink));
        if (pad) {
            taken = gst_pad_push_event(pad, ev);
            gst_object_unref(pad);
        } else {
            gst_event_unref(ev);
        }
    } else if (pipeline) {
        taken = gst_element_send_event(pipeline, ev);
    } else {
        gst_event_unref(ev);
    }
    qInfo().nospace() << cell.logPrefix.constData() << cell.tag.constData() << ": TEST keyframe request #" << n
                      << " via " << (viaDepay ? "the depayloader's sink pad" : "the pipeline")
                      << (taken ? "" : " (not taken)");
}

// "deep-element-added" on the subscriber pipeline: fires for everything webrtcsrc, webrtcbin
// and decodebin3 add underneath it, on whichever thread adds it. Only the video depayloaders
// get the probe. Matched by name prefix: rtpvp8depay (gst-plugins-good) and rtpvp8depay2
// (gst-plugins-rs, shipped) are both rank marginal, so either may be the one parsebin picks.
// Logs one line per depayloader watched, so a build where none is ever found shows up as a
// missing line instead of as silence. Not tagged [RXKEY]: that tag is kept for the requests
// themselves (one "keyframe request #N" line each, to be counted against the wire counters),
// the pause notice and the "keyframe arrived" answer.
void onDeepElementAdded(GstBin *, GstBin *, GstElement *el, gpointer user)
{
    const LossPliCellPtr &cell = *static_cast<LossPliCellPtr *>(user);
    if (!el || cell->stopped.load(std::memory_order_relaxed))
        return;
    GstElementFactory *f = gst_element_get_factory(el);
    const gchar *name = f ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)) : nullptr;
    if (!name || !(g_str_has_prefix(name, "rtph264depay") || g_str_has_prefix(name, "rtpvp8depay")))
        return;
    GstPad *sink = gst_element_get_static_pad(el, "sink");
    if (!sink) {
        qWarning().nospace() << cell->owner.constData() << "[" << cell->tag.constData() << "]: " << name
                             << " has no sink pad; no keyframe requests on loss for this stream";
        return;
    }
    gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, onDepayEvent,
                      new LossPliCellPtr(cell), deleteLossPliCell);
    g_weak_ref_set(&cell->depaySink, sink);          // where the tick's follow-up request starts
    gst_object_unref(sink);
    // The keyframes that come out whole (onDepayBuffer). Without a src pad no keyframe is ever
    // noted, and the follow-up stops after its 3 tries.
    GstPad *src = gst_element_get_static_pad(el, "src");
    if (src) {
        gst_pad_add_probe(src, GstPadProbeType(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST),
                          onDepayBuffer, new DepayWatch{cell, bool(g_str_has_prefix(name, "rtph264depay"))},
                          deleteDepayWatch);
        gst_object_unref(src);
    }
    qInfo().nospace() << cell->owner.constData() << "[" << cell->tag.constData() << "]: watching " << name
                      << " for lost packets (keyframe request on loss: 1.5-8 s apart, at least 1.5 s"
                      << " per remote peer, paused while the loss is continuous; asked again up to "
                      << kTickTries << " times while no whole keyframe follows"
                      << (src ? ")" : "; NO src pad, so keyframes are not seen)");
}

// ── Retransmission requests only where the sender can answer (#172) ──────
// rtpbin "new-jitterbuffer", on the streaming thread that saw the stream's first packet.
// webrtcbin's own handler for it (jitter_buffer_set_retransmission, connected when webrtcbin
// made its rtpbin, so it runs before this one) has just copied the transceiver's do-nack into
// do-retransmission, and webrtcsrc sets do-nack on every transceiver, audio included. A stream
// whose m-section offered no NACK is switched off here (SubscriberNackPolicy.h says why: Janus
// answers no audio NACK, and by its source an audio NACK first in an RTCP compound would make
// it skip the video NACK beside it). The value is read back and one line per stream is logged.
using NackCellPtr = std::shared_ptr<SubscribeWebrtcSrc::NackCell>;
void deleteNackCellClosure(gpointer p, GClosure *) { delete static_cast<NackCellPtr *>(p); }

// TEST ONLY (#217): TALQ_TEST_RX_DROP_PCT=N drops about N % of the first-time video packets
// at the jitterbuffer's input, after the media server has sent them. The server still holds
// them, so it can answer the NACKs this causes; packets it resends (flagged retransmission)
// pass. Unset in the app.
GstPadProbeReturn testRxDropProbe(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    auto *counter = static_cast<std::atomic<guint> *>(user);
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf || GST_BUFFER_FLAG_IS_SET(buf, GST_RTP_BUFFER_FLAG_RETRANSMISSION))
        return GST_PAD_PROBE_OK;
    static const int pct = qBound(0, qEnvironmentVariableIntValue("TALQ_TEST_RX_DROP_PCT"), 50);
    if (pct <= 0) return GST_PAD_PROBE_OK;
    const guint n = counter->fetch_add(1, std::memory_order_relaxed);
    return (n % guint(100 / pct)) == 0 ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
}

// #217: put the video stream's report block first in every RTCP report we send.
// Janus (ice.c, 1.4.1) files a whole RTCP compound packet under ONE of our media, chosen by
// the SSRC of the first report block when the packet's sender is not one of its known SSRCs,
// which is always the case for a receive-only subscriber. GStreamer's rtpsession writes one
// report block per stream into a single packet, in hash-table order, and on our subscribers
// the audio block came first. Janus then (1) never computed the video round trip, so it kept
// no video packets for resending (its NACK queue is sized from that RTT and starts at 0 ms),
// and (2) treated the video NACKs in that packet as audio ones and ignored them. Result:
// thousands of NACKs, zero retransmissions, and every lost video packet stayed lost until the
// next keyframe. Browsers send one compound per stream, so Janus never sees this from them.
// Swapping the blocks changes no content; only the audio receive stats Janus keeps lose this
// report (audio has no retransmission). TALQ_RTCP_VIDEO_FIRST=0 turns it off.
struct VideoFirstCell {
    std::atomic<guint32> videoSsrc{0};
    std::atomic<guint>   seen{0};
    std::mutex           srMx;            // guards the pair below (written on receive, read on send)
    guint32              lsr = 0;         // middle 32 bits of the NTP time in the video sender's last SR
    gint64               srArrivalUs = 0; // when that SR arrived (g_get_monotonic_time)
};

// The media server's Sender Reports, for the report block below: remember the last one for
// the video stream (its NTP middle 32 bits and when it arrived), as RFC 3550 LSR/DLSR need.
void onReceivingRtcp(GObject *, GstBuffer *buffer, gpointer user)
{
    auto *cell = static_cast<VideoFirstCell *>(user);
    const guint32 video = cell->videoSsrc.load(std::memory_order_relaxed);
    if (!buffer || !video) return;
    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) return;
    const guint8 *d = map.data;
    gsize off = 0;
    while (off + 8 <= map.size && (d[off] >> 6) == 2) {
        const gsize plen = (gsize(GST_READ_UINT16_BE(d + off + 2)) + 1) * 4;
        if (off + plen > map.size) break;
        if (d[off + 1] == 200 && plen >= 28 && GST_READ_UINT32_BE(d + off + 4) == video) {
            const guint32 ntpHi = GST_READ_UINT32_BE(d + off + 8);
            const guint32 ntpLo = GST_READ_UINT32_BE(d + off + 12);
            std::lock_guard<std::mutex> lk(cell->srMx);
            cell->lsr = (ntpHi << 16) | (ntpLo >> 16);
            cell->srArrivalUs = g_get_monotonic_time();
        }
        off += plen;
    }
    gst_buffer_unmap(buffer, &map);
}

// GStreamer's rtpsession sends a packet without report blocks whenever an early (NACK) packet
// is pending, even at the regular report time (rtpsession.c, rtp_session_next_timeout path:
// is_early stays set). On a lossy video stream NACKs are almost always pending, so in a 50 s
// test call only 2-3 reports carried blocks, and Janus, which sizes its resend buffer from
// the round trip it measures in those blocks, kept nothing to resend. So a report-less RR
// gets one block for the video stream: LSR/DLSR from the last SR (above), loss and sequence
// fields left 0 (Janus only uses them for its statistics). Returns true when it added one.
bool addVideoReportBlock(GstBuffer *buffer, VideoFirstCell *cell)
{
    const guint32 video = cell->videoSsrc.load(std::memory_order_relaxed);
    guint32 lsr = 0;
    gint64 arrived = 0;
    {
        std::lock_guard<std::mutex> lk(cell->srMx);
        lsr = cell->lsr;
        arrived = cell->srArrivalUs;
    }
    if (!video || !lsr || !arrived || !gst_buffer_is_writable(buffer)) return false;
    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) return false;
    const bool emptyRr = map.size >= 8 && (map.data[0] >> 6) == 2 && map.data[1] == 201
                      && (map.data[0] & 0x1f) == 0 && GST_READ_UINT16_BE(map.data + 2) == 1;
    if (!emptyRr) { gst_buffer_unmap(buffer, &map); return false; }
    const gsize oldSize = map.size;
    guint8 *out = static_cast<guint8 *>(g_malloc(oldSize + 24));
    memcpy(out, map.data, 8);                                   // RR header + our SSRC
    memcpy(out + 32, map.data + 8, oldSize - 8);                // the rest of the compound
    gst_buffer_unmap(buffer, &map);
    out[0] = (out[0] & 0xe0) | 1;                               // RC = 1
    GST_WRITE_UINT16_BE(out + 2, 7);                            // (8 + 24) / 4 - 1
    guint8 *rb = out + 8;
    memset(rb, 0, 24);
    GST_WRITE_UINT32_BE(rb, video);
    const gint64 dlsrUs = qMax<gint64>(0, g_get_monotonic_time() - arrived);
    GST_WRITE_UINT32_BE(rb + 16, lsr);
    GST_WRITE_UINT32_BE(rb + 20, guint32((dlsrUs * 65536) / 1000000));
    gst_buffer_replace_all_memory(buffer, gst_memory_new_wrapped(GstMemoryFlags(0), out,
                                                                 oldSize + 24, 0, oldSize + 24,
                                                                 out, g_free));
    return true;
}

// Returns a short note on what it found, for the diagnostic log.
const char *swapVideoReportFirst(GstBuffer *buffer, guint32 videoSsrc, guint *rcOut, guint32 *firstSsrc)
{
    if (!buffer || !videoSsrc) return "no-video-ssrc";
    if (!gst_buffer_is_writable(buffer)) return "not-writable";
    const char *note = "not-rr";
    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_READWRITE)) return "map-failed";
    guint8 *d = map.data;
    const gsize n = map.size;
    // The first packet of a compound is an SR (200) or RR (201).
    if (n >= 8 && (d[0] >> 6) == 2 && (d[1] == 200 || d[1] == 201)) {
        const guint rc = d[0] & 0x1f;
        const gsize first = (d[1] == 200) ? 28 : 8;              // SR carries 20 bytes of sender info
        const gsize plen = (gsize(GST_READ_UINT16_BE(d + 2)) + 1) * 4;
        *rcOut = rc;
        if (rc >= 1 && first + 24 <= n) *firstSsrc = GST_READ_UINT32_BE(d + first);
        note = rc >= 2 ? "already-first" : "one-or-no-block";
        if (rc >= 2 && plen <= n && first + rc * 24 <= plen) {
            for (guint i = 1; i < rc; ++i) {
                guint8 *blk = d + first + i * 24;
                if (GST_READ_UINT32_BE(blk) != videoSsrc) continue;
                guint8 tmp[24];
                memcpy(tmp, d + first, 24);
                memcpy(d + first, blk, 24);
                memcpy(blk, tmp, 24);
                note = "swapped";
                break;
            }
        }
    }
    gst_buffer_unmap(buffer, &map);
    return note;
}

gboolean onSendingRtcp(GObject *, GstBuffer *buffer, gboolean early, gpointer user)
{
    auto *cell = static_cast<VideoFirstCell *>(user);
    guint rc = 0; guint32 firstSsrc = 0;
    const char *note = swapVideoReportFirst(buffer, cell->videoSsrc.load(std::memory_order_relaxed),
                                            &rc, &firstSsrc);
    if (rc == 0 && addVideoReportBlock(buffer, cell))
        note = "video-block-added";
    const guint n = cell->seen.fetch_add(1, std::memory_order_relaxed);
    if (qEnvironmentVariableIsSet("TALQ_RTCP_TRACE") || n < 6)
        qInfo().nospace() << "[RTCPTX] #" << n << " early=" << (early ? 1 : 0) << " size="
                          << (buffer ? gst_buffer_get_size(buffer) : 0) << " rc=" << rc
                          << " firstBlock=" << firstSsrc << " -> " << note;
    return FALSE;
}

void installVideoFirstRtcpNow(GstObject *rtpbin, guint session, guint videoSsrc, const QByteArray &who)
{
    GObject *rtpSession = nullptr;
    g_signal_emit_by_name(rtpbin, "get-internal-session", session, &rtpSession);
    if (!rtpSession) return;
    auto *cell = static_cast<VideoFirstCell *>(g_object_get_data(rtpSession, "talq-video-first"));
    const bool fresh = !cell;
    if (fresh) {
        cell = new VideoFirstCell;
        g_object_set_data_full(rtpSession, "talq-video-first", cell,
                               [](gpointer p) { delete static_cast<VideoFirstCell *>(p); });
        g_signal_connect(rtpSession, "on-sending-rtcp", G_CALLBACK(onSendingRtcp), cell);
        g_signal_connect(rtpSession, "on-receiving-rtcp", G_CALLBACK(onReceivingRtcp), cell);
    }
    cell->videoSsrc.store(videoSsrc, std::memory_order_relaxed);
    qInfo().nospace() << who.constData() << ": RTCP reports put video ssrc "
                      << videoSsrc << " first, so the media server files them (and our NACKs) under"
                         " video (#217)" << (fresh ? "" : " [updated]");
    g_object_unref(rtpSession);
}

// Called from rtpbin's new-jitterbuffer signal, which rtpbin emits holding its session lock.
// "get-internal-session" takes rtpbin's own lock, and rtpbin elsewhere takes those two in the
// other order (SSRC removal, pt-map clear), so asking for the session here could deadlock.
// Hand it to the main thread instead, as logReceiveStats already does.
void installVideoFirstRtcp(GstElement *jb, guint session, guint videoSsrc, const QByteArray &who)
{
    if (qEnvironmentVariable("TALQ_RTCP_VIDEO_FIRST") == QLatin1String("0")) return;
    GstObject *rtpbin = gst_element_get_parent(jb);              // the rtpbin inside webrtcbin; ref held
    if (!rtpbin) return;
    if (!QCoreApplication::instance()) { gst_object_unref(rtpbin); return; }
    QMetaObject::invokeMethod(QCoreApplication::instance(), [rtpbin, session, videoSsrc, who]() {
        installVideoFirstRtcpNow(rtpbin, session, videoSsrc, who);
        gst_object_unref(rtpbin);
    }, Qt::QueuedConnection);
}

void onNewJitterbuffer(GstElement *, GstElement *jb, guint session, guint ssrc, gpointer user)
{
    const NackCellPtr &cell = *static_cast<NackCellPtr *>(user);
    if (!jb || cell->stopped.load(std::memory_order_relaxed))
        return;
    if (!g_object_class_find_property(G_OBJECT_GET_CLASS(jb), "do-retransmission"))
        return;
    std::string kind;
    talq::NackVerdict verdict;
    {
        std::lock_guard<std::mutex> lk(cell->mx);
        verdict = talq::nackVerdictFor(cell->offer, ssrc, &kind);
    }
    gboolean before = FALSE;
    g_object_get(jb, "do-retransmission", &before, nullptr);
    const char *what = "not in the offer, left as webrtcbin set it";
    if (verdict == talq::NackVerdict::Keep) {
        what = "NACK offered, left as webrtcbin set it";
    } else if (verdict == talq::NackVerdict::Off && cell->keepAll) {
        what = "no NACK offered, but TALQ_NACK_ALL is set: left as webrtcbin set it";
    } else if (verdict == talq::NackVerdict::Off) {
        if (before)
            g_object_set(jb, "do-retransmission", FALSE, nullptr);
        what = "no NACK offered, the sender cannot resend: retransmission requests off";
    }
    gboolean after = FALSE;
    g_object_get(jb, "do-retransmission", &after, nullptr);
    if (kind == "video")
        installVideoFirstRtcp(jb, session, ssrc, "SubscribeWebrtcSrc[" + cell->tag + "]");
    if (kind == "video" && qEnvironmentVariableIsSet("TALQ_TEST_RX_DROP_PCT")) {
        if (GstPad *sink = gst_element_get_static_pad(jb, "sink")) {
            gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER, testRxDropProbe,
                              new std::atomic<guint>(0),
                              [](gpointer d) { delete static_cast<std::atomic<guint> *>(d); });
            gst_object_unref(sink);
            qInfo() << "SubscribeWebrtcSrc: TEST dropping" << qgetenv("TALQ_TEST_RX_DROP_PCT")
                    << "% of video packets at the jitterbuffer input (TALQ_TEST_RX_DROP_PCT)";
        }
    }
    qInfo().nospace() << "SubscribeWebrtcSrc[" << cell->tag.constData() << "]: jitterbuffer for ssrc "
                      << ssrc << " (" << (kind.empty() ? "?" : kind.c_str()) << ", session " << session
                      << "): " << what << "; do-retransmission " << (before ? 1 : 0) << " -> "
                      << (after ? 1 : 0);
}

// A guint property, read only when the element has it with that type: g_object_get into a
// variable of another size writes past it. False when it is missing or of another type.
bool readUintProp(GstElement *el, const char *prop, guint &out)
{
    GParamSpec *ps = g_object_class_find_property(G_OBJECT_GET_CLASS(el), prop);
    if (!ps || G_PARAM_SPEC_VALUE_TYPE(ps) != G_TYPE_UINT)
        return false;
    g_object_get(el, prop, &out, nullptr);
    return true;
}
} // namespace

// RtcpVideoFirst.h, for the screen-share receiver. Outside the anonymous namespace, like the next one.
void talq::rtcpvideo::install(GstElement *jitterbuffer, guint session, guint videoSsrc, const QByteArray &who)
{
    installVideoFirstRtcp(jitterbuffer, session, videoSsrc, who);
}

// The entry points LossKeyframeRequest.h declares, so the screen-share receiver
// (SubscribePipeline) runs this same loss code. Outside the anonymous namespace above, or they
// would not link from another file.
namespace talq::losspli {

gulong watchVideoDepayloaders(GstElement *pipeline, const std::shared_ptr<LossPliCell> &cell)
{
    if (!pipeline || !cell)
        return 0;
    return g_signal_connect_data(pipeline, "deep-element-added", G_CALLBACK(onDeepElementAdded),
                                 new LossPliCellPtr(cell), deleteLossPliCellClosure, GConnectFlags(0));
}

void followUpLoss(LossPliCell &cell)
{
    requestKeyframeIfStillNeeded(cell);
}

void noteKeyframeRequested(LossPliCell &cell, qint64 atUs, bool holdLossRequests)
{
    std::lock_guard<std::mutex> lk(cell.mx);
    // qMax: a stamp can arrive queued, after a loss request made since.
    if (holdLossRequests)
        cell.lastPliUs = qMax(cell.lastPliUs, atUs);
    cell.lastReqUs = qMax(cell.lastReqUs, atUs);   // the tick's follow-up keeps its distance too
}

} // namespace talq::losspli

void SubscribeWebrtcSrc::setRemotePeerCount(int remotePeers)
{
    const int n = qMax(1, remotePeers);
    // Logged only on a change: CallManager calls this on every participant update.
    if (s_remotePeers.exchange(n, std::memory_order_relaxed) != n)
        qInfo().nospace() << "SubscribeWebrtcSrc: " << n << " remote peer(s); keyframe requests on"
                          << " loss at least " << 1500 * n << " ms apart per stream";
}

void SubscribeWebrtcSrc::noteKeyframeRequested(qint64 atUs)
{
    // The ICE-connected stamp arrives queued, possibly after a loss request made since: the
    // shared function keeps the later time.
    talq::losspli::noteKeyframeRequested(*m_lossPli, atUs);
}

SubscribeWebrtcSrc::SubscribeWebrtcSrc(const QString &remoteSessionId, QObject *parent)
    : QObject(parent), m_remoteSessionId(remoteSessionId)
{
    m_videoProvider = new VideoFrameProvider(this);
    m_sessionId = remoteSessionId.isEmpty() ? QStringLiteral("talq") : remoteSessionId;
}

SubscribeWebrtcSrc::~SubscribeWebrtcSrc() { stop(); }

GObject *SubscribeWebrtcSrc::makeSignaller()
{
    auto *s = (TalqSig*)g_object_new(talq_signaller_get_type(), nullptr);
    return s ? G_OBJECT(s) : nullptr;
}

bool SubscribeWebrtcSrc::start(const QString &stunServer,
                               const QList<TurnServer> &turnServers,
                               const QString &audioOutputDeviceId)
{
    m_netq = std::make_shared<talq::webrtcStats::Shared>();
    m_netqPrevious = {};
    m_netqElapsed.invalidate();
    {
        std::lock_guard<std::mutex> lk(m_audioOutput->wantedMx);
        m_audioOutput->wanted = audioOutputDeviceId.toUtf8();
        m_audioOutput->tag = m_remoteSessionId.left(8).toUtf8();
    }

    // Load the plugin (NOT instantiate) so the interface GType exists
    // before we build our signaller — webrtcsrc's `signaller` is
    // construct-only and must be passed at element construction.
    GstElementFactory *f = gst_element_factory_find("webrtcsrc");
    if (!f || !gst_plugin_feature_load(GST_PLUGIN_FEATURE(f))) {
        if (f) gst_object_unref(f);
        emit error("webrtcsrc unavailable — is libgstrswebrtc deployed?");
        return false;
    }
    qDebug() << "SubscribeWebrtcSrc[ck1]: webrtcsrc plugin loaded";
    m_signaller = makeSignaller();
    if (!m_signaller) {
        gst_object_unref(f);
        emit error("Failed to create WebRTC signaller");
        return false;
    }
    qDebug() << "SubscribeWebrtcSrc[ck2]: signaller created type"
             << g_type_name(G_TYPE_FROM_INSTANCE(m_signaller));

    m_pipeline = gst_pipeline_new(nullptr);
    {
        const char *names[1] = { "signaller" };
        GValue v = G_VALUE_INIT;
        // Concrete type, NOT G_TYPE_OBJECT: g_object_set_property validates
        // g_type_is_a(value_type, pspec->value_type) and the `signaller`
        // pspec's type is the Signallable interface. TalqWebrtcSignaller
        // is_a that interface; bare G_TYPE_OBJECT is not → silently dropped.
        g_value_init(&v, talq_signaller_get_type());
        g_value_set_object(&v, m_signaller);
        m_webrtcsrc = gst_element_factory_make_with_properties("webrtcsrc", 1, names, &v);
        g_value_unset(&v);
    }
    gst_object_unref(f);
    if (!m_pipeline || !m_webrtcsrc) {
        emit error("Failed to create webrtcsrc element");
        cleanup();
        return false;
    }
    qDebug() << "SubscribeWebrtcSrc[ck3]: webrtcsrc element constructed";

    if (!stunServer.isEmpty()) {
        QString gstStun = stunServer;
        if (gstStun.startsWith("stun:") && !gstStun.startsWith("stun://"))
            gstStun = "stun://" + gstStun.mid(5);
        g_object_set(m_webrtcsrc, "stun-server", gstStun.toUtf8().constData(), nullptr);
    }
    // TURN relays: the shared budgeted plan (TurnListPolicy.h). webrtcsrc
    // forwards each entry to its webrtcbin's add-turn-server (gst-plugins-rs
    // webrtcsrc/imp.rs start_session), so the same 8-relay budget applies. This
    // site used to pass every URL uncapped: 9 relays for the 3-POP list, and a
    // libnice g_warning from every camera subscriber at once on 2026-09-16.
    {
        const talq::GstTurnList turnList = talq::gstTurnList(turnServers);
        if (!turnList.uris.isEmpty()) {
            qDebug() << "SubscribeWebrtcSrc: TURN relays" << turnList.logUris;
            setStringArrayProp(m_webrtcsrc, "turn-servers", turnList.uris);
        }
    }
    setStringArrayProp(m_webrtcsrc, "video-codecs",
                       { QByteArrayLiteral("H264"), QByteArrayLiteral("VP8") });

    // D5 — raise the receive jitterbuffer latency (default ~200 ms) so a choppy /
    // jittery uplink (bursty loss, big inter-packet gaps — a tester's link) is RIDDEN
    // OUT by buffering instead of dropping late packets and freezing the decoder.
    // 400 ms balances more cushion against conversational lag.
    //
    // WARNING: this used to be `if (webrtcsrc has a "latency" property) set it`, and
    // the gst-plugins-rs webrtcsrc this app ships (0.15, GStreamer 1.28) has NO such
    // property -- so the set NEVER HAPPENED and every call ran at webrtcbin's
    // default 200 ms (found 2026-10-21 from a call whose audio skipped ~0.2 s about
    // 5 times a minute while the receive path was losing packets). The property
    // lives on the webrtcbin inside webrtcsrc, which only exists once the signaller
    // says "webrtcbin-ready": it is applied there (onWebrtcbinReady).

    g_signal_connect(m_webrtcsrc, "pad-added",
                     G_CALLBACK(&SubscribeWebrtcSrc::onPadAdded), this);

    // Loss-driven keyframe requests (onDepayEvent): watch for the video depayloader that
    // decodebin3 plugs inside webrtcsrc later. Hooked BEFORE PLAYING so its addition is seen.
    // A fresh cell per pipeline: cleanup() stopped the previous one for good. The handler
    // holds its own shared_ptr (freed when it is disconnected), never `this`.
    m_lossPli = std::make_shared<LossPliCell>();
    m_lossPli->tag = m_remoteSessionId.left(8).toUtf8();
    m_lossPliLogged = 0;
    // Retransmission requests (#172, onNewJitterbuffer): a fresh cell per pipeline too. A
    // number, like TALQ_NO_LOSS_PLI: TALQ_NACK_ALL=1 switches no stream off (the old behaviour).
    m_nack = std::make_shared<NackCell>();
    m_nack->tag = m_lossPli->tag;
    m_nack->keepAll = qEnvironmentVariableIntValue("TALQ_NACK_ALL") != 0;
    m_rtxRecvReq = m_rtxRecvPkts = m_rtxRecvAssoc = 0;
    m_rtxRecvMissingLogged = false;
    m_rtxMapLogged = false;
    // A number, like TALQ_RX_STATS_MS: only a non-zero value switches it off, so a tester who
    // writes TALQ_NO_LOSS_PLI=0 to mean "leave it on" gets that.
    m_lossPliOn = qEnvironmentVariableIntValue("TALQ_NO_LOSS_PLI") == 0;
    if (m_lossPliOn) {
        m_deepAddedId = g_signal_connect_data(m_pipeline, "deep-element-added",
                                              G_CALLBACK(onDeepElementAdded),
                                              new std::shared_ptr<LossPliCell>(m_lossPli),
                                              deleteLossPliCellClosure, GConnectFlags(0));
    } else {
        qInfo() << "SubscribeWebrtcSrc: TALQ_NO_LOSS_PLI is non-zero; no keyframe requests on packet loss";
    }

    // Wire the signaller signals BEFORE the pipeline reaches PLAYING —
    // webrtcsrc emits "start" on the signaller during its own state
    // change. These connected handlers run before the Rust no-op default
    // class closure (RUN_LAST), so we get every payload.
    //   webrtcsrc → us:  start / stop / send-session-description (our
    //   answer) / send-ice (our local ICE) / end-session.
    g_signal_connect(m_signaller, "start",
                     G_CALLBACK(&SubscribeWebrtcSrc::sigStart), this);
    g_signal_connect(m_signaller, "stop",
                     G_CALLBACK(&SubscribeWebrtcSrc::sigStop), this);
    g_signal_connect(m_signaller, "send-session-description",
                     G_CALLBACK(&SubscribeWebrtcSrc::sigSendSdp), this);
    g_signal_connect(m_signaller, "send-ice",
                     G_CALLBACK(&SubscribeWebrtcSrc::sigSendIce), this);
    g_signal_connect(m_signaller, "end-session",
                     G_CALLBACK(&SubscribeWebrtcSrc::sigEndSession), this);
    g_signal_connect(m_signaller, "webrtcbin-ready",
                     G_CALLBACK(&SubscribeWebrtcSrc::onWebrtcbinReady), this);

    qDebug() << "SubscribeWebrtcSrc[ck4]: signaller signals connected";
    gst_bin_add(GST_BIN(m_pipeline), m_webrtcsrc);

    GstBus *bus = gst_element_get_bus(m_pipeline);
    m_busWatchId = gst_bus_add_watch(bus, [](GstBus *, GstMessage *msg, gpointer ud) -> gboolean {
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
            GError *e = nullptr; gchar *d = nullptr;
            gst_message_parse_error(msg, &e, &d);
            const gchar *sn = GST_MESSAGE_SRC(msg) ? GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)) : "?";
            qWarning().nospace() << "SubscribeWebrtcSrc ERROR from " << sn << ": "
                                 << (e ? e->message : "?") << " | " << (d ? d : "");
            auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
            QPointer<SubscribeWebrtcSrc> g(self);
            // B2 — prefix the SOURCE element name (e.g. "d3d11h264dec0") so the
            // CallManager handler can classify a decoder-domain fault and fall
            // back to software decode. The GError message alone often omits it.
            QString m = QStringLiteral("[%1] %2")
                            .arg(QString::fromUtf8(sn),
                                 e ? QString::fromUtf8(e->message)
                                   : QStringLiteral("pipeline error"));
            // The playback sink failing after a live device switch (the new endpoint would
            // not open, say) gets its own signal, once per switch: error()'s handler ignores anything
            // that is not a decoder fault, which would leave this peer silent. Only after a
            // switch, so a subscriber rebuilt onto an endpoint that is simply gone cannot
            // turn this into a loop. autoaudiosink posts from a child, hence the ancestor test.
            bool outputFailed = false;
            if (self->m_audioSwitched.load() && !self->m_audioFailureReported.load()) {
                GstObject *from = GST_MESSAGE_SRC(msg);
                std::lock_guard<std::mutex> lk(self->m_videoSinkMutex);
                for (GstElement *s : self->m_audioSinks) {
                    if (from && (from == GST_OBJECT(s) || gst_object_has_as_ancestor(from, GST_OBJECT(s)))) {
                        outputFailed = true;
                        break;
                    }
                }
            }
            if (outputFailed) {
                self->m_audioFailureReported.store(true);
                QMetaObject::invokeMethod(self, [g, m]() { if (g) emit g->audioOutputFailed(m); },
                                          Qt::QueuedConnection);
            } else {
                QMetaObject::invokeMethod(self, [g, m]() { if (g) emit g->error(m); },
                                          Qt::QueuedConnection);
            }
            g_clear_error(&e); g_free(d);
        } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ELEMENT) {
            // `level` element on the playback chain posts the decoded remote
            // audio peak here → forward as a 0..1 level so this peer's VU meter
            // moves. Same dB→level mapping + perceptual curve the publisher uses
            // for the self meter (PublishPipeline::pollBus), so both read alike.
            const GstStructure *ls = gst_message_get_structure(msg);
            if (ls && g_strcmp0(gst_structure_get_name(ls), "level") == 0) {
                GValueArray *arr = nullptr;
                gst_structure_get(ls, "peak", G_TYPE_VALUE_ARRAY, &arr, nullptr);
                if (arr && arr->n_values > 0) {
                    gdouble db = g_value_get_double(arr->values);
                    double lvl = qBound(0.0, (db + 100.0) / 100.0, 1.0);
                    lvl = lvl * lvl;   // perceptual curve (match self meter)
                    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
                    QPointer<SubscribeWebrtcSrc> g(self);
                    QMetaObject::invokeMethod(self, [g, lvl]() {
                        if (g) emit g->audioLevelUpdated(lvl);
                    }, Qt::QueuedConnection);

                    // RX audio diagnostics — one line per ~5 s window carrying the
                    // PEAK dB actually played out for this peer and how many level
                    // messages backed it. Peak pinned at the floor while messages
                    // keep arriving ⇒ the stream is live but SILENT (a sender-side
                    // capture problem, NOT loss); no line at all ⇒ no remote audio
                    // reached us. The receive path had an fps probe for video but
                    // nothing equivalent for audio, so "I couldn't hear them" was
                    // undiagnosable from a log. 5 s (not the video probe's 1 s)
                    // keeps the always-on log lean.
                    const qint64 aNowUs = (qint64)g_get_monotonic_time();
                    if (self->m_rxAudWinStartUs == 0) self->m_rxAudWinStartUs = aNowUs;
                    ++self->m_rxAudMsgs;
                    if (db > self->m_rxAudPeakDb) self->m_rxAudPeakDb = db;
                    const qint64 aElapsedUs = aNowUs - self->m_rxAudWinStartUs;
                    if (aElapsedUs >= 5000000) {
                        qInfo().nospace()
                            << "SubscribeWebrtcSrc[" << self->m_remoteSessionId.left(8)
                            << "]: RX audio peak "
                            << (qRound(self->m_rxAudPeakDb * 10.0) / 10.0) << " dB"
                            << (self->m_rxAudPeakDb <= -60.0
                                    ? " (SILENT — stream live, no sound)" : "")
                            << ", " << self->m_rxAudMsgs << " level msgs / "
                            << (aElapsedUs / 1000) << " ms";
                        self->m_rxAudWinStartUs = aNowUs;
                        self->m_rxAudMsgs       = 0;
                        self->m_rxAudPeakDb     = -120.0;
                        self->reportPlaybackDiscont();   // [AUDSINK]: on this 5 s cadence
                    }
                }
                if (arr) g_value_array_free(arr);
            }
        }
        return TRUE;
    }, this);
    gst_object_unref(bus);

    qDebug() << "SubscribeWebrtcSrc[ck5]: setting pipeline PLAYING";
    if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        emit error("Failed to start webrtcsrc pipeline");
        cleanup();
        return false;
    }
    m_running = true;
    qDebug() << "SubscribeWebrtcSrc: started for" << m_remoteSessionId.left(20);
    // If the Janus offer already arrived, this no-ops until webrtcsrc
    // emits "start" (sigStart re-drives it); otherwise it fires now.
    feedOfferToSignaller();
    return true;
}

void SubscribeWebrtcSrc::stop()
{
    if (!m_running && !m_pipeline) return;
    cleanup();
    m_running = false;
    qInfo() << "SubscribeWebrtcSrc: stopped";
}

bool SubscribeWebrtcSrc::setAudioOutputDevice(const QString &deviceId)
{
    {
        std::lock_guard<std::mutex> lk(m_audioOutput->wantedMx);
        m_audioOutput->wanted = deviceId.toUtf8();
    }
    // Snapshot the live sinks under the lock onPadAdded publishes them under. A pad that
    // attaches after the snapshot applies the cell itself once it has published its sink,
    // so it reads the id stored above either way.
    std::vector<GstElement *> sinks;
    {
        std::lock_guard<std::mutex> lk(m_videoSinkMutex);
        for (GstElement *s : m_audioSinks)
            sinks.push_back(static_cast<GstElement *>(gst_object_ref(s)));
    }
    bool moved = false;
    for (GstElement *s : sinks) {
        if (isWasapi2Sink(s)) {
            m_audioSwitched.store(true);
            // Each switch may report its own failure: a second failed pick later in the
            // call must not fall through to error(), which would leave this peer silent.
            // Only a new switch re-arms it, so a failing endpoint cannot loop.
            m_audioFailureReported.store(false);
            // Off the Qt thread: the set waits for wasapi2's I/O thread. The task gets its
            // own ref on the sink (gst_element_call_async) and on the cell, never `this`.
            gst_element_call_async(s,
                [](GstElement *el, gpointer user) {
                    applyAudioOutput(**static_cast<std::shared_ptr<AudioOutputCell> *>(user), el);
                },
                new std::shared_ptr<AudioOutputCell>(m_audioOutput),
                [](gpointer user) { delete static_cast<std::shared_ptr<AudioOutputCell> *>(user); });
            moved = true;
        } else {
            qWarning() << "SubscribeWebrtcSrc: audio sink" << GST_OBJECT_NAME(s)
                       << "cannot change device while playing; it stays on its current output";
        }
        gst_object_unref(s);
    }
    qInfo().nospace() << "SubscribeWebrtcSrc[" << m_remoteSessionId.left(8) << "]: audio output -> "
                      << (deviceId.isEmpty() ? QStringLiteral("<default>") : deviceId)
                      << (moved ? " (moving the live sink)"
                                : sinks.empty() ? " (no audio yet; the next audio pad opens it)" : "");
    return moved;
}

void SubscribeWebrtcSrc::setPlaybackMuted(bool muted)
{
    // Written under the lock onPadAdded reads it under, and the live volumes snapshotted in the
    // same hold: a pad attached before is in the snapshot, one attached after reads the new value.
    std::vector<GstElement *> vols;
    {
        std::lock_guard<std::mutex> lk(m_videoSinkMutex);
        if (m_playbackMuted == muted) return;   // CallManager re-applies every stats tick
        m_playbackMuted = muted;
        for (GstElement *v : m_audioVolumes)
            vols.push_back(static_cast<GstElement *>(gst_object_ref(v)));
    }
    // `mute` may be set while PLAYING, from any thread. It only zeroes this peer's samples; its
    // sink keeps running on silence, so nothing renegotiates or reopens.
    const bool live = !vols.empty();
    for (GstElement *v : vols) {
        g_object_set(v, "mute", muted ? TRUE : FALSE, nullptr);
        gst_object_unref(v);
    }
    qInfo().nospace() << "SubscribeWebrtcSrc[" << m_remoteSessionId.left(8) << "]: playback "
                      << (muted ? "muted" : "unmuted")
                      << (live ? "" : " (no audio yet; the next audio pad starts that way)");
}

void SubscribeWebrtcSrc::setFarEndAppsrc(GstElement *appsrc)
{
    // Qt thread (before start(), and again on a publisher REBUILD to re-point at
    // the new mixer). REF the appsrc so our streaming-thread pushes stay valid
    // across a publisher-teardown race; atomically swap and unref the previous
    // one. The final ref is dropped in cleanup() after this pipeline's NULL.
    GstElement *fresh = appsrc ? GST_ELEMENT(gst_object_ref(appsrc)) : nullptr;
    GstElement *prev;
    {
        std::lock_guard<std::mutex> lk(m_farAppsrcMutex);
        prev = m_farAppsrcExt;
        m_farAppsrcExt = fresh;
    }
    // Unref the old OUTSIDE the lock. A concurrent onAecPlayoutSample either
    // grabbed its own ref under the lock before this swap (so `prev` stays alive
    // through its push) or runs after and reads `fresh`.
    if (prev) gst_object_unref(prev);
}

GstFlowReturn SubscribeWebrtcSrc::onAecPlayoutSample(GstAppSink *sink, gpointer ud)
{
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;
    // Take a ref on the current appsrc UNDER the lock, so a concurrent
    // setFarEndAppsrc/cleanup swap-then-unref (rebuild re-point) can't free it
    // while we push. Push OUTSIDE the lock (push_sample can block on a full
    // queue; we must not hold the lock across it). push_sample doesn't take
    // ownership of the sample — we unref it.
    GstElement *appsrc = nullptr;
    {
        std::lock_guard<std::mutex> lk(self->m_farAppsrcMutex);
        appsrc = self->m_farAppsrcExt;
        if (appsrc) gst_object_ref(appsrc);
    }
    if (appsrc) {
        gst_app_src_push_sample(GST_APP_SRC(appsrc), sample);
        gst_object_unref(appsrc);
    }
    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

namespace {
// Heap context for the subscriber get-stats promise: ONLY a copy of the
// shared-ptr inbound-stats cell — no `self` pointer. The async reply
// callback writes the cell and never touches SubscribeWebrtcSrc, so a late
// reply that races this subscriber's teardown/rebuild is harmless (the cell
// outlives the object). Freed by the promise's GDestroyNotify. Mirrors
// PublishPipeline's PubStatsCtx exactly (see PublishPipeline.cpp).
struct SubStatsCtx {
    std::shared_ptr<SubscribeWebrtcSrc::InboundStatsCell> cell;
    std::shared_ptr<talq::webrtcStats::Shared> netq;
};
void subStatsCtxFree(gpointer p) { delete static_cast<SubStatsCtx *>(p); }

// The exact GValue type GstWebRTCStats fields use for a given stat was NOT
// verified anywhere in this repo before this feature (no prior inbound-rtp
// stats consumer existed) — only the GstWebRTCStatsType enum is declared in
// the local gstreamer-1.0 headers, not field shapes. Try the plausible
// integer representations defensively instead of hard-coding one; if NONE
// match, the caller warns once (loud, not a silently-inert glyph).
bool getStatCounter(const GstStructure *s, const char *field, quint64 &out)
{
    guint64 u64 = 0;
    if (gst_structure_get_uint64(s, field, &u64)) { out = u64; return true; }
    gint64 i64 = 0;
    if (gst_structure_get_int64(s, field, &i64)) { out = i64 < 0 ? 0 : quint64(i64); return true; }
    guint u32 = 0;
    if (gst_structure_get_uint(s, field, &u32)) { out = u32; return true; }
    gint i32 = 0;
    if (gst_structure_get_int(s, field, &i32)) { out = i32 < 0 ? 0 : quint64(i32); return true; }
    return false;
}

// "jitter" per W3C/GstWebRTC convention is a gdouble in SECONDS; fall back to
// an integer representation defensively (same reasoning as above).
bool getStatSeconds(const GstStructure *s, const char *field, double &outSeconds)
{
    gdouble d = 0.0;
    if (gst_structure_get_double(s, field, &d)) { outSeconds = d; return true; }
    guint64 u64 = 0;
    if (gst_structure_get_uint64(s, field, &u64)) { outSeconds = double(u64); return true; }
    return false;
}
} // namespace

void SubscribeWebrtcSrc::pollInboundRtp()
{
    if (!m_webrtcbin || m_shuttingDown.load()) return;
    // This 2 s tick also follows the loss-driven keyframe requests up: a sender with no
    // periodic keyframe (TalQ Android) repairs a damaged picture only when asked again.
    if (m_lossPliOn) requestKeyframeIfStillNeeded(*m_lossPli);
    static const int testKeyReqS = qEnvironmentVariableIntValue("TALQ_TEST_KEYREQ_S");
    if (testKeyReqS > 0 && m_lossPliOn)
        testKeyframeRequest(*m_lossPli, m_pipeline, testKeyReqS);
    // webrtcbin "get-stats" is async: it replies via a GstPromise carrying a
    // GstStructure of all RTC stats. onInboundStatsReady parses it on a
    // GStreamer thread and writes the shared cell that CallManager's
    // SignalQualityPolicy reads on the next 2 s tick. Exactly mirrors
    // PublishPipeline::pollOutboundRtp() (see the safety comment there).
    auto *ctx = new SubStatsCtx{ m_inboundStats, m_netq };
    GstPromise *promise =
        gst_promise_new_with_change_func(onInboundStatsReady, ctx, subStatsCtxFree);
    g_signal_emit_by_name(m_webrtcbin, "get-stats", nullptr, promise);
}

void SubscribeWebrtcSrc::onInboundStatsReady(GstPromise *promise, gpointer userData)
{
    // Runs on a GStreamer thread. Touches ONLY the shared cell (which
    // outlives this object) — never `this` — so a late reply during
    // subscriber teardown/rebuild is safe (mirrors PublishPipeline's
    // onStatsReady).
    auto *ctx = static_cast<SubStatsCtx *>(userData);
    std::shared_ptr<InboundStatsCell> cell = ctx->cell;

    const GstStructure *reply = gst_promise_get_reply(promise);
    if (reply) {
        auto report = talq::webrtcStats::parse(reply);
        std::lock_guard<std::mutex> lock(ctx->netq->mx);
        ctx->netq->report = report;
    }
    quint64 sumLost = 0, sumRecv = 0;
    quint64 sumAudioRecv = 0;   // the no-sound re-ask: audio streams only
    bool kindSeen = false;      // some inbound-rtp entry said whether it is audio or video
    double maxJitterSec = 0.0;
    bool foundLost = false, foundRecv = false;
    bool sawInboundRtp = false;
    if (reply) {
        // Gated RCA logging — TALQ_DEBUG_STATS=1. Risk #2 from the design
        // review: the field names/units below are standard GstWebRTC/W3C
        // convention but were never verified against THIS installed
        // gst-plugins-bad/gst-plugins-rs build before this feature, so a
        // one-time dump of the raw reply makes a stat-shape mismatch loud
        // instead of a silently-inert glyph.
        if (const char *dbg = std::getenv("TALQ_DEBUG_STATS"); dbg && *dbg == '1') {
            // The first reply and one ~16 s in (the 8th poll), once media flows: the
            // first comes before any packet and shows the field names only.
            static std::atomic<int> replies{0};
            if (const int nth = ++replies; nth == 1 || nth == 8) {
                gchar *s = gst_structure_to_string(reply);
                qDebug().noquote() << "SubscribeWebrtcSrc: get-stats reply #" + QString::number(nth) + " ="
                                   << s;
                g_free(s);
            }
        }
        // Flat structure whose fields are themselves GstStructures, one per
        // stat object (same technique as PublishPipeline::onStatsReady).
        // SUM packets-lost/packets-received across every inbound-rtp entry
        // (audio + video/simulcast legs) — matches how packets-sent is
        // summed on the publish side. Jitter is NOT summable across legs, so
        // take the MAX (the worst leg) as the tie-break signal instead.
        const int n = gst_structure_n_fields(reply);
        for (int i = 0; i < n; ++i) {
            const gchar *name = gst_structure_nth_field_name(reply, i);
            const GValue *val = gst_structure_get_value(reply, name);
            if (!val || !GST_VALUE_HOLDS_STRUCTURE(val)) continue;
            const GstStructure *s = static_cast<const GstStructure *>(
                g_value_get_boxed(val));
            if (!s) continue;
            GstWebRTCStatsType type;
            if (!(gst_structure_get(s, "type", GST_TYPE_WEBRTC_STATS_TYPE, &type, nullptr)
                  && type == GST_WEBRTC_STATS_INBOUND_RTP))
                continue;
            sawInboundRtp = true;
            quint64 lost = 0, recv = 0;
            if (getStatCounter(s, "packets-lost", lost)) { sumLost += lost; foundLost = true; }
            if (getStatCounter(s, "packets-received", recv)) { sumRecv += recv; foundRecv = true; }
            // Which stream this entry is: GStreamer 1.28's gstwebrtcstats.c sets "kind"
            // ("audio" / "video") from the transceiver of the pad it reports, and leaves
            // it out when that is unknown. An audio stream that never delivered a packet
            // has no pad and so no entry: with a kind on the others, that reads as 0.
            if (const gchar *kind = gst_structure_get_string(s, "kind")) {
                kindSeen = true;
                if (g_strcmp0(kind, "audio") == 0) sumAudioRecv += recv;
            }
            double jitterSec = 0.0;
            if (getStatSeconds(s, "jitter", jitterSec) && jitterSec > maxJitterSec)
                maxJitterSec = jitterSec;
        }
    }
    gst_promise_unref(promise);

    if (foundLost && foundRecv) {
        cell->packetsLost.store(sumLost, std::memory_order_relaxed);
        cell->packetsReceived.store(sumRecv, std::memory_order_relaxed);
        cell->jitterUs.store(quint64(qMax(0.0, maxJitterSec) * 1e6), std::memory_order_relaxed);
        cell->valid.store(true, std::memory_order_relaxed);
        cell->audioPacketsReceived.store(sumAudioRecv, std::memory_order_relaxed);
        cell->audioKindKnown.store(kindSeen, std::memory_order_relaxed);
        cell->replies.fetch_add(1, std::memory_order_release);   // last: see rxStatsReplies()
        // Say once whether the audio split works on this GStreamer: a stats field that is
        // not there must not make the no-sound re-ask a silent no-op.
        if (!kindSeen) {
            static std::atomic<bool> warnedKind{false};
            if (!warnedKind.exchange(true))
                qWarning() << "SubscribeWebrtcSrc: inbound-rtp stats carry no \"kind\" --"
                              " the no-sound re-ask cannot tell audio from video and stays off";
        } else if (sumAudioRecv > 0) {
            static std::atomic<bool> loggedAudio{false};
            if (!loggedAudio.exchange(true))
                qInfo() << "SubscribeWebrtcSrc: inbound-rtp kind=audio read, packets-received"
                        << sumAudioRecv << "-- the no-sound re-ask is measuring";
        }
    } else if (sawInboundRtp) {
        // An inbound-rtp object exists but its packets-lost/packets-received
        // could not be read: a stat-shape mismatch on this libgstwebrtc would
        // leave the signal-quality glyph silently INERT (never sees valid
        // data -> never buckets -> stays on its optimistic default forever).
        // Surface once, loudly, so it is caught rather than a silent no-op.
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true))
            qWarning() << "SubscribeWebrtcSrc: inbound-rtp stat has no readable "
                          "packets-lost/packets-received — signal-quality glyph "
                          "is INERT (libgstwebrtc stat-shape mismatch)";
    }
}

namespace {
// What kind of stream does this rtpjitterbuffer feed? Reads the RTP caps of the pads of
// the element its src pad is linked to (the payload-type demuxer), which carry
// media / encoding-name / clock-rate. Leaves the outputs untouched if nothing is found.
void rtpKindBehind(GstElement *jb, int &clockRate, QByteArray &media, QByteArray &encoding)
{
    GstPad *src = gst_element_get_static_pad(jb, "src");
    if (!src) return;
    GstPad *peer = gst_pad_get_peer(src);
    gst_object_unref(src);
    if (!peer) return;
    GstElement *next = gst_pad_get_parent_element(peer);
    gst_object_unref(peer);
    if (!next) return;

    auto readCaps = [&](GstPad *pad) {
        if (GstCaps *caps = gst_pad_get_current_caps(pad)) {
            if (gst_caps_get_size(caps) > 0) {
                const GstStructure *cs = gst_caps_get_structure(caps, 0);
                int cr = 0;
                if (gst_structure_get_int(cs, "clock-rate", &cr) && cr > 0) clockRate = cr;
                if (const gchar *m = gst_structure_get_string(cs, "media")) media = m;
                if (const gchar *e = gst_structure_get_string(cs, "encoding-name")) encoding = e;
            }
            gst_caps_unref(caps);
        }
    };
    GstIterator *it = gst_element_iterate_src_pads(next);
    GValue v = G_VALUE_INIT;
    bool done = false;
    while (!done && it) {
        switch (gst_iterator_next(it, &v)) {
        case GST_ITERATOR_OK:
            readCaps(GST_PAD(g_value_get_object(&v)));
            g_value_reset(&v);
            if (!media.isEmpty() || clockRate > 0) done = true;
            break;
        case GST_ITERATOR_RESYNC:
            gst_iterator_resync(it);
            break;
        default:
            done = true;
            break;
        }
    }
    g_value_unset(&v);
    if (it) gst_iterator_free(it);
    gst_object_unref(next);
}
} // namespace

// Every 10 s: what the receive jitterbuffers say about loss, lateness and
// retransmission. Audio is always logged (that is where a skip is heard); video
// only in an interval where something was lost or late, to keep the log short.
// Reads the "stats" property of each rtpjitterbuffer inside webrtcbin (found by
// walking the bin: webrtcbin does not name them), so nothing here is a guess about
// webrtcbin's internals beyond the element's factory name.
void SubscribeWebrtcSrc::logReceiveStats()
{
    if (!m_webrtcbin || m_shuttingDown.load() || !GST_IS_BIN(m_webrtcbin)) return;

    talq::webrtcStats::Report now;
    { std::lock_guard<std::mutex> lock(m_netq->mx); now = m_netq->report; }
    const qint64 elapsed = m_netqElapsed.isValid() ? m_netqElapsed.restart() : 0;
    if (!m_netqElapsed.isValid()) m_netqElapsed.start();
    auto leg = [elapsed](const char *name, const talq::webrtcStats::Stream &s,
                         const talq::webrtcStats::Stream &before,
                         const talq::webrtcStats::Stream &sender,
                         const talq::webrtcStats::Stream &senderBefore) {
        using namespace talq::webrtcStats;
        return QStringLiteral(" %1Kbps=%2 %1Recv=%3 %1Lost=%4 %1SenderSent=%5 %1JitterMs=%6 %1Nack=%7 %1Pli=%8")
            .arg(QLatin1String(name))
            .arg(kbps(s.bytes, before.bytes, elapsed))
            .arg(delta(s.packets, before.packets))
            .arg(delta(s.lost, before.lost))
            .arg(delta(sender.packets, senderBefore.packets))
            .arg(millis(s.jitterSec))
            .arg(delta(s.nack, before.nack))
            .arg(delta(s.pli, before.pli))
            + QStringLiteral(" %1SenderKbps=%2").arg(QLatin1String(name))
                  .arg(kbps(sender.bytes, senderBefore.bytes, elapsed));
    };
    qInfo().noquote().nospace() << "[NETQ] RX peer=" << m_remoteSessionId.left(12)
        << leg("audio", now.rxAudio, m_netqPrevious.rxAudio, now.senderAudio, m_netqPrevious.senderAudio)
        << leg("video", now.rxVideo, m_netqPrevious.rxVideo, now.senderVideo, m_netqPrevious.senderVideo);
    m_netqPrevious = now;

    // Loss-driven keyframe requests (onDepayEvent) in total and since the last video line that
    // showed them, plus the ones held back while paused. Compare pli= with webrtcbin's
    // inbound-rtp fir-count + pli-count (they go out as PLIs; see onDepayEvent).
    const quint64 plis = m_lossPli->plis.load(std::memory_order_relaxed);
    const quint64 dPlis = plis - qMin(plis, m_lossPliLogged);
    const quint64 pliSkipped = m_lossPli->skipped.load(std::memory_order_relaxed);
    bool printedVideo = false;                       // m_lossPliLogged moves on only then

    // The retransmission receiver's totals (rtprtxreceive, one per RTP session; see below).
    bool sawJitterbuffer = false, rtxRecvFound = false;
    guint rtxReq = 0, rtxPkts = 0, rtxAssoc = 0;

    GstIterator *it = gst_bin_iterate_recurse(GST_BIN(m_webrtcbin));
    if (!it) return;
    GValue v = G_VALUE_INIT;
    bool done = false;
    while (!done) {
        switch (gst_iterator_next(it, &v)) {
        case GST_ITERATOR_OK: {
            GstElement *el = GST_ELEMENT(g_value_get_object(&v));
            GstElementFactory *f = el ? gst_element_get_factory(el) : nullptr;
            if (f && g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)),
                               "rtpjitterbuffer") == 0) {
                sawJitterbuffer = true;
                GstStructure *st = nullptr;
                g_object_get(el, "stats", &st, nullptr);
                if (st) {
                    guint64 pushed = 0, lost = 0, late = 0, dup = 0, rtx = 0, rtxOk = 0,
                            jitterNs = 0, rttNs = 0;
                    gst_structure_get_uint64(st, "num-pushed", &pushed);
                    gst_structure_get_uint64(st, "num-lost", &lost);
                    gst_structure_get_uint64(st, "num-late", &late);
                    gst_structure_get_uint64(st, "num-duplicates", &dup);
                    gst_structure_get_uint64(st, "rtx-count", &rtx);
                    gst_structure_get_uint64(st, "rtx-success-count", &rtxOk);
                    gst_structure_get_uint64(st, "avg-jitter", &jitterNs);
                    gst_structure_get_uint64(st, "rtx-rtt", &rttNs);
                    gst_structure_free(st);

                    guint latencyMs = 0;
                    g_object_get(el, "latency", &latencyMs, nullptr);
                    // The lip-sync offset rtpbin has put on this stream (ns, signed). webrtcbin
                    // leaves rtpbin's rtcp-sync at its default, "always": from the senders' RTCP
                    // reports rtpbin delays whichever stream would otherwise play ahead of the
                    // other, by up to max-ts-offset (3 s by default). Positive = this stream's
                    // buffers are stamped later, which the audio sink (it syncs to the clock)
                    // plays as extra delay; the video appsink does not sync, so video shows
                    // as soon as it decodes and gains nothing from it. Logged so an echo or
                    // latency investigation can see whether lip-sync adds audio delay on top
                    // of the jitterbuffer latency.
                    gint64 tsOffsetNs = 0;
                    g_object_get(el, "ts-offset", &tsOffsetNs, nullptr);
                    // Audio or video? The jitterbuffer's own pads carry only the ssrc
                    // (verified: caps are just "application/x-rtp, ssrc=..."), so ask the
                    // element downstream of it, whose pads carry the full RTP caps.
                    int clockRate = 0;
                    QByteArray media, encoding;
                    rtpKindBehind(el, clockRate, media, encoding);
                    const bool audio = media == "audio" || encoding.toUpper() == "OPUS" || clockRate == 48000;
                    const bool video = media == "video" || clockRate == 90000;
                    const char *kind = audio ? "audio" : (video ? "video" : "stream");

                    JbPrev &prev = m_jbPrev[quintptr(el)];
                    const quint64 dLost = lost - qMin<quint64>(lost, prev.lost);
                    const quint64 dLate = late - qMin<quint64>(late, prev.late);
                    const quint64 dRtx = rtx - qMin<quint64>(rtx, prev.rtx);
                    const bool quiet = dLost == 0 && dLate == 0 && dRtx == 0;
                    prev = JbPrev{pushed, lost, late, dup, rtx, rtxOk};
                    if (audio || !quiet) {
                        // pli= only on video lines: the count is this subscriber's, and audio
                        // never asks for a keyframe. "off" = TALQ_NO_LOSS_PLI.
                        QByteArray pliText;
                        if (video && !audio && !m_lossPliOn)
                            pliText = " pli=off";
                        else if (video && !audio) {
                            pliText = " pli=" + QByteArray::number(plis) + "(+"
                                      + QByteArray::number(dPlis) + ") pliSkipped="
                                      + QByteArray::number(pliSkipped);
                            printedVideo = true;
                        }
                        qInfo().nospace()
                            << "[RXSTATS] " << kind << " jb latency=" << latencyMs
                            << "ms pushed=" << pushed
                            << " lost=" << lost << "(+" << dLost << ")"
                            << " late=" << late << "(+" << dLate << ")"
                            << " dup=" << dup
                            << " rtx=" << rtx << "(+" << dRtx << ") rtxOk=" << rtxOk
                            << " rtt=" << qRound(rttNs / 1e6) << "ms"
                            << " avgJitter=" << qRound(jitterNs / 1e6) << "ms"
                            // Appended, not inserted, so the fields before it keep their places.
                            << " tsOffset=" << qRound64(tsOffsetNs / 1e6) << "ms"
                            << pliText.constData();
                    }
                }
            } else if (f && g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)),
                                      "rtprtxreceive") == 0) {
                rtxRecvFound = true;
                guint n = 0;
                if (readUintProp(el, "num-rtx-requests", n)) rtxReq += n;
                if (readUintProp(el, "num-rtx-packets", n)) rtxPkts += n;
                if (readUintProp(el, "num-rtx-assoc-packets", n)) rtxAssoc += n;
                // #217: once per subscriber, which payload types this receiver treats as
                // retransmissions. An empty map means an RTX packet is never recognised,
                // so packets= stays 0 even when the media server does resend.
                if (!m_rtxMapLogged) {
                    m_rtxMapLogged = true;
                    GstStructure *map = nullptr;
                    g_object_get(el, "payload-type-map", &map, nullptr);
                    gchar *txt = map ? gst_structure_to_string(map) : nullptr;
                    qInfo().nospace() << "[RXSTATS] rtxreceive payload-type-map: "
                                      << (txt ? txt : "(none)");
                    g_free(txt);
                    if (map) gst_structure_free(map);
                }
            }
            g_value_reset(&v);
            break;
        }
        case GST_ITERATOR_RESYNC:
            gst_iterator_resync(it);
            break;
        default:
            done = true;
            break;
        }
    }
    g_value_unset(&v);
    gst_iterator_free(it);
    // The retransmission receiver (#172): the requests it passed upstream, the retransmitted
    // packets that came back, and those it gave back to their stream. Requests with no packets:
    // the sender answered none (the NACK was not filed under its video stream, or it no longer
    // had the packet; anything lost before the media server is gone for good). Fewer assoc than
    // packets: some came back but could not be restored. Printed only when a count moved.
    // #217: how many NACK messages our RTP session actually sent to the media server, per
    // remote stream (RTPSource "sent-nack-count"). Requests above with no NACKs sent means
    // they never left this machine; NACKs sent with no packets back means the server did not
    // answer them.
    QByteArray nackText;
    if (GstElement *rtpbin = gst_bin_get_by_name(GST_BIN(m_webrtcbin), "rtpbin")) {
        GObject *session = nullptr;
        g_signal_emit_by_name(rtpbin, "get-internal-session", 0u, &session);
        if (session) {
            GstStructure *st = nullptr;
            g_object_get(session, "stats", &st, nullptr);
            const GValue *arr = st ? gst_structure_get_value(st, "source-stats") : nullptr;
            if (arr && G_VALUE_HOLDS(arr, G_TYPE_VALUE_ARRAY)) {
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
                GValueArray *va = static_cast<GValueArray *>(g_value_get_boxed(arr));
                for (guint i = 0; va && i < va->n_values; ++i) {
                    const GstStructure *ss = gst_value_get_structure(&va->values[i]);
                    gboolean internal = TRUE, sender = FALSE;
                    guint ssrc = 0, nacks = 0;
                    gst_structure_get_boolean(ss, "internal", &internal);
                    gst_structure_get_boolean(ss, "is-sender", &sender);
                    if (internal || !sender) continue;
                    gst_structure_get_uint(ss, "ssrc", &ssrc);
                    if (!gst_structure_get_uint(ss, "sent-nack-count", &nacks)) continue;
                    // have-sr: a Sender Report from the media server reached us. Without one our
                    // Receiver Reports carry no LSR, the server cannot measure the round trip,
                    // and Janus only keeps packets for resending once it has (#217).
                    gboolean haveSr = FALSE;
                    gst_structure_get_boolean(ss, "have-sr", &haveSr);
                    nackText += " " + QByteArray::number(ssrc) + ":" + QByteArray::number(nacks)
                              + (haveSr ? "/sr" : "/no-sr");
                }
G_GNUC_END_IGNORE_DEPRECATIONS
            }
            if (st) gst_structure_free(st);
            g_object_unref(session);
        }
        gst_object_unref(rtpbin);
    }
    if (rtxRecvFound) {
        if (rtxReq != m_rtxRecvReq || rtxPkts != m_rtxRecvPkts || rtxAssoc != m_rtxRecvAssoc) {
            qInfo().nospace()
                << "[RXSTATS] rtxreceive requests=" << rtxReq << "(+" << (rtxReq - qMin(rtxReq, m_rtxRecvReq))
                << ") packets=" << rtxPkts << "(+" << (rtxPkts - qMin(rtxPkts, m_rtxRecvPkts))
                << ") assoc=" << rtxAssoc << "(+" << (rtxAssoc - qMin(rtxAssoc, m_rtxRecvAssoc)) << ")"
                << " nacksSent=[" << nackText.trimmed().constData() << "]";
            m_rtxRecvReq = rtxReq;
            m_rtxRecvPkts = rtxPkts;
            m_rtxRecvAssoc = rtxAssoc;
        }
    } else if (sawJitterbuffer && !m_rtxRecvMissingLogged) {
        m_rtxRecvMissingLogged = true;
        qInfo() << "[RXSTATS] no rtprtxreceive in this subscriber: a retransmitted packet cannot be"
                   " given back to its stream";
    }
    // Only after a video line has shown the delta. The jitterbuffer counts num-lost when its
    // lost-packet timer fires, but the request goes out later, when its output thread pushes
    // the event. A tick boundary between the two leaves the request in a tick with no new loss,
    // which prints no video line; moving on every tick would drop it from every (+delta).
    if (printedVideo)
        m_lossPliLogged = plis;
}

// Read-only twin of the walk above for the [AUDSINK] line: the first audio jitterbuffer's
// latency and its lost / late totals as they are now. Leaves m_jbPrev alone, so the
// [RXSTATS] deltas are not disturbed.
bool SubscribeWebrtcSrc::audioJitterSnapshot(guint &latencyMs, quint64 &lost, quint64 &late) const
{
    if (!m_webrtcbin || m_shuttingDown.load() || !GST_IS_BIN(m_webrtcbin)) return false;
    GstIterator *it = gst_bin_iterate_recurse(GST_BIN(m_webrtcbin));
    if (!it) return false;
    bool found = false;
    GValue v = G_VALUE_INIT;
    bool done = false;
    while (!done && !found) {
        switch (gst_iterator_next(it, &v)) {
        case GST_ITERATOR_OK: {
            GstElement *el = GST_ELEMENT(g_value_get_object(&v));
            GstElementFactory *f = el ? gst_element_get_factory(el) : nullptr;
            if (f && g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)), "rtpjitterbuffer") == 0) {
                int clockRate = 0;
                QByteArray media, encoding;
                rtpKindBehind(el, clockRate, media, encoding);
                if (media == "audio" || encoding.toUpper() == "OPUS" || clockRate == 48000) {
                    GstStructure *st = nullptr;
                    g_object_get(el, "stats", &st, nullptr);
                    guint64 l = 0, lt = 0;
                    if (st) {
                        gst_structure_get_uint64(st, "num-lost", &l);
                        gst_structure_get_uint64(st, "num-late", &lt);
                        gst_structure_free(st);
                    }
                    guint lat = 0;
                    g_object_get(el, "latency", &lat, nullptr);
                    latencyMs = lat;
                    lost = l;
                    late = lt;
                    found = true;
                }
            }
            g_value_reset(&v);
            break;
        }
        case GST_ITERATOR_RESYNC:
            gst_iterator_resync(it);
            break;
        default:
            done = true;
            break;
        }
    }
    g_value_unset(&v);
    gst_iterator_free(it);
    return found;
}

// [AUDSINK]: the playback sinks' "Unexpected discontinuity ... resyncing" warnings since the
// last line, each one an audible skip in this peer's sound. Counted by the log function on
// the sinks (AudioSinkDiscont.h); reported with the endpoint and buffering the sink read
// back at its last device set and the receive jitterbuffer as it is now, so a field log can
// tell a sink/endpoint problem (the counts move, the jitterbuffer is clean) from network
// loss arriving late. Main thread, on the bus watch's 5 s RX audio window: at most one line
// per 5 s. Nothing is printed while there is nothing new.
void SubscribeWebrtcSrc::reportPlaybackDiscont()
{
    quint64 total = 0;
    {
        std::lock_guard<std::mutex> lk(m_videoSinkMutex);
        for (GstElement *s : m_audioSinks) total += talq::audioSinkDiscontCount(s);
    }
    if (total <= m_discontLogged) return;
    const quint64 delta = total - m_discontLogged;
    const qint64 nowUs = g_get_monotonic_time();
    const qint64 sinceMs = m_discontLoggedUs > 0 ? (nowUs - m_discontLoggedUs) / 1000 : -1;
    m_discontLogged = total;
    m_discontLoggedUs = nowUs;
    QByteArray shown;
    qint64 bufferUs = -1, latencyUs = -1;
    {
        std::lock_guard<std::mutex> lk(m_audioOutput->boundMx);
        shown = m_audioOutput->boundShown;
        bufferUs = m_audioOutput->bufferTimeUs;
        latencyUs = m_audioOutput->latencyTimeUs;
    }
    guint jbLatencyMs = 0;
    quint64 lost = 0, late = 0;
    const bool haveJb = audioJitterSnapshot(jbLatencyMs, lost, late);
    QDebug line = qWarning().noquote().nospace();
    line << "[AUDSINK] " << m_remoteSessionId.left(8) << ": playback resynced " << delta << " time(s) "
         << (sinceMs >= 0 ? QStringLiteral("in the last %1 s").arg(sinceMs / 1000) : QStringLiteral("so far"))
         << " (total " << total << "; audible skips) -- as last set: render device="
         << (shown.isEmpty() ? QStringLiteral("?") : QString::fromUtf8(shown))
         << " buffer-time=" << bufferUs << "us latency-time=" << latencyUs << "us";
    if (haveJb)
        line << "; rx jitterbuffer now: jbLatencyMs=" << jbLatencyMs << " jbLost=" << lost << " jbLate=" << late;
    else
        line << "; rx jitterbuffer n/a";
}

void SubscribeWebrtcSrc::cleanup()
{
    m_lossPli->stopped.store(true);   // first: a late loss event or depayloader add then does nothing
    m_nack->stopped.store(true);      // likewise a late new-jitterbuffer
    if (m_rxStatsTimer) m_rxStatsTimer->stop();           // no stats walk on a torn-down bin
    m_shuttingDown.store(true);   // 0.52.17 — block a late streaming-thread onPadAdded from re-pointing m_videoAppsink
    if (m_keyframeWatchdog) m_keyframeWatchdog->stop();   // no PLI on a torn-down pipeline
    if (m_livenessWatchdog) m_livenessWatchdog->stop();   // D1 — same, persistent watchdog
    if (m_busWatchId > 0) { g_source_remove(m_busWatchId); m_busWatchId = 0; }
    if (m_webrtcsrc)    g_signal_handlers_disconnect_by_data(m_webrtcsrc, this);
    if (m_webrtcbin)    g_signal_handlers_disconnect_by_data(m_webrtcbin, this);
    // 0.52.17 — snapshot the appsink AND the pipeline together under m_videoSinkMutex,
    // then do the (slow) disconnect / unref / worker-spawn OUTSIDE the lock. onPadAdded
    // attaches conv+sink to m_pipeline AND ref-stores m_videoAppsink under the SAME lock
    // while re-checking m_shuttingDown, so the two are SERIALIZED against teardown:
    // cleanup either sees onPadAdded's appsink+pipeline here (and tears them down) or
    // onPadAdded runs after and bails on m_shuttingDown / null m_pipeline. This closes
    // BOTH (a) the hangup UAF — g_signal_handlers_disconnect_by_data on a FREED appsink,
    // the exact 0.52.16 crash (the deleteLater() fix was downstream of here) — via OUR
    // ref (taken in onPadAdded) keeping the appsink alive across the disconnect, AND
    // (b) the teardown race where onPadAdded could gst_bin_add_many(GST_BIN(null)) →
    // crash, or orphan its appsink ref → leak.
    GstElement *vsink = nullptr, *pipe = nullptr;
    std::vector<GstElement *> asinks, avols;
    {
        std::lock_guard<std::mutex> lk(m_videoSinkMutex);
        vsink = m_videoAppsink; m_videoAppsink = nullptr;
        pipe  = m_pipeline;     m_pipeline     = nullptr;
        asinks.swap(m_audioSinks);
        avols.swap(m_audioVolumes);
    }
    if (vsink) {
        g_signal_handlers_disconnect_by_data(vsink, this);
        gst_object_unref(vsink);   // drop the ref taken in onPadAdded
    }
    for (GstElement *s : asinks)
        gst_object_unref(s);       // the pipeline still owns them; a pending device set holds its own ref
    for (GstElement *v : avols)
        gst_object_unref(v);       // likewise owned by the pipeline
    // The pipeline is NULLed and freed on a worker below; the handler would only find its
    // cell stopped, but disconnecting releases the cell now.
    if (pipe && m_deepAddedId) g_signal_handler_disconnect(pipe, m_deepAddedId);
    m_deepAddedId = 0;
    if (m_aecPlayoutSink) g_signal_handlers_disconnect_by_data(m_aecPlayoutSink, this); // AEC single-pipeline
    if (m_signaller)    g_signal_handlers_disconnect_by_data(m_signaller, this);
    m_webrtcbin = nullptr;  // webrtcsrc-owned; not unref'd
    if (pipe) {
        // 0.43.0 — detach the NULL transition to a worker thread: the synchronous
        // set_state(NULL) of a webrtcsrc + decodebin3 + HW decoder can block the Qt
        // main thread on a pad stream lock / GPU teardown when a peer leaves.
        // 0.51.x AEC fix: hand our ref on the publisher's far-end appsrc to the worker
        // so it's unrefed AFTER this pipeline's NULL — by then the AEC appsink + its
        // streaming thread are stopped, so no push can race the unref.
        GstElement *farAppsrc;
        { std::lock_guard<std::mutex> lk(m_farAppsrcMutex); farAppsrc = m_farAppsrcExt; m_farAppsrcExt = nullptr; }
        std::thread([pipe, farAppsrc]() {
            gst_element_set_state(pipe, GST_STATE_NULL);
            gst_object_unref(pipe);
            if (farAppsrc) gst_object_unref(farAppsrc);
        }).detach();
    }
    if (m_signaller) { g_object_unref(m_signaller); m_signaller = nullptr; }
    m_webrtcsrc = nullptr;
    m_videoConvert = nullptr;
    // m_videoAppsink already nulled+unref'd under m_videoSinkMutex above
    m_aecPlayoutSink = nullptr; // owned by the pipeline (freed with it)
    // AEC fix: if there was no pipeline, the worker block above didn't run — drop
    // our appsrc ref here (null if the worker already took it).
    GstElement *fa;
    { std::lock_guard<std::mutex> lk(m_farAppsrcMutex); fa = m_farAppsrcExt; m_farAppsrcExt = nullptr; }
    if (fa) gst_object_unref(fa);
    m_offerDelivered = false;
    m_webrtcStarted = false;
    m_pendingRemoteIce.clear();
}

void SubscribeWebrtcSrc::setRemoteOffer(const QString &sdp)
{
    m_pendingOffer = sdp;          // held until webrtcsrc has emitted "start"
    feedOfferToSignaller();
}

// Janus is the offerer in the MCU subscriber model, so webrtcsrc is the
// ANSWERER. The answerer handshake is: session-started (webrtcsrc builds
// its webrtcbin/session) → session-description with the OFFER (webrtcsrc
// sets remote, creates the answer, emits "send-session-description" back)
// → handle-ice for each remote candidate. We must NOT emit
// "session-requested" with a null offer — that makes webrtcsrc generate
// its OWN offer and glare with Janus. Runs once, only when both the offer
// is in hand and webrtcsrc has emitted "start".
void SubscribeWebrtcSrc::feedOfferToSignaller()
{
    QMutexLocker lk(&m_feedMutex);
    if (!m_signaller || !m_webrtcStarted || m_offerDelivered ||
        m_pendingOffer.isEmpty())
        return;

    const QByteArray sdpUtf8 = m_pendingOffer.toUtf8();
    GstSDPMessage *msg = nullptr;
    if (gst_sdp_message_new(&msg) != GST_SDP_OK ||
        gst_sdp_message_parse_buffer((const guint8*)sdpUtf8.constData(),
                                     sdpUtf8.size(), msg) != GST_SDP_OK) {
        if (msg) gst_sdp_message_free(msg);
        lk.unlock();
        emit error("Could not parse the incoming video offer");
        return;
    }
    GstWebRTCSessionDescription *desc =
        gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_OFFER, msg);

    const QByteArray sid  = m_sessionId.toUtf8();
    const QByteArray peer = m_remoteSessionId.toUtf8();
    qDebug() << "SubscribeWebrtcSrc: handshake → session-started + offer"
                " (session" << m_sessionId.left(12) << ")";
    logSdpKeys("OFFER", m_pendingOffer);
    // Which received streams may ask the sender to resend a lost packet (#172): read from this
    // offer now, before webrtcsrc builds the webrtcbin whose jitterbuffers onNewJitterbuffer
    // configures from it.
    {
        std::vector<talq::OfferMediaNack> plan = talq::parseOfferNack(m_pendingOffer.toStdString());
        qInfo().nospace() << "SubscribeWebrtcSrc[" << m_nack->tag.constData() << "]: NACK in the offer: "
                          << talq::describeOfferNack(plan).c_str()
                          << (m_nack->keepAll ? " (TALQ_NACK_ALL: no stream is switched off)" : "");
        std::lock_guard<std::mutex> nk(m_nack->mx);
        m_nack->offer = std::move(plan);
    }
    g_signal_emit_by_name(m_signaller, "session-started",
                          sid.constData(), peer.constData());
    g_signal_emit_by_name(m_signaller, "session-description",
                          sid.constData(), desc);
    gst_webrtc_session_description_free(desc);
    m_offerDelivered = true;
    m_offerDeliveredMs.store(QDateTime::currentMSecsSinceEpoch(), std::memory_order_relaxed);
    // Remote ICE is NOT flushed here via "handle-ice" (same unreliable
    // run-stage path as send-ice). webrtcsrc emits "webrtcbin-ready"
    // right after this; onWebrtcbinReady flushes m_pendingRemoteIce
    // straight into webrtcbin.
}

void SubscribeWebrtcSrc::addIceCandidate(const QString &candidate,
                                         int sdpMLineIndex, const QString &sdpMid)
{
    Q_UNUSED(sdpMid)
    m_remoteCandidatesGiven.fetch_add(1, std::memory_order_relaxed);
    // Prefer the authoritative webrtcbin path (set once webrtcbin-ready
    // fired). Until then queue; onWebrtcbinReady flushes the backlog.
    if (m_webrtcbin) {
        qDebug() << "SubscribeWebrtcSrc: addIceCandidate → webrtcbin mline"
                 << sdpMLineIndex << candidate.left(50);
        const QByteArray cand = candidate.toUtf8();
        g_signal_emit_by_name(m_webrtcbin, "add-ice-candidate",
                               (guint)sdpMLineIndex, cand.constData());
        return;
    }
    qDebug() << "SubscribeWebrtcSrc: addIceCandidate QUEUED (no webrtcbin yet)"
                " mline" << sdpMLineIndex;
    m_pendingRemoteIce.append({ sdpMLineIndex, candidate });
}

// webrtcsrc emitted "start" on the signaller — its handlers are now
// connected and it is ready for the session. Re-drive the offer feed
// (deferred to the Qt loop so it never re-enters this emission).
gboolean SubscribeWebrtcSrc::sigStart(GObject *, gpointer ud)
{
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    {
        QMutexLocker lk(&self->m_feedMutex);
        self->m_webrtcStarted = true;
    }
    qDebug() << "SubscribeWebrtcSrc: webrtcsrc started signaller";
    QPointer<SubscribeWebrtcSrc> g(self);
    QMetaObject::invokeMethod(self, [g]() { if (g) g->feedOfferToSignaller(); },
                              Qt::QueuedConnection);
    return TRUE;
}

gboolean SubscribeWebrtcSrc::sigStop(GObject *, gpointer)
{
    qDebug() << "SubscribeWebrtcSrc: signaller stop";
    return TRUE;
}

gboolean SubscribeWebrtcSrc::sigEndSession(GObject *, const gchar *sid, gpointer ud)
{
    qInfo() << "SubscribeWebrtcSrc: end-session" << (sid ? sid : "?");
    // The SFU ended THIS subscriber feed (publisher migrated / renegotiated
    // — e.g. peer toggled their camera). Tell CallManager so it can
    // re-subscribe, instead of letting the follow-on webrtcbin ICE
    // "failed" tear the whole call down. Queued: we're on a GStreamer/
    // signaller thread; deliver on the Qt event loop.
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    if (self) {
        QPointer<SubscribeWebrtcSrc> g(self);
        QMetaObject::invokeMethod(self, [g]() {
            if (g) emit g->sessionEnded();
        }, Qt::QueuedConnection);
    }
    return TRUE;
}

// webrtcsrc exposes its internal webrtcbin. The send-ice signal lacks
// .run_last() (unlike send-session-description), so from a C signaller
// our connected handler can be pre-empted by the RUN_FIRST class
// closure + Break accumulator and never fire — leaving the subscriber
// with zero local ICE → DTLS never keys. Bind ICE straight to
// webrtcbin instead (plain GStreamer C API): authoritative, no signal
// run-stage ambiguity.
void SubscribeWebrtcSrc::onWebrtcbinReady(GObject *, const gchar *peerId,
                                          GstElement *webrtcbin, gpointer ud)
{
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    if (!self || !webrtcbin) return;
    self->m_webrtcbin = webrtcbin;  // webrtcsrc-owned; do not unref
    qDebug() << "SubscribeWebrtcSrc: webrtcbin-ready peer"
             << (peerId ? peerId : "?") << "→ driving ICE on webrtcbin";

    // Receive jitterbuffer depth, on the webrtcbin (see the D5 note where webrtcsrc
    // is built). webrtcbin hands it on to every jitterbuffer it creates, audio and
    // video alike. TALQ_RX_LATENCY_MS overrides it for an experiment (0 = leave
    // webrtcbin's own default); the applied value is read BACK and logged, and each
    // jitterbuffer's own value is in the [RXSTATS] line, so a build that silently
    // does nothing is visible in the log instead of in the field.
    {
        int wantMs = 400;
        const QByteArray env = qgetenv("TALQ_RX_LATENCY_MS");
        if (!env.isEmpty()) {
            bool ok = false;
            const int v = env.toInt(&ok);
            if (ok && v >= 0 && v <= 2000) wantMs = v;
        }
        if (wantMs > 0 && g_object_class_find_property(G_OBJECT_GET_CLASS(webrtcbin), "latency")) {
            g_object_set(webrtcbin, "latency", (guint)wantMs, nullptr);
            guint got = 0;
            g_object_get(webrtcbin, "latency", &got, nullptr);
            qInfo() << "SubscribeWebrtcSrc: receive jitterbuffer latency set to" << wantMs
                    << "ms (webrtcbin now reports" << got << "ms)";
        } else if (wantMs > 0) {
            qWarning() << "SubscribeWebrtcSrc: webrtcbin has no latency property; "
                          "the receive jitterbuffer stays at its default";
        }
    }
    // Retransmission requests only for the streams the sender can answer (#172, see
    // onNewJitterbuffer). Connected here, before the answer exists, so it is in place before the
    // first jitterbuffer. webrtcbin connected its own handler when it made the rtpbin, so that
    // one runs first and the value set here is the one that stays.
    if (GstElement *rtpbin = gst_bin_get_by_name(GST_BIN(webrtcbin), "rtpbin")) {
        g_signal_connect_data(rtpbin, "new-jitterbuffer", G_CALLBACK(onNewJitterbuffer),
                              new NackCellPtr(self->m_nack), deleteNackCellClosure, GConnectFlags(0));
        gst_object_unref(rtpbin);
    } else {
        qWarning().nospace() << "SubscribeWebrtcSrc[" << self->m_nack->tag.constData()
                             << "]: no rtpbin inside webrtcbin; every stream keeps the retransmission"
                                " requests webrtcbin gave it";
    }
    // Statistics timer, on the main thread (this callback is on a GStreamer thread).
    {
        QPointer<SubscribeWebrtcSrc> g(self);
        QMetaObject::invokeMethod(self, [g]() {
            if (!g || g->m_rxStatsTimer) return;
            g->m_rxStatsTimer = new QTimer(g);
            // 10 s; TALQ_RX_STATS_MS shortens it for a test (a bot call is shorter than that).
            const int everyMs = qBound(500, qEnvironmentVariableIntValue("TALQ_RX_STATS_MS"), 60000);
            g->m_rxStatsTimer->setInterval(qEnvironmentVariableIsSet("TALQ_RX_STATS_MS") ? everyMs : 10000);
            QObject::connect(g->m_rxStatsTimer, &QTimer::timeout, g,
                             [g]() { if (g) g->logReceiveStats(); });
            g->m_rxStatsTimer->start();
        }, Qt::QueuedConnection);
    }
    // Disable ICE-TCP gathering, matching PublishPipeline. webrtcsrc doesn't
    // expose ice-tcp on itself -- it lives on the nested ice-agent
    // (GstWebRTCNice) that only becomes reachable once webrtcbin exists, i.e.
    // right here. See PublishPipeline.cpp's ice-agent block for the full
    // rationale (Janus runs ICE-TCP disabled cluster-wide; libnice
    // unconditionally rejects TCP-transport remote candidates either way).
    {
        GObject *iceAgent = nullptr;
        g_object_get(webrtcbin, "ice-agent", &iceAgent, nullptr);
        if (iceAgent) {
            g_object_set(iceAgent, "ice-tcp", FALSE, nullptr);
            g_object_unref(iceAgent);
        }
    }
    g_signal_connect(webrtcbin, "on-ice-candidate",
                     G_CALLBACK(&SubscribeWebrtcSrc::onWebrtcbinLocalIce), self);
    // Propagate the REAL ICE connection state. Without this iceStateChanged
    // is never emitted, so CallManager never sees the subscriber connect
    // and the call is stuck "Connecting" forever even though media flows.
    g_signal_connect(webrtcbin, "notify::ice-connection-state",
                     G_CALLBACK(&SubscribeWebrtcSrc::onWebrtcbinIceConnState), self);
    // webrtcbin is created mid-handshake and may already be past CONNECTED
    // before we attached the notify — emit the current state once so we
    // don't wait forever for an edge that already fired.
    SubscribeWebrtcSrc::onWebrtcbinIceConnState(webrtcbin, nullptr, self);
    // Flush any remote candidates that arrived before the bin existed.
    for (const auto &c : self->m_pendingRemoteIce) {
        const QByteArray cand = c.second.toUtf8();
        g_signal_emit_by_name(webrtcbin, "add-ice-candidate",
                               (guint)c.first, cand.constData());
    }
    self->m_pendingRemoteIce.clear();
}

void SubscribeWebrtcSrc::onWebrtcbinLocalIce(GstElement *, guint mlineIndex,
                                             gchar *candidate, gpointer ud)
{
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    if (!self || !candidate) return;
    qDebug() << "SubscribeWebrtcSrc: webrtcbin LOCAL ICE mline" << mlineIndex
             << QString::fromUtf8(candidate).left(50);
    QString c = QString::fromUtf8(candidate);
    int idx = (int)mlineIndex;
    QPointer<SubscribeWebrtcSrc> g(self);
    QMetaObject::invokeMethod(self, [g, c, idx]() {
        if (g) emit g->iceCandidateReady(c, idx, QString());
    }, Qt::QueuedConnection);
}

// GstWebRTCICEConnectionState → the strings CallManager expects.
static const char *iceConnStateName(GstWebRTCICEConnectionState st)
{
    switch (st) {
        case GST_WEBRTC_ICE_CONNECTION_STATE_NEW:          return "new";
        case GST_WEBRTC_ICE_CONNECTION_STATE_CHECKING:     return "checking";
        case GST_WEBRTC_ICE_CONNECTION_STATE_CONNECTED:    return "connected";
        case GST_WEBRTC_ICE_CONNECTION_STATE_COMPLETED:    return "completed";
        case GST_WEBRTC_ICE_CONNECTION_STATE_FAILED:       return "failed";
        case GST_WEBRTC_ICE_CONNECTION_STATE_DISCONNECTED: return "disconnected";
        case GST_WEBRTC_ICE_CONNECTION_STATE_CLOSED:       return "closed";
        default: break;
    }
    return "new";
}

QString SubscribeWebrtcSrc::iceStateName() const
{
    const int st = m_lastIceConnState.load(std::memory_order_relaxed);
    return st < 0 ? QStringLiteral("none")
                  : QString::fromLatin1(iceConnStateName(static_cast<GstWebRTCICEConnectionState>(st)));
}

qint64 SubscribeWebrtcSrc::offerAgeMs() const
{
    const qint64 t = m_offerDeliveredMs.load(std::memory_order_relaxed);
    return t == 0 ? -1 : QDateTime::currentMSecsSinceEpoch() - t;
}

// webrtcbin's ICE connection state changed (or queried once on bind).
// Maps GstWebRTCICEConnectionState → the strings CallManager expects and
// emits iceStateChanged so the call can leave "Connecting" / go Active.
void SubscribeWebrtcSrc::onWebrtcbinIceConnState(GstElement *webrtcbin,
                                                 GParamSpec *, gpointer ud)
{
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    if (!self || !webrtcbin) return;
    GstWebRTCICEConnectionState st = GST_WEBRTC_ICE_CONNECTION_STATE_NEW;
    g_object_get(webrtcbin, "ice-connection-state", &st, nullptr);
    if ((int)st == self->m_lastIceConnState) return;   // de-dup notify spam
    self->m_lastIceConnState = (int)st;
    QString state = QString::fromLatin1(iceConnStateName(st));
    qInfo() << "SubscribeWebrtcSrc: webrtcbin ICE connection state ->" << state;
    // The moment ICE is connected, send a keyframe request upstream so
    // webrtcsrc emits an RTCP PLI to the MCU. Janus forwards it to the
    // publisher; the publisher's encoder generates a fresh I-frame. This
    // recovers from any bootstrap-time packet loss (first ~RTT of RTP
    // arrives before the receive jitter buffer / DTLS / ICE checks have
    // fully settled) that would otherwise leave the decoder in concealment
    // until the publisher's next periodic keyframe — the field-reported
    // "caller-side always sees the callee choppy" pattern.
    qint64 keyframeAtUs = 0;   // stamped into the loss throttle on the main thread, below
    if (st == GST_WEBRTC_ICE_CONNECTION_STATE_CONNECTED ||
        st == GST_WEBRTC_ICE_CONNECTION_STATE_COMPLETED) {
        if (self->m_pipeline) {
            GstStructure *ks = gst_structure_new("GstForceKeyUnit",
                "all-headers", G_TYPE_BOOLEAN, FALSE, nullptr);
            GstEvent *kev = gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM, ks);
            gst_element_send_event(self->m_pipeline, kev);
            keyframeAtUs = g_get_monotonic_time();
            qInfo() << "SubscribeWebrtcSrc: requested PLI on ICE-connected";
        }
    }
    QPointer<SubscribeWebrtcSrc> g(self);
    QMetaObject::invokeMethod(self, [g, state, keyframeAtUs]() {
        if (!g) return;
        // The loss throttle (onDepayEvent) counts the request above too, so the first loss of
        // the stream does not ask again right after it. Stamped here, not on webrtcbin's
        // thread where it was sent, because start() replaces m_lossPli on the main thread.
        if (keyframeAtUs) g->noteKeyframeRequested(keyframeAtUs);
        emit g->iceStateChanged(state);
        // Keyframe-stall watchdog (main thread). The single PLI above can be lost
        // in the same bootstrap window as the IDR; if no frame decodes within a
        // few seconds the tile stays frozen on "Starting a screen share…" /
        // concealment. Re-request a keyframe every 2.5 s, up to 5×, until the
        // first frame arrives (m_decodedAnyFrame flips on the streaming thread).
        const bool connected = (state == QLatin1String("connected")
                                || state == QLatin1String("completed"));
        if (!connected || g->m_decodedAnyFrame.load(std::memory_order_relaxed))
            return;
        if (!g->m_keyframeWatchdog) {
            g->m_keyframeWatchdog = new QTimer(g);
            g->m_keyframeWatchdog->setInterval(2500);
            QObject::connect(g->m_keyframeWatchdog, &QTimer::timeout, g, [g]() {
                if (!g || !g->m_keyframeWatchdog) return;
                if (g->m_decodedAnyFrame.load(std::memory_order_relaxed)
                    || g->m_keyframePliRetriesLeft <= 0 || !g->m_pipeline) {
                    g->m_keyframeWatchdog->stop();
                    return;
                }
                --g->m_keyframePliRetriesLeft;
                GstStructure *ks = gst_structure_new(
                    "GstForceKeyUnit", "all-headers", G_TYPE_BOOLEAN, FALSE, nullptr);
                gst_element_send_event(g->m_pipeline,
                    gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM, ks));
                g->noteKeyframeRequested(g_get_monotonic_time());   // the loss throttle counts it too
                qInfo() << "SubscribeWebrtcSrc: keyframe-watchdog re-requested PLI,"
                        << g->m_keyframePliRetriesLeft << "retries left";
            });
        }
        g->m_keyframePliRetriesLeft = 5;
        g->m_keyframeWatchdog->start();

        // D1 — arm the PERSISTENT decode-liveness watchdog (once). Unlike the
        // bootstrap watchdog above it never disarms on the first frame: it nudges
        // a keyframe whenever the decoder starts CONCEALING (frames keep arriving
        // but content is frozen → distinct-fps collapses) or the inter-frame gap
        // blows out, recovering a mid-call freeze before the ~12 s full rebuild.
        if (!g->m_livenessWatchdog) {
            g->m_livenessWatchdog = new QTimer(g);
            g->m_livenessWatchdog->setInterval(2000);
            QObject::connect(g->m_livenessWatchdog, &QTimer::timeout, g, [g]() {
                if (!g || !g->m_pipeline) return;
                if (!g->m_decodedAnyFrame.load(std::memory_order_relaxed)) {
                    g->m_livenessBadTicks = 0; return;   // bootstrap watchdog owns pre-first-frame
                }
                if (g->m_livenessPliCooldown > 0) --g->m_livenessPliCooldown;
                const int fps  = g->m_rxFps.load(std::memory_order_relaxed);
                const int dist = g->m_rxDistinctFps.load(std::memory_order_relaxed);
                // CONCEALMENT only: frames keep arriving (fps>=3) but content is
                // frozen (distinct<=1) — a fresh keyframe can recover that. A merely
                // LOW framerate is NOT a receive stall a PLI fixes (and a forced
                // keyframe only burdens an already bandwidth-starved sender), so we
                // do NOT trigger on the inter-frame gap. A muted/idle peer sends no
                // frames (fps<3) so it is naturally excluded.
                const bool concealing = (fps >= 3 && dist <= 1);
                if (!concealing) { g->m_livenessBadTicks = 0; return; }
                if (++g->m_livenessBadTicks < 3) return;        // ~6 s of concealment before the first PLI
                if (g->m_livenessPliCooldown > 0) return;       // rate-limit: ~12 s between forced keyframes
                g->m_livenessBadTicks = 0;
                g->m_livenessPliCooldown = 6;                   // 6 ticks × 2 s
                gst_element_send_event(g->m_pipeline, gst_event_new_custom(
                    GST_EVENT_CUSTOM_UPSTREAM,
                    gst_structure_new("GstForceKeyUnit", "all-headers", G_TYPE_BOOLEAN, FALSE, nullptr)));
                g->noteKeyframeRequested(g_get_monotonic_time());   // the loss throttle counts it too
                qInfo() << "SubscribeWebrtcSrc: liveness watchdog -> PLI (concealing feed)";
            });
            g->m_livenessWatchdog->start();
        }
    }, Qt::QueuedConnection);
}

// webrtcsrc produced the LOCAL answer — forward to spreed.
gboolean SubscribeWebrtcSrc::sigSendSdp(GObject *, const gchar *,
                                        GstWebRTCSessionDescription *desc,
                                        gpointer ud)
{
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    if (!self || !desc || !desc->sdp) return TRUE;
    gchar *txt = gst_sdp_message_as_text(desc->sdp);
    QString sdp = QString::fromUtf8(txt ? txt : "");
    g_free(txt);
    qDebug() << "SubscribeWebrtcSrc: local answer ready (" << sdp.size() << "B)";
    logSdpKeys("ANSWER", sdp);
    QPointer<SubscribeWebrtcSrc> g(self);
    QMetaObject::invokeMethod(self, [g, sdp]() {
        if (g) emit g->localAnswerReady(sdp);
    }, Qt::QueuedConnection);
    return TRUE;
}

// webrtcsrc produced a LOCAL ICE candidate — forward to spreed.
gboolean SubscribeWebrtcSrc::sigSendIce(GObject *, const gchar *,
                                        const gchar *candidate, guint mlineIndex,
                                        const gchar *mid, gpointer ud)
{
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    if (!self) return TRUE;
    if (self->m_webrtcbin) {  // webrtcbin path owns local ICE; avoid dupes
        qDebug() << "SubscribeWebrtcSrc: sigSendIce (ignored — webrtcbin path)";
        return TRUE;
    }
    qDebug() << "SubscribeWebrtcSrc: sigSendIce LOCAL candidate mline"
             << mlineIndex << QString::fromUtf8(candidate ? candidate : "").left(50);
    QString c = QString::fromUtf8(candidate ? candidate : "");
    QString m = QString::fromUtf8(mid ? mid : "");
    int idx = (int)mlineIndex;
    QPointer<SubscribeWebrtcSrc> g(self);
    QMetaObject::invokeMethod(self, [g, c, idx, m]() {
        if (g) emit g->iceCandidateReady(c, idx, m);
    }, Qt::QueuedConnection);
    return TRUE;
}

void SubscribeWebrtcSrc::onPadAdded(GstElement *, GstPad *pad, gpointer ud)
{
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    // 0.52.17 — the Qt main thread is tearing this subscriber down; do NOT build or
    // attach a new appsink into a pipeline that cleanup() is already NULLing (m_pipeline
    // is about to go null on a worker), and do not re-point m_videoAppsink mid-teardown.
    if (self->m_shuttingDown.load()) return;
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) caps = gst_pad_query_caps(pad, nullptr);
    if (!caps) return;
    const GstStructure *s = gst_caps_get_structure(caps, 0);
    const gchar *name = gst_structure_get_name(s);
    const bool isVideo = name && g_str_has_prefix(name, "video");
    const bool isAudio = name && g_str_has_prefix(name, "audio");
    gst_caps_unref(caps);

    if (isVideo && !self->m_videoAppsink) {
        GstElement *conv = gst_element_factory_make("videoconvert", nullptr);
        GstElement *sink = gst_element_factory_make("appsink", nullptr);
        if (!conv || !sink) { if (conv) gst_object_unref(conv); if (sink) gst_object_unref(sink); return; }
        GstCaps *sc = gst_caps_from_string("video/x-raw,format=BGRx");
        g_object_set(sink, "emit-signals", TRUE, "caps", sc,
                     "drop", TRUE, "max-buffers", 1, "sync", FALSE, nullptr);
        gst_caps_unref(sc);
        g_signal_connect(sink, "new-sample",
                         G_CALLBACK(&SubscribeWebrtcSrc::onVideoNewSample), self);
        // 0.52.17 — attach into the pipeline AND publish our own appsink ref ATOMICALLY
        // under the lock, re-checking m_shuttingDown + snapshotting m_pipeline. cleanup()
        // (Qt main thread) sets the flag and nulls m_pipeline + snapshots m_videoAppsink
        // under the SAME lock, so this either runs fully first (cleanup then frees what
        // we attached + drops our ref) or it sees teardown and bails — closing BOTH the
        // gst_bin_add_many(GST_BIN(null)) crash AND the orphaned-appsink-ref leak. Our
        // ref (mirrors m_farAppsrcExt) keeps the appsink alive across cleanup's
        // disconnect (the 0.52.16 hangup UAF). gst_bin_add_many sinks the floating ref,
        // so gst_object_ref is a genuine SECOND reference.
        bool attached = false;
        {
            std::lock_guard<std::mutex> lk(self->m_videoSinkMutex);
            if (!self->m_shuttingDown.load() && self->m_pipeline) {
                self->m_videoConvert = conv;
                gst_bin_add_many(GST_BIN(self->m_pipeline), conv, sink, nullptr);
                self->m_videoAppsink = static_cast<GstElement*>(gst_object_ref(sink));
                attached = true;
            }
        }
        if (!attached) {   // teardown won the race — never attached; free what we made
            gst_object_unref(conv);
            gst_object_unref(sink);
            return;
        }
        gst_element_link(conv, sink);
        gst_element_sync_state_with_parent(conv);
        gst_element_sync_state_with_parent(sink);
        GstPad *cs = gst_element_get_static_pad(conv, "sink");
        gst_pad_link(pad, cs);
        gst_object_unref(cs);
        qInfo() << "SubscribeWebrtcSrc: video pad linked (decoded)";
    } else if (isAudio) {
        // 0.52.4 — audio playout ALWAYS uses a per-subscriber wasapi2sink (built
        // below). The 0.51.x "single-clock AEC" design sent ALL remote playout
        // THROUGH the publisher's shared far-end mixer + one wasapi2sink, so any
        // hiccup in that mixer (latency wedge, NOT_NEGOTIATED, sink stall) silenced
        // the WHOLE call while the VU meter — tapped upstream — still moved. That
        // shipped twice as "no audio at all" (0.52.2; and 0.52.3 even after the
        // appsrc-latency fix cleared the wedge — the mixer reconciled yet stayed
        // silent). Audibility must NEVER be hostage to the AEC tail. So play out
        // directly per-subscriber and leave echo cancellation non-load-bearing:
        // the publisher's far-end tail still exists but is fed only its silent
        // keepalive, so AEC at the speaker is effectively off for now (use
        // headphones to avoid echo) until a SAFE reference TAP is re-added off this
        // per-sub chain. m_aecPlayoutSink / onAecPlayoutSample are now unused.
        GstElement *conv = gst_element_factory_make("audioconvert", nullptr);
        GstElement *res  = gst_element_factory_make("audioresample", nullptr);
        GstElement *sink = gst_element_factory_make("wasapi2sink", nullptr);
        // Counts this sink's resync warnings ([AUDSINK], reportPlaybackDiscont); diagnosis only.
        if (sink) talq::attachAudioSinkDiscontCounter(sink);
        if (!sink) sink = gst_element_factory_make("autoaudiosink", nullptr);
        if (!conv || !res || !sink) {
            if (conv) gst_object_unref(conv); if (res) gst_object_unref(res);
            if (sink) gst_object_unref(sink); return;
        }
        // Playback chain (proven): conv → res → [level] → [volume] → wasapi2sink.
        // The `level` element measures the decoded remote audio and posts peak
        // messages on the bus → this peer's VU meter in the call UI (the remote
        // mic indicator). It sits AFTER res / BEFORE the volume and the sink, so
        // it measures what this peer sends, which is what is played out unless
        // the peer's playback is muted; it is purely a passthrough on the audio.
        // If the element can't be created we fall back to the original direct
        // chain (meter stays still, but playback is never affected).
        GstElement *lvl = gst_element_factory_make("level", nullptr);
        if (lvl)
            g_object_set(lvl, "post-messages", TRUE,
                         "interval", (guint64)100000000, nullptr);
        // Mutes this peer's playback on demand (setPlaybackMuted: another device of our own
        // account). AFTER `level`, so the meter and the RX audio peak line still show what a
        // muted peer sends. Without the element the chain plays as before; the peer just
        // cannot be muted.
        GstElement *vol = gst_element_factory_make("volume", nullptr);
        if (!vol)
            qWarning() << "SubscribeWebrtcSrc: no volume element -- this peer's playback cannot be muted";
        // 0.52.17 — attach into the pipeline under the lock, re-checking m_shuttingDown
        // + snapshotting m_pipeline so a concurrent hangup teardown (cleanup nulls
        // m_pipeline under the SAME lock) can't make gst_bin_add_many see a null bin
        // (crash). Same guard as the video pad above, and the sink ref is published the
        // same way (m_audioSinks, for setAudioOutputDevice); on a lost race we just free
        // the elements we created.
        bool attached = false;
        std::shared_ptr<AudioOutputCell> outputCell;
        {
            std::lock_guard<std::mutex> lk(self->m_videoSinkMutex);
            if (!self->m_shuttingDown.load() && self->m_pipeline) {
                // In chain order, skipping the optional level/volume that could not be made.
                GstElement *chain[] = {conv, res, lvl, vol, sink};
                GstElement *prev = nullptr;
                for (GstElement *e : chain) {
                    if (!e) continue;
                    gst_bin_add(GST_BIN(self->m_pipeline), e);
                    if (prev) gst_element_link(prev, e);
                    prev = e;
                }
                self->m_audioSinks.push_back(static_cast<GstElement*>(gst_object_ref(sink)));
                // Read under the lock setPlaybackMuted writes it under, so a mute set while
                // this pad attaches is never lost.
                if (vol) {
                    g_object_set(vol, "mute", self->m_playbackMuted ? TRUE : FALSE, nullptr);
                    self->m_audioVolumes.push_back(static_cast<GstElement*>(gst_object_ref(vol)));
                }
                // Once the lock is released cleanup() can run and the subscriber be
                // deleted: it does not wait for this streaming thread. So the cell is
                // copied here, and nothing below touches `self` again.
                outputCell = self->m_audioOutput;
                attached = true;
            }
        }
        if (!attached) {   // teardown won the race — free the elements we made
            gst_object_unref(conv); gst_object_unref(res); gst_object_unref(sink);
            if (lvl) gst_object_unref(lvl);
            if (vol) gst_object_unref(vol);
            return;
        }
        // The output endpoint, set before the sink opens. Done AFTER publishing the sink
        // above and reading the wanted id at this moment, so a setAudioOutputDevice racing
        // this pad either reaches the sink itself or has already stored the id read here.
        applyAudioOutput(*outputCell, sink);
        if (lvl) gst_element_sync_state_with_parent(lvl);
        if (vol) gst_element_sync_state_with_parent(vol);
        gst_element_sync_state_with_parent(conv);
        gst_element_sync_state_with_parent(res);
        gst_element_sync_state_with_parent(sink);

        // Link the decoded audio pad into the playback chain (conv → res →
        // [level] → [volume] → wasapi2sink, built above). The AEC far-end reference is fed
        // separately by the single-pipeline path (setFarEndAppsrc →
        // onAecPlayoutSample) when echo cancellation is on; there is no
        // per-subscriber tap any more.
        GstPad *headSink = gst_element_get_static_pad(conv, "sink");
        gst_pad_link(pad, headSink);
        gst_object_unref(headSink);
        qInfo() << "SubscribeWebrtcSrc: audio pad linked (decoded)";
    }
}

GstFlowReturn SubscribeWebrtcSrc::onVideoNewSample(GstAppSink *sink, gpointer ud)
{
    auto *self = static_cast<SubscribeWebrtcSrc*>(ud);
    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;
    self->m_decodedAnyFrame.store(true, std::memory_order_relaxed);  // frame decoded -> keyframe watchdog can stop

    // --- RX video-rate probe (#111) — streaming thread only ---
    // Counts decoded frames actually delivered by webrtcsrc and the mean
    // gap between their buffer PTS. This is the decisive measurement for
    // "is the sender even producing 30 fps": fps≈1 & ptsΔ≈1000 ms ⇒ the
    // peer encodes ~1 fps (bytes can still look healthy — few huge frames);
    // fps≈1 & ptsΔ≈33 ms ⇒ frames are dropped on this receive leg.
    {
        const qint64 nowUs = (qint64)g_get_monotonic_time();
        if (self->m_rxWinStartUs == 0) self->m_rxWinStartUs = nowUs;
        if (GstBuffer *buf = gst_sample_get_buffer(sample)) {
            const quint64 pts = GST_BUFFER_PTS(buf);
            if (pts != GST_CLOCK_TIME_NONE) {
                if (self->m_rxLastPtsNs && pts > self->m_rxLastPtsNs)
                    self->m_rxDtSumNs += (pts - self->m_rxLastPtsNs);
                self->m_rxLastPtsNs = pts;
            }
            // Sparse FNV-1a fingerprint of the decoded frame. A decoder
            // concealing a lost reference repeats the previous picture
            // byte-for-byte, so an identical fingerprint ⇒ not a new
            // frame. ~256 strided samples: O(1), no full-buffer scan.
            GstMapInfo map;
            if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
                quint64 h = 1469598103934665603ull;
                const gsize stride = map.size > 256 ? map.size / 256 : 1;
                for (gsize i = 0; i < map.size; i += stride)
                    h = (h ^ map.data[i]) * 1099511628211ull;
                h ^= (quint64)map.size;
                if (h != self->m_rxLastHash) ++self->m_rxDistinct;
                self->m_rxLastHash = h;
                gst_buffer_unmap(buf, &map);
            }
        }
        ++self->m_rxFrames;
        const qint64 elapsedUs = nowUs - self->m_rxWinStartUs;
        if (elapsedUs >= 1000000) {
            const int n   = self->m_rxFrames;
            const int fps = (int)((qint64)n * 1000000 / elapsedUs);
            const int dst = (int)((qint64)self->m_rxDistinct * 1000000 / elapsedUs);
            const int gap = n > 1
                ? (int)(self->m_rxDtSumNs / (quint64)(n - 1) / 1000000ull)
                : 0;
            self->m_rxFps.store(fps, std::memory_order_relaxed);
            self->m_rxPtsGapMs.store(gap, std::memory_order_relaxed);
            self->m_rxDistinctFps.store(dst, std::memory_order_relaxed);
            // Decoded frame resolution (from the sample caps) — surfaces the
            // active simulcast substream the SFU is forwarding to us, for the
            // call-screen resolution bullet and for debugging selectStream.
            int rw = 0, rh = 0;
            if (GstCaps *caps = gst_sample_get_caps(sample)) {
                if (GstStructure *st = gst_caps_get_structure(caps, 0)) {
                    gst_structure_get_int(st, "width", &rw);
                    gst_structure_get_int(st, "height", &rh);
                }
            }
            if (rw > 0 && rh > 0) {
                self->m_rxWidth.store(rw, std::memory_order_relaxed);
                self->m_rxHeight.store(rh, std::memory_order_relaxed);
            }
            qInfo().nospace() << "SubscribeWebrtcSrc["
                              << self->m_remoteSessionId.left(8)
                              << "]: RX video " << fps << " fps (" << dst
                              << " distinct), " << rw << "x" << rh
                              << ", mean ptsΔ " << gap << " ms ("
                              << n << " frames / " << (elapsedUs / 1000)
                              << " ms)";
            self->m_rxWinStartUs = nowUs;
            self->m_rxFrames     = 0;
            self->m_rxDistinct   = 0;
            self->m_rxDtSumNs    = 0;
        }
    }

    // Bounded hand-off — see FrameHandoff.h. Posting every decoded frame with a
    // bare QueuedConnection has no backpressure, and a main thread that falls
    // behind then accumulates one full GstSample per frame (~3 MB at 1080p)
    // until the process dies. That killed a WeakIgpu box mid-call: software
    // decode of an incoming 1080p screen share, RSS 55 MB -> 2 GB, GLib OOM
    // abort. Dropping a stale frame is the correct trade — the newest frame is
    // the only one worth painting.
    if (!self->m_videoHandoff.tryAcquire()) {
        gst_sample_unref(sample);
        const long long d = self->m_videoHandoff.dropped();
        if (talq::FrameHandoffGate::isLogWorthy(d))
            qWarning().nospace() << "SubscribeWebrtcSrc["
                                 << self->m_remoteSessionId.left(8)
                                 << "]: main thread behind — dropped " << d
                                 << " remote frame(s) to bound memory";
        return GST_FLOW_OK;
    }
    QPointer<SubscribeWebrtcSrc> g(self);
    talq::leak::subPosted.fetch_add(1, std::memory_order_relaxed);
    QMetaObject::invokeMethod(self, [g, sample]() {
        if (g) {
            if (g->m_videoProvider) g->m_videoProvider->feedFrame(sample);
            // Release only while the object is alive; if it was destroyed the
            // gate died with it and there is nothing to unblock.
            g->m_videoHandoff.release();
        }
        gst_sample_unref(sample);
        talq::leak::subDelivered.fetch_add(1, std::memory_order_relaxed);
    }, Qt::QueuedConnection);
    return GST_FLOW_OK;
}

void SubscribeWebrtcSrc::onVideoSample(GstSample *) {}
