#include "core/SubscribePipeline.h"
#include "core/MediaProxy.h"
#include "core/RtcpVideoFirst.h"
#include "core/TurnList.h"
#include <QDebug>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QStringList>
#include <QUrl>
#include <map>
#include <thread>

// Points `sink` at the endpoint `cell` currently wants (empty = an explicit NULL, the
// system default; leaving the property alone would keep the old endpoint). Same as the
// helper in SubscribeWebrtcSrc.cpp: the set blocks until wasapi2's I/O thread acknowledges
// it, so it never runs on the Qt main thread, and it applies the id wanted when it RUNS,
// one set at a time, so pool tasks running out of order still end on the newest pick.
static void applyAudioOutput(SubscribePipeline::AudioOutputCell &cell, GstElement *sink)
{
    std::lock_guard<std::mutex> one(cell.applyMx);
    QByteArray id;
    {
        std::lock_guard<std::mutex> lk(cell.wantedMx);
        id = cell.wanted;
    }
    g_object_set(sink, "device", id.isEmpty() ? nullptr : id.constData(), nullptr);
}

static bool isWasapi2Sink(GstElement *e)
{
    GstElementFactory *f = gst_element_get_factory(e);
    return f && g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)), "wasapi2sink") == 0;
}

using RxCellPtr = std::shared_ptr<SubscribePipeline::RxCell>;

// Video at the jitterbuffer's input: counts the packets that fill a gap. The jitterbuffer's own
// count of successful retransmissions knows only packets of an RTX stream, and there is none here:
// it stayed 0 whatever the server resent.
static GstPadProbeReturn onVideoPacket(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    auto &cell = **static_cast<RxCellPtr *>(user);
    guint8 b[2];
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf || gst_buffer_extract(buf, 2, b, 2) != 2) return GST_PAD_PROBE_OK;
    const guint16 seq = GST_READ_UINT16_BE(b);
    const int newest = cell.newest.load(std::memory_order_relaxed);
    if (newest >= 0 && qint16(seq - guint16(newest)) <= 0) {
        cell.filled.fetch_add(1, std::memory_order_relaxed);
        return GST_PAD_PROBE_OK;
    }
    cell.newest.store(seq, std::memory_order_relaxed);
    return GST_PAD_PROBE_OK;
}

// TEST ONLY (#247): TALQ_TEST_RX_DROP_PCT=N loses about N % of the first-time RTP packets as they come
// from the network, still encrypted. Not behind the decryption, where the camera's test drops: without
// an RTX stream the server resends the same encrypted packet, and SRTP throws away one it has had.
struct TestSeen { std::map<guint32, guint16> newest; guint count = 0; };   // newest: per SSRC
static bool testLoses(TestSeen *seen, GstBuffer *buf)
{
    guint8 b[12];
    if (!buf || gst_buffer_extract(buf, 0, b, 12) != 12) return false;
    if ((b[0] >> 6) != 2 || (b[1] >= 192 && b[1] <= 223)) return false;   // STUN, DTLS, RTCP
    const guint16 seq = GST_READ_UINT16_BE(b + 2);
    const auto [at, fresh] = seen->newest.try_emplace(GST_READ_UINT32_BE(b + 8), seq);
    if (!fresh && qint16(seq - at->second) <= 0) return false;   // a resend
    at->second = seq;
    static const int pct = qBound(1, qEnvironmentVariableIntValue("TALQ_TEST_RX_DROP_PCT"), 50);
    return seen->count++ % guint(100 / pct) == 0;
}
static GstPadProbeReturn testNetworkLoss(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    auto *seen = static_cast<TestSeen *>(user);
    if (!(info->type & GST_PAD_PROBE_TYPE_BUFFER_LIST))
        return testLoses(seen, GST_PAD_PROBE_INFO_BUFFER(info)) ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
    GstBufferList *list = gst_buffer_list_make_writable(GST_PAD_PROBE_INFO_BUFFER_LIST(info));
    info->data = list;
    for (guint i = 0; i < gst_buffer_list_length(list);) {
        if (testLoses(seen, gst_buffer_list_get(list, i))) gst_buffer_list_remove(list, i, 1);
        else ++i;
    }
    return gst_buffer_list_length(list) ? GST_PAD_PROBE_OK : GST_PAD_PROBE_DROP;
}

static void addTestNetworkLoss(GstBin *, GstBin *, GstElement *el, gpointer)
{
    GstElementFactory *f = gst_element_get_factory(el);
    if (!f || g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)), "nicesrc") != 0) return;
    if (GstPad *src = gst_element_get_static_pad(el, "src")) {
        gst_pad_add_probe(src, GstPadProbeType(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST), testNetworkLoss, new TestSeen,
                          [](gpointer p) { delete static_cast<TestSeen *>(p); });
        gst_object_unref(src);
        qInfo() << "SubscribePipeline: TEST losing" << qgetenv("TALQ_TEST_RX_DROP_PCT") << "% of the received packets";
    }
}

// rtpbin "new-jitterbuffer", on the streaming thread that saw a stream's first packet. As the camera
// receiver does it (onNewJitterbuffer in SubscribeWebrtcSrc.cpp): requests off for a stream the
// server offered no NACK for, and for the video the RTCP that makes the server resend at all.
static void onNewJitterbuffer(GstElement *, GstElement *jb, guint session, guint ssrc, gpointer user)
{
    const RxCellPtr &cell = *static_cast<RxCellPtr *>(user);
    if (!jb) return;
    std::string kind;
    talq::NackVerdict verdict;
    {
        std::lock_guard<std::mutex> lk(cell->mx);
        verdict = talq::nackVerdictFor(cell->offer, ssrc, &kind);
    }
    if (verdict == talq::NackVerdict::Off)
        g_object_set(jb, "do-retransmission", FALSE, nullptr);
    qInfo().nospace() << cell->who.constData() << ": jitterbuffer for ssrc " << ssrc << " ("
                      << (kind.empty() ? "not in the offer" : kind.c_str()) << ")";
    if (kind != "video") return;
    talq::rtcpvideo::install(jb, session, ssrc, cell->who);
    cell->newest.store(-1, std::memory_order_relaxed);
    if (GstPad *sink = gst_element_get_static_pad(jb, "sink")) {
        gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER, onVideoPacket, new RxCellPtr(cell),
                          [](gpointer p) { delete static_cast<RxCellPtr *>(p); });
        gst_object_unref(sink);
    }
}

SubscribePipeline::SubscribePipeline(const QString &remoteSessionId, QObject *parent)
    : QObject(parent)
    , m_remoteSessionId(remoteSessionId)
{
    m_videoProvider = new VideoFrameProvider(this);
}

SubscribePipeline::~SubscribePipeline()
{
    stop();
}

bool SubscribePipeline::start(const QString &stunServer, const QList<TurnServer> &turnServers,
                              const QString &audioOutputDeviceId)
{
    if (m_running) return false;
    {
        std::lock_guard<std::mutex> lk(m_audioOutput->wantedMx);
        m_audioOutput->wanted = audioOutputDeviceId.toUtf8();
    }

    m_pipeline = gst_pipeline_new(nullptr);
    m_webrtcbin = gst_element_factory_make("webrtcbin", nullptr);

    if (!m_pipeline || !m_webrtcbin) {
        emit error("Failed to create subscribe pipeline elements");
        cleanup();
        return false;
    }

    if (!stunServer.isEmpty()) {
        // Nextcloud returns "stun:host:port" but GStreamer needs "stun://host:port"
        QString gstStun = stunServer;
        if (gstStun.startsWith("stun:") && !gstStun.startsWith("stun://"))
            gstStun = "stun://" + gstStun.mid(5);
        qDebug() << "SubscribePipeline: STUN server:" << gstStun;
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
            qDebug() << "SubscribePipeline: media HTTP proxy:"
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
        qDebug() << "SubscribePipeline: adding TURN relay" << turnList.logUris.at(i);
        gboolean ret = FALSE;
        g_signal_emit_by_name(m_webrtcbin, "add-turn-server", turnList.uris.at(i).constData(), &ret);
        if (!ret)
            qWarning() << "SubscribePipeline: webrtcbin rejected TURN relay" << turnList.logUris.at(i);
    }

    gst_bin_add(GST_BIN(m_pipeline), m_webrtcbin);

    // 1.2.2 -- ask for lost packets again. webrtcbin keeps rtcp-fb "nack" in its answer only when
    // the transceiver's do-nack is TRUE, and copies that same flag into its jitterbuffer's
    // do-retransmission (gstwebrtcbin.c 1.28, the answer's caps and on_rtpbin_new_jitterbuffer).
    // Nothing set it here, so this receiver never re-requested a lost packet: the answer carried
    // only "nack pli", and a screen share that lost one packet showed the damage until the next
    // keyframe (field, 2026-12-10). The camera subscriber's webrtcsrc sets do-nack on every
    // transceiver. RTX stays stripped from the offer (stripReceiveRtxFec), so a resend comes as the
    // original packet. The media server does that only with the RTCP that onNewJitterbuffer below
    // sets up (#247); the [SCREENRX] line shows it (asked=, filled=).
    g_signal_connect(m_webrtcbin, "on-new-transceiver",
                     G_CALLBACK(+[](GstElement *, GObject *trans, gpointer) {
                         g_object_set(trans, "do-nack", TRUE, nullptr);
                         qInfo() << "SubscribePipeline: transceiver do-nack=true (lost packets are re-requested)";
                     }), this);

    // The camera's 400 ms, and its override (0 = webrtcbin's own 200 ms): in 200 ms fewer than half of
    // the resends arrived in time (bot calls with 10 % loss: about 35 of 55 packets stayed lost, now 15 to 25).
    const int waitMs = qEnvironmentVariableIsSet("TALQ_RX_LATENCY_MS")
        ? qBound(0, qEnvironmentVariableIntValue("TALQ_RX_LATENCY_MS"), 2000) : 400;
    if (waitMs > 0) g_object_set(m_webrtcbin, "latency", guint(waitMs), nullptr);

    if (qEnvironmentVariableIntValue("TALQ_TEST_RX_DROP_PCT") > 0)
        g_signal_connect(m_pipeline, "deep-element-added", G_CALLBACK(addTestNetworkLoss), nullptr);
    m_rx = std::make_shared<RxCell>();
    m_rx->who = "SubscribePipeline[" + m_remoteSessionId.left(12).toUtf8() + "]";
    m_rxPrevFilled = 0;
    if (GstElement *rtpbin = gst_bin_get_by_name(GST_BIN(m_webrtcbin), "rtpbin")) {
        g_signal_connect_data(rtpbin, "new-jitterbuffer", G_CALLBACK(onNewJitterbuffer),
                              new RxCellPtr(m_rx), [](gpointer p, GClosure *) { delete static_cast<RxCellPtr *>(p); },
                              GConnectFlags(0));
        gst_object_unref(rtpbin);
    } else {
        qWarning() << "SubscribePipeline: no rtpbin inside webrtcbin; lost screen packets will not be resent";
    }

    // No negotiation-needed (we don't create offers)
    g_signal_connect(m_webrtcbin, "on-ice-candidate",
                     G_CALLBACK(onIceCandidate), this);
    g_signal_connect(m_webrtcbin, "pad-added",
                     G_CALLBACK(onPadAdded), this);
    g_signal_connect(m_webrtcbin, "notify::ice-connection-state",
                     G_CALLBACK(onIceStateChanged), this);
    g_signal_connect(m_webrtcbin, "notify::ice-gathering-state",
                     G_CALLBACK(onIceGatheringStateChanged), this);
    g_signal_connect(m_webrtcbin, "on-data-channel",
                     G_CALLBACK(onDataChannel), this);

    // Bus watch — track ID for cleanup
    GstBus *bus = gst_element_get_bus(m_pipeline);
    m_busWatchId = gst_bus_add_watch(bus, [](GstBus *, GstMessage *msg, gpointer) -> gboolean {
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
            GError *err = nullptr; gchar *dbg = nullptr;
            gst_message_parse_error(msg, &err, &dbg);
            const gchar *srcName = GST_MESSAGE_SRC(msg)
                ? GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)) : "?";
            qWarning().nospace() << "SubscribePipeline ERROR from " << srcName
                << " [" << (err ? g_quark_to_string(err->domain) : "?")
                << ":" << (err ? err->code : -1) << "] "
                << (err ? err->message : "?") << " | " << (dbg ? dbg : "");
            g_clear_error(&err); g_free(dbg);
        }
        return TRUE;
    }, nullptr);
    gst_object_unref(bus);

    // #199 -- keyframe requests on packet loss, as the camera receiver makes them (see
    // createVideoChain for why the screen needs them). Hooked BEFORE PLAYING so the depayloader
    // decodebin plugs later is seen. A fresh cell per pipeline: cleanup() stopped the last one.
    // The same switch as the camera's: TALQ_NO_LOSS_PLI non-zero turns it off for an A/B.
    m_lossPli = std::make_shared<talq::LossPliCell>();
    m_lossPli->tag = m_remoteSessionId.left(12).toUtf8();
    m_lossPli->logPrefix = QByteArrayLiteral("[SCREENRX] peer=");
    m_lossPli->owner = QByteArrayLiteral("SubscribePipeline");
    m_rxPrevLossPli = 0;
    m_lossPliOn = qEnvironmentVariableIntValue("TALQ_NO_LOSS_PLI") == 0;
    if (m_lossPliOn)
        m_deepAddedId = talq::losspli::watchVideoDepayloaders(m_pipeline, m_lossPli);
    else
        qInfo() << "SubscribePipeline: TALQ_NO_LOSS_PLI is non-zero; no screen keyframe requests on packet loss";

    GstStateChangeReturn ret = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        emit error("Failed to start subscribe pipeline");
        cleanup();
        return false;
    }

    m_running = true;
    qDebug() << "SubscribePipeline: started (receive-only) for" << m_remoteSessionId.left(20);
    return true;
}

void SubscribePipeline::stop()
{
    if (!m_running) return;
    cleanup();
    m_running = false;
    qDebug() << "SubscribePipeline: stopped";
}

bool SubscribePipeline::setAudioOutputDevice(const QString &deviceId)
{
    {
        std::lock_guard<std::mutex> lk(m_audioOutput->wantedMx);
        m_audioOutput->wanted = deviceId.toUtf8();
    }
    // createAudioChain publishes its sink before applying the cell, so a chain built after
    // this snapshot reads the id stored above.
    GstElement *sink = nullptr;
    {
        std::lock_guard<std::mutex> lk(m_audioSinkMutex);
        if (m_audioSink) sink = static_cast<GstElement *>(gst_object_ref(m_audioSink));
    }
    if (!sink) return false;
    const bool live = isWasapi2Sink(sink);
    if (live) {
        // Off the Qt thread; the task holds its own refs on the sink and the cell.
        gst_element_call_async(sink,
            [](GstElement *el, gpointer user) {
                applyAudioOutput(**static_cast<std::shared_ptr<AudioOutputCell> *>(user), el);
            },
            new std::shared_ptr<AudioOutputCell>(m_audioOutput),
            [](gpointer user) { delete static_cast<std::shared_ptr<AudioOutputCell> *>(user); });
    } else {
        qWarning() << "SubscribePipeline: audio sink" << GST_OBJECT_NAME(sink)
                   << "cannot change device while playing; it stays on its current output";
    }
    gst_object_unref(sink);
    return live;
}

void SubscribePipeline::cleanup()
{
    qDebug() << "SubscribePipeline::cleanup() — begin, pipeline=" << (void*)m_pipeline;
    m_lossPli->stopped.store(true);   // first: a late loss event or depayloader add then does nothing
    if (m_lossTickTimer) { m_lossTickTimer->stop(); delete m_lossTickTimer; m_lossTickTimer = nullptr; }
    if (m_pipeline && m_deepAddedId) g_signal_handler_disconnect(m_pipeline, m_deepAddedId);
    m_deepAddedId = 0;
    if (m_busWatchId > 0) {
        g_source_remove(m_busWatchId);
        m_busWatchId = 0;
    }
    if (m_pliTimer) { m_pliTimer->stop(); delete m_pliTimer; m_pliTimer = nullptr; }
    if (m_rxStatsTimer) { m_rxStatsTimer->stop(); delete m_rxStatsTimer; m_rxStatsTimer = nullptr; }
    if (m_videoAppsink)
        g_signal_handlers_disconnect_by_data(m_videoAppsink, this);
    if (m_webrtcbin)
        g_signal_handlers_disconnect_by_data(m_webrtcbin, this);
    if (m_pipeline) {
        qDebug() << "SubscribePipeline::cleanup() — setting NULL state";
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        qDebug() << "SubscribePipeline::cleanup() — unrefing pipeline";
        gst_object_unref(m_pipeline);
        m_pipeline = nullptr;
        qDebug() << "SubscribePipeline::cleanup() — pipeline freed";
    }
    m_webrtcbin = nullptr;
    {
        // The pipeline is NULL by now, so no streaming thread can publish a sink after this.
        std::lock_guard<std::mutex> lk(m_audioSinkMutex);
        if (m_audioSink) { gst_object_unref(m_audioSink); m_audioSink = nullptr; }
    }
    m_videoAppsink = nullptr;
    m_videoConvert = nullptr;
    m_videoDecode = nullptr;
    m_audioChainCreated = false;
    m_remoteDescSet = false;
    m_pendingCandidates.clear();
}

// Janus VideoRoom offers the subscriber stream with RTX (a=ssrc-group:FID
// + an rtx rtpmap) and sometimes red/ulpfec. webrtcbin 1.28 cannot wire up
// those receive transceivers (try_match_transceiver_with_fec_decoder
// fails), leaving an internal transportreceivebin queue unlinked → fatal
// not-linked(-1) + a buffer-storm that freezes the app and times the call
// out. Janus explicitly supports the subscriber shaping the offer SDP, so
// we strip RTX/RED/ULPFEC and negotiate a plain H264 receive (the same
// shape as the audio path, which works). Lost packets are still resent, as
// the original packets (onNewJitterbuffer).
static QString stripReceiveRtxFec(const QString &sdp)
{
    const QStringList lines = sdp.split(QRegularExpression("\r\n|\n"));
    // RTP payload numbers are only unique WITHIN an m= section, so the
    // strip must be scoped to the video section — keying on PT number
    // across the whole SDP would corrupt audio when an audio PT happens
    // to equal a video rtx/red/ulpfec PT.
    QSet<QString> dropPts;        // rtx/red/ulpfec PTs (video section only)
    QSet<QString> rtxSsrcs;       // secondary (rtx) SSRCs from video FID groups
    QRegularExpression rtpmapRx(
        "^a=rtpmap:(\\d+)\\s+(rtx|red|ulpfec)/", QRegularExpression::CaseInsensitiveOption);
    bool inVideo = false;
    for (const QString &ln : lines) {
        if (ln.startsWith("m=")) { inVideo = ln.startsWith("m=video "); continue; }
        if (!inVideo) continue;
        auto m = rtpmapRx.match(ln);
        if (m.hasMatch()) { dropPts.insert(m.captured(1)); continue; }
        if (ln.startsWith("a=ssrc-group:FID")) {
            const QStringList t = ln.section(':', 1).split(' ', Qt::SkipEmptyParts);
            // tokens: "FID", <primary>, <rtx...> — everything past the
            // primary is a retransmission SSRC we will not receive.
            for (int i = 2; i < t.size(); ++i) rtxSsrcs.insert(t[i]);
        }
    }
    if (dropPts.isEmpty() && rtxSsrcs.isEmpty()) return sdp;  // nothing to do

    QStringList out;
    out.reserve(lines.size());
    QRegularExpression ptAttrRx("^a=(rtpmap|fmtp|rtcp-fb):(\\d+)\\b");
    inVideo = false;
    int videoFmtCount = -1;  // formats kept on the rewritten m=video line
    for (const QString &ln : lines) {
        if (ln.startsWith("m=")) {
            inVideo = ln.startsWith("m=video ");
            if (inVideo) {
                // m=video <port> <proto> <fmt>...  — drop rtx/fec PTs;
                // indices 0-2 (m=video, port, proto) always survive.
                const QStringList t = ln.split(' ', Qt::SkipEmptyParts);
                QStringList kept;
                for (int i = 0; i < t.size(); ++i)
                    if (i < 3 || !dropPts.contains(t[i])) kept << t[i];
                videoFmtCount = kept.size() - 3;
                out << kept.join(' ');
                continue;
            }
        }
        if (inVideo) {
            if (ln.startsWith("a=ssrc-group:FID")) continue;
            auto pm = ptAttrRx.match(ln);
            if (pm.hasMatch() && dropPts.contains(pm.captured(2))) continue;
            if (ln.startsWith("a=ssrc:")) {
                const QString id = ln.mid(7).section(' ', 0, 0);
                if (rtxSsrcs.contains(id)) continue;
            }
        }
        out << ln;
    }
    if (videoFmtCount < 1) {
        // Stripping would leave m=video with no codec — never emit that;
        // fall back to the original and let webrtcbin fail loudly instead.
        qWarning() << "SubscribePipeline: RTX/FEC strip would empty m=video "
                      "— keeping original offer";
        return sdp;
    }
    qDebug().nospace() << "SubscribePipeline: stripped RTX/FEC from offer (pts="
                       << QStringList(dropPts.values()).join(',') << " rtxSsrcs="
                       << QStringList(rtxSsrcs.values()).join(',') << ")";
    return out.join("\r\n");
}

void SubscribePipeline::setRemoteOffer(const QString &sdpIn)
{
    if (!m_webrtcbin) return;

    const QString sdp = stripReceiveRtxFec(sdpIn);
    {
        std::lock_guard<std::mutex> lk(m_rx->mx);
        m_rx->offer = talq::parseOfferNack(sdp.toStdString());
    }
    qDebug() << "SubscribePipeline::setRemoteOffer — parsing SDP...";
    QByteArray sdpUtf8 = sdp.toUtf8();
    GstSDPMessage *sdpMsg;
    gst_sdp_message_new(&sdpMsg);
    if (gst_sdp_message_parse_buffer((const guint8 *)sdpUtf8.constData(),
                                     sdpUtf8.size(), sdpMsg) != GST_SDP_OK) {
        gst_sdp_message_free(sdpMsg);
        qWarning() << "SubscribePipeline: failed to parse remote offer SDP";
        emit error("Could not negotiate the incoming video stream "
                   "(bad session description). Try rejoining the call.");
        return;
    }

    qDebug() << "SubscribePipeline::setRemoteOffer — creating session description...";
    GstWebRTCSessionDescription *desc = gst_webrtc_session_description_new(
        GST_WEBRTC_SDP_TYPE_OFFER, sdpMsg);

    qDebug() << "SubscribePipeline::setRemoteOffer — setting remote description on webrtcbin...";
    g_signal_emit_by_name(m_webrtcbin, "set-remote-description", desc, nullptr);
    qDebug() << "SubscribePipeline::setRemoteOffer — remote description set OK";
    gst_webrtc_session_description_free(desc);

    m_remoteDescSet = true;
    qDebug() << "SubscribePipeline: remote offer SDP:\n" << sdp.left(2000);
    qDebug() << "SubscribePipeline: set remote offer, flushing" << m_pendingCandidates.size() << "queued candidates";
    for (const auto &c : m_pendingCandidates)
        g_signal_emit_by_name(m_webrtcbin, "add-ice-candidate", c.first, c.second.toUtf8().constData());
    m_pendingCandidates.clear();

    qDebug() << "SubscribePipeline: creating answer...";
    GstPromise *answerPromise = gst_promise_new_with_change_func(
        onAnswerCreated, this, nullptr);
    g_signal_emit_by_name(m_webrtcbin, "create-answer", nullptr, answerPromise);
}

void SubscribePipeline::addIceCandidate(const QString &candidate, int sdpMLineIndex, const QString &sdpMid)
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

// --- GStreamer callbacks (marshalled to Qt thread) ---

void SubscribePipeline::onIceCandidate(GstElement *, guint mlineIndex, gchar *candidate, gpointer userData)
{
    auto *self = static_cast<SubscribePipeline *>(userData);
    QString c = QString::fromUtf8(candidate);
    int ml = static_cast<int>(mlineIndex);
    QPointer<SubscribePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, c, ml]() {
        if (!guard) return;
        emit guard->iceCandidateReady(c, ml, QString("0"));
    }, Qt::QueuedConnection);
}

void SubscribePipeline::onPadAdded(GstElement *, GstPad *pad, gpointer userData)
{
    auto *self = static_cast<SubscribePipeline *>(userData);

    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) caps = gst_pad_query_caps(pad, nullptr);
    if (!caps) return;

    GstStructure *s = gst_caps_get_structure(caps, 0);
    const gchar *media = gst_structure_get_string(s, "media");
    const gchar *encoding = gst_structure_get_string(s, "encoding-name");

    {
        gchar *capsStr = gst_caps_to_string(caps);
        qDebug() << "SubscribePipeline: pad added, media=" << media
                 << "encoding=" << encoding << "caps=" << capsStr;
        g_free(capsStr);
    }

    bool isAudio = (media && g_strcmp0(media, "audio") == 0)
                || (encoding && g_ascii_strcasecmp(encoding, "OPUS") == 0);
    bool isVideo = (media && g_strcmp0(media, "video") == 0)
                || (encoding && (g_ascii_strcasecmp(encoding, "VP8") == 0
                              || g_ascii_strcasecmp(encoding, "H264") == 0));

    // Copy encoding string before unreffing caps (encoding points into caps memory)
    QByteArray encodingCopy = encoding ? QByteArray(encoding) : QByteArray();
    gst_caps_unref(caps);

    if (!isAudio && !isVideo) {
        qDebug() << "SubscribePipeline: skipping unknown pad type";
        return;
    }

    // Link pads synchronously on the GStreamer thread — deferring to the Qt
    // thread causes a race where data arrives before the pad is linked,
    // producing "not-linked" errors that kill audio.
    if (isAudio && !self->m_audioChainCreated) {
        self->createAudioChain(pad);
        self->m_audioChainCreated = true;
    } else if (isVideo && !self->m_videoAppsink) {
        self->createVideoChain(pad, encodingCopy.constData());
    }
}

void SubscribePipeline::createAudioChain(GstPad *pad)
{
    GstElement *depay = gst_element_factory_make("rtpopusdepay", nullptr);
    GstElement *dec = gst_element_factory_make("opusdec", nullptr);
    GstElement *convert = gst_element_factory_make("audioconvert", nullptr);
    GstElement *resample = gst_element_factory_make("audioresample", nullptr);

    // Try WASAPI2 sink first (best Windows audio), then wasapisink, then autoaudiosink
    // The wasapi2sink's device is applied once the sink is published (below), so a
    // setAudioOutputDevice racing this chain cannot be lost; the older sinks keep their
    // build-time set (they cannot switch live anyway).
    QByteArray deviceId;
    {
        std::lock_guard<std::mutex> lk(m_audioOutput->wantedMx);
        deviceId = m_audioOutput->wanted;
    }
    GstElement *sink = nullptr;
    sink = gst_element_factory_make("wasapi2sink", nullptr);
    if (sink)
        qDebug() << "SubscribePipeline: audio sink: wasapi2sink";
    if (!sink) {
        sink = gst_element_factory_make("wasapisink", nullptr);
        if (sink) {
            qDebug() << "SubscribePipeline: audio sink: wasapisink";
            g_object_set(sink, "low-latency", FALSE, nullptr);
            if (!deviceId.isEmpty())
                g_object_set(sink, "device", deviceId.constData(), nullptr);
        }
    }
    if (!sink) {
        sink = gst_element_factory_make("directsoundsink", nullptr);
        if (sink) {
            qDebug() << "SubscribePipeline: audio sink: directsoundsink";
            if (!deviceId.isEmpty())
                g_object_set(sink, "device", deviceId.constData(), nullptr);
        }
    }
    if (!sink) {
        sink = gst_element_factory_make("autoaudiosink", nullptr);
        if (sink) qDebug() << "SubscribePipeline: audio sink: autoaudiosink";
    }

    if (!depay || !dec || !convert || !resample || !sink) {
        qWarning() << "SubscribePipeline: failed to create audio receive chain";
        if (depay) gst_object_unref(depay);
        if (dec) gst_object_unref(dec);
        if (convert) gst_object_unref(convert);
        if (resample) gst_object_unref(resample);
        if (sink) gst_object_unref(sink);
        return;
    }

    // 0.41.0-beta — receive-side loudness chain (mirror PeerPipeline).
    // audiodynamic compressor + volume + rglimiter between opusdec and
    // the sink; matches the usual call-app / libwebrtc AudioProcessing playout.
    QSettings audSettings("TalQ", "TalQ");
    audSettings.beginGroup("Audio");
    const double playbackGain = qBound(0.0,
        audSettings.value("playbackGain", 1.8).toDouble(), 4.0);
    audSettings.endGroup();
    GstElement *dyn   = gst_element_factory_make("audiodynamic", nullptr);
    GstElement *gain  = gst_element_factory_make("volume",       nullptr);
    GstElement *limit = gst_element_factory_make("rglimiter",    nullptr);
    if (dyn) {
        gst_util_set_object_arg(G_OBJECT(dyn), "mode",            "compressor");
        gst_util_set_object_arg(G_OBJECT(dyn), "characteristics", "soft-knee");
        g_object_set(dyn, "threshold", 0.25, "ratio", 0.4, nullptr);
    }
    if (gain) g_object_set(gain, "volume", playbackGain, nullptr);

    const bool haveLoudness = (dyn && gain && limit);
    if (haveLoudness) {
        gst_bin_add_many(GST_BIN(m_pipeline), depay, dec, convert, resample,
                         dyn, gain, limit, sink, nullptr);
        gst_element_link_many(depay, dec, dyn, gain, limit,
                              convert, resample, sink, nullptr);
    } else {
        if (dyn)   gst_object_unref(dyn);
        if (gain)  gst_object_unref(gain);
        if (limit) gst_object_unref(limit);
        gst_bin_add_many(GST_BIN(m_pipeline), depay, dec, convert, resample, sink, nullptr);
        gst_element_link_many(depay, dec, convert, resample, sink, nullptr);
    }
    {
        std::lock_guard<std::mutex> lk(m_audioSinkMutex);
        if (m_audioSink) gst_object_unref(m_audioSink);
        m_audioSink = static_cast<GstElement *>(gst_object_ref(sink));
    }
    if (isWasapi2Sink(sink))
        applyAudioOutput(*m_audioOutput, sink);   // after publishing: reads the newest id
    gst_element_sync_state_with_parent(depay);
    gst_element_sync_state_with_parent(dec);
    if (haveLoudness) {
        gst_element_sync_state_with_parent(dyn);
        gst_element_sync_state_with_parent(gain);
        gst_element_sync_state_with_parent(limit);
    }
    gst_element_sync_state_with_parent(convert);
    gst_element_sync_state_with_parent(resample);
    gst_element_sync_state_with_parent(sink);

    GstPad *sinkPad = gst_element_get_static_pad(depay, "sink");
    GstPadLinkReturn ret = gst_pad_link(pad, sinkPad);
    gst_object_unref(sinkPad);

    if (ret != GST_PAD_LINK_OK)
        qWarning() << "SubscribePipeline: audio receive pad link failed:" << ret;
    else
        qDebug() << "SubscribePipeline: audio receive chain linked successfully";
}

void SubscribePipeline::createVideoChain(GstPad *pad, const gchar *encoding)
{
    qDebug() << "SubscribePipeline: creating video chain for" << encoding;

    // Canonical webrtcbin receive pattern, verbatim from the official
    // gstwebrtc-demos webrtc-recvonly-h264.c: link the webrtcbin src pad
    // straight into decodebin. decodebin autoplugs the RTP depayloader +
    // parser + best-ranked (hardware) decoder and negotiates caps, and is
    // the path that handles H264 + RTX + in-band SPS/PPS uniformly. The
    // two hand-built chains (rtph264depay→decoder, then
    // rtph264depay→h264parse→decodebin) both hit not-negotiated(-4); the
    // working audio path is manual too, so the defect is the manual H264
    // depay specifically — decodebin from the RTP pad is the documented fix.
    const bool isVP8 = encoding && g_ascii_strcasecmp(encoding, "VP8") == 0;
    m_videoCodec   = isVP8 ? QStringLiteral("VP8") : QStringLiteral("H264");
    m_videoDecoder = QStringLiteral("auto");  // decodebin selects at runtime

    GstElement *decode  = gst_element_factory_make("decodebin", nullptr);
    GstElement *convert = gst_element_factory_make("videoconvert", nullptr);
    GstElement *appsink = gst_element_factory_make("appsink", nullptr);

    if (!decode || !convert || !appsink) {
        qWarning() << "SubscribePipeline: failed to create video elements";
        for (GstElement *e : { decode, convert, appsink })
            if (e) gst_object_unref(e);
        return;
    }

    GstCaps *sinkCaps = gst_caps_from_string("video/x-raw,format=BGRx");
    g_object_set(appsink,
        "emit-signals", TRUE,
        "caps", sinkCaps,
        "drop", TRUE,
        "max-buffers", 1,
        nullptr);
    gst_caps_unref(sinkCaps);

    g_signal_connect(appsink, "new-sample",
        G_CALLBACK(onNewVideoSample), this);
    m_videoAppsink = appsink;
    m_videoConvert = convert;
    m_videoDecode  = decode;  // pipeline-owned; PLI sent on its sink pad

    gst_bin_add_many(GST_BIN(m_pipeline), decode, convert, appsink, nullptr);

    // decodebin exposes its decoded video pad asynchronously → onDecodebinPad
    g_signal_connect(decode, "pad-added", G_CALLBACK(onDecodebinPad), this);
    gst_element_link(convert, appsink);

    gst_element_sync_state_with_parent(decode);
    gst_element_sync_state_with_parent(convert);
    gst_element_sync_state_with_parent(appsink);

    GstPad *dbSink = gst_element_get_static_pad(decode, "sink");
    GstPadLinkReturn ret = gst_pad_link(pad, dbSink);
    gst_object_unref(dbSink);  // not retained; PLI re-fetches it per call

    if (ret != GST_PAD_LINK_OK) {
        qWarning() << "SubscribePipeline: webrtcbin pad -> decodebin link failed:" << ret;
        return;
    }
    qDebug() << "SubscribePipeline: webrtcbin video pad -> decodebin linked";

    // Keyframe requests for SFU late-join: GstForceKeyUnit pushed UPSTREAM
    // on decodebin's sink pad (peer of the webrtcbin src pad) → webrtcbin
    // emits RTCP PLI. The pad is fetched fresh each call (no raw pad kept
    // across the GStreamer/Qt thread boundary); m_videoDecode is a
    // pipeline-owned element pointer like m_videoConvert.
    // #199 -- keyframe requests on packet loss. Until now this chain asked for a keyframe only on
    // the fixed timer below (at once, 0.5, 1.5 and 3 s, then every 5 s). The camera receiver asks
    // on every packet it lost. With RTX stripped from this offer (stripReceiveRtxFec) a lost
    // packet is repaired only if a NACK brings the original back in time, and the decoder
    // decodebin picks here is usually d3d11h264dec, which paints a damaged picture as garbage
    // rather than freezing it: on 2026-12-10 a share showed garbage after loss until the next
    // keyframe.
    //
    // The code is the camera receiver's, not a copy (LossKeyframeRequest.h; the rules are
    // written above onDepayEvent in SubscribeWebrtcSrc.cpp): 1.5-8 s apart with back-off, at
    // least 1.5 s per remote peer, paused while the loss is continuous, and asked again from a
    // 2 s tick (created below) while no whole keyframe has come through since the last loss.
    // Its lines read "[SCREENRX] peer=<id>: lost packet seq N -> keyframe request #M, next one
    // no sooner than ...", one per request, so the throttle is also the log's rate limit.
    //
    // The pad: the RTP depayloader's SINK pad (rtph264depay or rtpvp8depay, which decodebin
    // plugs from the RTP caps), found by "deep-element-added" on the pipeline (start()). Read in
    // the GStreamer 1.28 sources, not yet seen on the wire for this chain: webrtcbin runs rtpbin
    // with do-lost=TRUE, so each receive jitterbuffer pushes a "GstRTPPacketLost" custom event
    // downstream for every packet it gives up on (after any NACK); rtpptdemux forwards it on the
    // payload's pad, out of webrtcbin's src pad and into decodebin, whose typefind passes it on to
    // the depayloader. That pad and not webrtcbin's src pad, because (1) it is the pad the camera
    // receiver probes, so the shared code is used as it stands; (2) an upstream GstForceKeyUnit
    // pushed from a sink pad travels the way rtph264depay's own keyframe request does (rtpptdemux
    // adds the payload, rtpssrcdemux the SSRC, rtpsession sends the RTCP PLI); from a src pad
    // gst_pad_push_event refuses an upstream event; (3) the depayloader's src pad next to it is
    // where the keyframes that came through whole are seen, which the follow-up needs.
    //
    // The timer requests here are kept as a backstop and tell the shared cell about themselves.
    // The startup cascade holds a loss request back for its throttle gap (its keyframe is on the
    // way). The repeating 5 s one does NOT: the gap is at least 1500 ms x the remote peers and
    // backs off to 8 s, so with 4 peers (6 s) a stamp every 5 s would keep the loss path shut for
    // good, and with 3 (4.5 s) open only half a second in five. It still counts as a request for
    // the follow-up's distance and the sender-period learning (which a 5 s request stream keeps
    // from ever learning a period: every keyframe gap then holds a request of ours). So in a
    // call with several peers the follow-up tick rarely asks: the 5 s request usually comes first.
    const std::shared_ptr<talq::LossPliCell> lossCell = m_lossPli;
    auto sendPLI = [this, lossCell](bool holdLossRequests) {
        if (!m_pipeline) return;
        // 0.52.9 — the keyframe request (GstForceKeyUnit, an UPSTREAM event) MUST
        // travel sink→src to reach webrtcbin's rtpsession, which is what actually
        // emits the RTCP PLI on the wire. The OLD code sent it via
        // gst_pad_send_event() on decodebin's SINK pad — but gstpad.c gates events
        // by direction: a SINK pad + UPSTREAM event hits the "wrong_direction"
        // path → g_warning("…sending custom-upstream event in wrong direction") +
        // gst_event_unref + return FALSE. The event was DESTROYED at the pad
        // boundary, so NO PLI ever reached the wire: the 5s PLI loop was a pure
        // no-op and the receiver froze on a stale frame, "recovering" only when a
        // periodic GOP IDR (~every 4s, gop=120) happened to roll around — the
        // ~20s-to-one-frame freeze seen on rapid screen-share switches.
        // gst_element_send_event() on the PIPELINE routes the upstream event to
        // the sink elements and walks it up to webrtcbin — exactly what the camera
        // subscriber (SubscribeWebrtcSrc) and PublishPipeline already do.
        // all-headers=FALSE makes it a PLI: Janus drops a subscriber's FIR unheard (see the
        // keyframe notes in SubscribeWebrtcSrc.cpp).
        const gboolean ok = gst_element_send_event(m_pipeline,
            gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM,
                gst_structure_new("GstForceKeyUnit",
                    "all-headers", G_TYPE_BOOLEAN, FALSE, nullptr)));
        qInfo().nospace() << "SubscribePipeline: screen PLI -> "
                          << (ok ? "ACCEPTED (RTCP keyframe requested)"
                                 : "REJECTED (no element handled it)");
        if (ok)
            talq::losspli::noteKeyframeRequested(*lossCell, g_get_monotonic_time(), holdLossRequests);
    };
    sendPLI(true);
    QPointer<SubscribePipeline> guard(this);
    QMetaObject::invokeMethod(this, [guard, sendPLI, lossCell]() {
        if (!guard) return;
        auto *self = guard.data();
        auto cascadePLI = [sendPLI]() { sendPLI(true); };
        QTimer::singleShot(500, self, cascadePLI);
        QTimer::singleShot(1500, self, cascadePLI);
        QTimer::singleShot(3000, self, cascadePLI);
        self->m_pliTimer = new QTimer(self);
        self->m_pliTimer->setInterval(5000);
        QObject::connect(self->m_pliTimer, &QTimer::timeout, self, [sendPLI]() { sendPLI(false); });
        self->m_pliTimer->start();
        // The loss path's follow-up (see #199 above): main thread, every 2 s, touches only the cell.
        // Not for a cell cleanup() already stopped: this call is queued and can land after it.
        if (self->m_lossPliOn && !self->m_lossTickTimer && !lossCell->stopped.load()) {
            self->m_lossTickTimer = new QTimer(self);
            self->m_lossTickTimer->setInterval(2000);
            QObject::connect(self->m_lossTickTimer, &QTimer::timeout, self,
                             [lossCell]() { talq::losspli::followUpLoss(*lossCell); });
            self->m_lossTickTimer->start();
        }
        if (!self->m_rxStatsTimer) {
            self->m_rxStatsTimer = new QTimer(self);
            // TALQ_RX_STATS_MS shortens it for a test, as for the camera.
            self->m_rxStatsTimer->setInterval(qEnvironmentVariableIsSet("TALQ_RX_STATS_MS")
                ? qBound(500, qEnvironmentVariableIntValue("TALQ_RX_STATS_MS"), 60000) : 10000);
            QObject::connect(self->m_rxStatsTimer, &QTimer::timeout, self,
                             &SubscribePipeline::logRxStats);
            self->m_rxStatsTimer->start();
        }
    }, Qt::QueuedConnection);
}

// [SCREENRX] every 10 s: the screen stream's rtpjitterbuffer totals (webrtcbin does not name it,
// so it is found by factory name), as deltas since the last line: packets pushed on, packets it
// gave up on as lost, resends it asked for (one packet can be asked for several times), and the
// packets that filled a gap (onVideoPacket).
void SubscribePipeline::logRxStats()
{
    if (!m_webrtcbin || !GST_IS_BIN(m_webrtcbin)) return;
    quint64 pushed = 0, lost = 0, rtx = 0;
    bool found = false;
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
                GstStructure *st = nullptr;
                g_object_get(el, "stats", &st, nullptr);
                if (st) {
                    guint64 p = 0, l = 0, r = 0;
                    gst_structure_get_uint64(st, "num-pushed", &p);
                    gst_structure_get_uint64(st, "num-lost", &l);
                    gst_structure_get_uint64(st, "rtx-count", &r);
                    gst_structure_free(st);
                    pushed += p; lost += l; rtx += r;
                    found = true;
                }
            }
            g_value_reset(&v);
            break;
        }
        case GST_ITERATOR_RESYNC:
            gst_iterator_resync(it);
            pushed = lost = rtx = 0;
            found = false;
            break;
        default:
            done = true;
            break;
        }
    }
    g_value_unset(&v);
    gst_iterator_free(it);
    if (!found) return;
    auto d = [](quint64 now, quint64 &prev) { const quint64 x = now - qMin(now, prev); prev = now; return x; };
    const quint64 dPushed = d(pushed, m_rxPrevPushed), dLost = d(lost, m_rxPrevLost);
    const quint64 dRtx = d(rtx, m_rxPrevRtx);
    const quint64 filled = m_rx->filled.load(std::memory_order_relaxed), dFilled = d(filled, m_rxPrevFilled);
    // lossPli: keyframe requests the loss path sent (#199), skipped: held back while the loss
    // was continuous. The 5 s timer's requests are not in it.
    const quint64 lossPli = m_lossPli->plis.load(std::memory_order_relaxed);
    const quint64 dLossPli = d(lossPli, m_rxPrevLossPli);
    qInfo().nospace() << "[SCREENRX] peer=" << m_remoteSessionId.left(12) << " pushed=" << pushed
                      << "(+" << dPushed << ") lost=" << lost << "(+" << dLost << ") asked=" << rtx
                      << "(+" << dRtx << ") filled=" << filled << "(+" << dFilled << ")"
                      << " lossPli=" << lossPli << "(+" << dLossPli << ") skipped="
                      << m_lossPli->skipped.load(std::memory_order_relaxed);
}

void SubscribePipeline::requestKeyframe()
{
    // 0.52.15 — on-demand RTCP PLI. The CallManager screen-sub startup-grace branch
    // calls this to hurry the first keyframe on a re-offer WITHOUT a rebuild (the
    // rebuild-thrash that left a re-shared screen stuck on "Starting"). Same
    // mechanism as the build-time sendPLI cascade above: a GstForceKeyUnit UPSTREAM
    // event via gst_element_send_event() on the PIPELINE (NOT gst_pad_send_event on
    // a sink pad — that hits the wrong-direction gate and is destroyed; see sendPLI).
    if (!m_pipeline) return;
    const gboolean ok = gst_element_send_event(m_pipeline,
        gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM,
            gst_structure_new("GstForceKeyUnit",
                "all-headers", G_TYPE_BOOLEAN, FALSE, nullptr)));
    qInfo().nospace() << "SubscribePipeline: screen PLI (on-demand) -> "
                      << (ok ? "ACCEPTED (RTCP keyframe requested)"
                             : "REJECTED (no element handled it)");
    // A loss right after this request does not ask again (#199, see createVideoChain).
    if (ok)
        talq::losspli::noteKeyframeRequested(*m_lossPli, g_get_monotonic_time());
}

void SubscribePipeline::onDecodebinPad(GstElement *, GstPad *pad, gpointer userData)
{
    auto *self = static_cast<SubscribePipeline *>(userData);
    if (!self->m_videoConvert) return;
    // decodebin only ever produces the one decoded video stream here
    // (it is fed a single video-only RTP branch). Link its raw pad to
    // videoconvert; ignore a second call if already linked.
    GstPad *sink = gst_element_get_static_pad(self->m_videoConvert, "sink");
    if (!sink) return;
    if (!gst_pad_is_linked(sink)) {
        GstPadLinkReturn r = gst_pad_link(pad, sink);
        if (r == GST_PAD_LINK_OK)
            qDebug() << "SubscribePipeline: decodebin -> videoconvert linked";
        else
            qWarning() << "SubscribePipeline: decodebin -> convert link failed:" << r;
    }
    gst_object_unref(sink);
}

GstFlowReturn SubscribePipeline::onNewVideoSample(GstAppSink *sink, gpointer userData)
{
    auto *self = static_cast<SubscribePipeline *>(userData);
    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;

    // Bounded hand-off — see FrameHandoff.h. A bare QueuedConnection has no
    // backpressure: a main thread that falls behind accumulates one full
    // GstSample per frame (~3 MB at 1080p) until the process dies on a GLib
    // OOM abort. This is the INCOMING SCREEN SHARE — the stream that actually
    // killed the WeakIgpu box in the 2026-07-27 field report (software
    // avdec_h264 of a 1080p share, RSS 55 MB -> 2 GB). 0.62.1 gated the camera
    // paths and missed this one. Dropping a stale frame is the correct trade:
    // only the newest frame is worth painting.
    if (!self->m_videoHandoff.tryAcquire()) {
        gst_sample_unref(sample);
        const long long d = self->m_videoHandoff.dropped();
        if (talq::FrameHandoffGate::isLogWorthy(d))
            qWarning().nospace() << "SubscribePipeline["
                                 << self->m_remoteSessionId.left(8)
                                 << "]: main thread behind — dropped " << d
                                 << " screen frame(s) to bound memory";
        return GST_FLOW_OK;
    }

    QPointer<SubscribePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, sample]() {
        if (guard) {
            if (guard->m_videoProvider)
                guard->m_videoProvider->feedFrame(sample);
            // Release only while the object is alive; if it was destroyed the
            // gate died with it and there is nothing to unblock.
            guard->m_videoHandoff.release();
        }
        gst_sample_unref(sample);
    }, Qt::QueuedConnection);

    return GST_FLOW_OK;
}

void SubscribePipeline::onAnswerCreated(GstPromise *promise, gpointer userData)
{
    auto *self = static_cast<SubscribePipeline *>(userData);

    const GstStructure *reply = gst_promise_get_reply(promise);
    GstWebRTCSessionDescription *answer = nullptr;
    gst_structure_get(reply, "answer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &answer, nullptr);

    if (!answer) {
        qWarning() << "SubscribePipeline: failed to create answer";
        gst_promise_unref(promise);
        return;
    }

    if (!self->m_webrtcbin) {
        gst_webrtc_session_description_free(answer);
        gst_promise_unref(promise);
        return;
    }
    g_signal_emit_by_name(self->m_webrtcbin, "set-local-description", answer, nullptr);

    gchar *sdpText = gst_sdp_message_as_text(answer->sdp);
    QString sdp = QString::fromUtf8(sdpText);
    g_free(sdpText);
    gst_webrtc_session_description_free(answer);
    gst_promise_unref(promise);

    qDebug() << "SubscribePipeline: answer SDP:\n" << sdp.left(2000);
    qDebug() << "SubscribePipeline: answer created, SDP length=" << sdp.length();
    QPointer<SubscribePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, sdp]() {
        if (!guard) return;
        emit guard->localAnswerReady(sdp);
    }, Qt::QueuedConnection);
}

void SubscribePipeline::onIceStateChanged(GObject *obj, GParamSpec *, gpointer userData)
{
    auto *self = static_cast<SubscribePipeline *>(userData);
    GstWebRTCICEConnectionState state;
    g_object_get(obj, "ice-connection-state", &state, nullptr);
    const char *names[] = {"new", "checking", "connected", "completed", "failed", "disconnected", "closed"};
    int idx = static_cast<int>(state);
    QString stateName = (idx < 7) ? names[idx] : "unknown";
    QPointer<SubscribePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard, stateName]() {
        if (!guard) return;
        qDebug() << "SubscribePipeline: ICE ->" << stateName;
        emit guard->iceStateChanged(stateName);
    }, Qt::QueuedConnection);
}

void SubscribePipeline::onIceGatheringStateChanged(GObject *obj, GParamSpec *, gpointer userData)
{
    auto *self = static_cast<SubscribePipeline *>(userData);
    GstWebRTCICEGatheringState state;
    g_object_get(obj, "ice-gathering-state", &state, nullptr);
    if (state != GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE) return;
    QPointer<SubscribePipeline> guard(self);
    QMetaObject::invokeMethod(self, [guard]() {
        if (!guard) return;
        qDebug() << "SubscribePipeline: ICE gathering complete";
        emit guard->iceGatheringComplete();
    }, Qt::QueuedConnection);
}

void SubscribePipeline::onDataChannel(GstElement *, GstWebRTCDataChannel *channel, gpointer userData)
{
    auto *self = static_cast<SubscribePipeline *>(userData);
    qDebug() << "SubscribePipeline: incoming data channel";
    g_signal_connect(channel, "on-message-string",
                     G_CALLBACK(onDataChannelMessage), self);
}

void SubscribePipeline::onDataChannelMessage(GstWebRTCDataChannel *, gchar *str, gpointer userData)
{
    auto *self = static_cast<SubscribePipeline *>(userData);
    QByteArray raw(str);
    QJsonDocument doc = QJsonDocument::fromJson(raw);
    if (doc.isNull()) return;

    QJsonObject obj = doc.object();
    QString type = obj.value("type").toString();
    if (type.isEmpty()) return;

    QPointer<SubscribePipeline> guard(self);
    if (type == "talq.client") {
        const QString client = obj.value("client").toString();
        const QString version = obj.value("version").toString();
        QMetaObject::invokeMethod(self, [guard, client, version]() {
            if (!guard) return;
            qDebug() << "SubscribePipeline: peer client" << client << version;
            emit guard->peerClientInfo(client, version);
        }, Qt::QueuedConnection);
        return;
    }

    QMetaObject::invokeMethod(self, [guard, type]() {
        if (!guard) return;
        qDebug() << "SubscribePipeline: DC message:" << type;
        emit guard->mediaStateReceived(type);
    }, Qt::QueuedConnection);
}
