#pragma once

#include <gst/gst.h>
#include <gst/webrtc/webrtc.h>
#include <optional>
#include <cstdint>
#include <mutex>
#include <QString>

namespace talq::webrtcStats {

// The fixture replies use guint for remote counters and guint64 for local RTP counters.
// Keep absence distinct from a measured zero in the diagnostic log.
using Count = std::optional<std::uint64_t>;
using SignedCount = std::optional<std::int64_t>;
using Real = std::optional<double>;

inline Count count(const GstStructure *s, const char *name)
{
    const GValue *v = s ? gst_structure_get_value(s, name) : nullptr;
    if (!v) return {};
    if (G_VALUE_HOLDS_UINT64(v)) return g_value_get_uint64(v);
    if (G_VALUE_HOLDS_UINT(v)) return g_value_get_uint(v);
    return {};
}

inline SignedCount signedCount(const GstStructure *s, const char *name)
{
    const GValue *v = s ? gst_structure_get_value(s, name) : nullptr;
    if (!v) return {};
    if (G_VALUE_HOLDS_INT64(v)) return g_value_get_int64(v);
    if (G_VALUE_HOLDS_INT(v)) return g_value_get_int(v);
    return {};
}

inline Real real(const GstStructure *s, const char *name)
{
    double value = 0;
    if (s && gst_structure_get_double(s, name, &value)) return value;
    return {};
}

inline const GstStructure *child(const GstStructure *s, const char *name)
{
    const GValue *v = s ? gst_structure_get_value(s, name) : nullptr;
    return v && GST_VALUE_HOLDS_STRUCTURE(v) ? gst_value_get_structure(v) : nullptr;
}

struct Stream {
    Count bytes;
    Count packets;
    SignedCount lost;
    Real jitterSec;
    Count nack;
    Count pli;
};

struct Report {
    Stream txAudio, remoteAudio, rxAudio, rxVideo, senderAudio, senderVideo;
    Count twccBitrateSent, twccBitrateRecv, twccPacketsSent, twccPacketsRecv;
    Real twccLossPct, remoteFractionLost, remoteRttSec;
};

struct Shared {
    std::mutex mx;
    Report report;
};

inline QString show(Count v) { return v ? QString::number(*v) : QStringLiteral("n/a"); }
inline QString show(SignedCount v) { return v ? QString::number(*v) : QStringLiteral("n/a"); }
inline QString show(Real v) { return v ? QString::number(*v, 'f', 1) : QStringLiteral("n/a"); }
inline QString delta(Count now, Count before) {
    return now && before && *now >= *before ? QString::number(*now - *before) : QStringLiteral("n/a");
}
inline QString delta(SignedCount now, SignedCount before) {
    return now && before ? QString::number(*now - *before) : QStringLiteral("n/a");
}
inline QString kbps(Count now, Count before, qint64 elapsedMs) {
    return now && before && *now >= *before && elapsedMs > 0
        ? QString::number((*now - *before) * 8.0 / elapsedMs, 'f', 1)
        : QStringLiteral("n/a");
}
inline QString millis(Real seconds) {
    return seconds ? QString::number(*seconds * 1000.0, 'f', 1) : QStringLiteral("n/a");
}

inline bool isAudio(const char *kind) { return g_strcmp0(kind, "audio") == 0; }
inline bool isVideo(const char *kind) { return g_strcmp0(kind, "video") == 0; }

inline void readStream(Stream &stream, const GstStructure *s, bool sent)
{
    stream.bytes = count(s, sent ? "bytes-sent" : "bytes-received");
    stream.packets = count(s, sent ? "packets-sent" : "packets-received");
    stream.lost = signedCount(s, "packets-lost");
    stream.jitterSec = real(s, "jitter");
    stream.nack = count(s, "nack-count");
    stream.pli = count(s, "pli-count");
}

// The entry of one type and kind that carries the most packets (packets-received for
// inbound-rtp, packets-sent for remote-outbound-rtp). An entry WITHOUT that counter never wins:
// webrtcbin can list a second entry of a kind with no counters at all (most likely the
// retransmission stream, which carried nothing because RTX is not negotiated), and keeping the
// last entry, as this parser did before, then turned every video field of [NETQ] into n/a.
// A counter that is present and 0 is a measurement and is kept when nothing better exists.
// The first of two equal entries wins.
inline const GstStructure *busiest(const GstStructure *reply, GstWebRTCStatsType wanted,
                                   bool (*kindMatches)(const char *), const char *packetsField)
{
    const GstStructure *best = nullptr;
    std::uint64_t bestPackets = 0;
    for (int i = 0, n = gst_structure_n_fields(reply); i < n; ++i) {
        const GstStructure *s = child(reply, gst_structure_nth_field_name(reply, i));
        if (!s) continue;
        GstWebRTCStatsType type;
        if (!gst_structure_get(s, "type", GST_TYPE_WEBRTC_STATS_TYPE, &type, nullptr) || type != wanted)
            continue;
        if (!kindMatches(gst_structure_get_string(s, "kind")))
            continue;
        const Count packets = count(s, packetsField);
        if (!packets) continue;
        if (!best || *packets > bestPackets) {
            best = s;
            bestPackets = *packets;
        }
    }
    return best;
}

// The remote-outbound-rtp entry an inbound-rtp entry names in its "remote-id" (the sender's
// figures for that same SSRC), if it is there and carries packets-sent.
inline const GstStructure *linkedSender(const GstStructure *reply, const GstStructure *inbound)
{
    const char *remoteId = inbound ? gst_structure_get_string(inbound, "remote-id") : nullptr;
    if (!remoteId) return nullptr;
    for (int i = 0, n = gst_structure_n_fields(reply); i < n; ++i) {
        const GstStructure *s = child(reply, gst_structure_nth_field_name(reply, i));
        if (!s) continue;
        GstWebRTCStatsType type;
        if (!gst_structure_get(s, "type", GST_TYPE_WEBRTC_STATS_TYPE, &type, nullptr)
            || type != GST_WEBRTC_STATS_REMOTE_OUTBOUND_RTP)
            continue;
        if (g_strcmp0(gst_structure_get_string(s, "id"), remoteId) == 0)
            return count(s, "packets-sent") ? s : nullptr;
    }
    return nullptr;
}

// Known limit, from the captured reply in tests/fixtures/webrtc-stats/subscriber-16s.txt
// (GStreamer 1.28): webrtcbin attaches the SAME jitterbuffer's statistics to every inbound-rtp
// entry (the video entry's gst-rtpjitterbuffer-stats there has num-pushed 314, the audio
// stream's packet count, against its own 524, and the same avg-jitter and rtx-count as the audio
// entry). That the top-level "packets-lost" is taken from that shared jitterbuffer is INFERRED,
// not shown (it reads 0 on both entries there, as does num-lost); if so, rxAudio.lost and
// rxVideo.lost can both be ONE stream's loss, as the [NETQ] lines of a call on 2026-12-10 had it
// (audio lost always equal to video lost, equal to the video jitterbuffer's count). That is the
// reply, not this parser, which reads each entry's own field. Per-stream loss is in the
// [RXSTATS] / [SCREENRX] lines, which read each jitterbuffer directly.
inline Report parse(const GstStructure *reply)
{
    Report r;
    if (!reply) return r;
    // Receive side and the sender's view of it: one entry per kind, chosen as above.
    struct ReceivePick { Stream *rx; Stream *sender; bool (*kind)(const char *); };
    for (const ReceivePick &pick : { ReceivePick{&r.rxAudio, &r.senderAudio, isAudio},
                                     ReceivePick{&r.rxVideo, &r.senderVideo, isVideo} }) {
        const GstStructure *in = busiest(reply, GST_WEBRTC_STATS_INBOUND_RTP, pick.kind, "packets-received");
        if (in) readStream(*pick.rx, in, false);
        const GstStructure *out = linkedSender(reply, in);
        if (!out) out = busiest(reply, GST_WEBRTC_STATS_REMOTE_OUTBOUND_RTP, pick.kind, "packets-sent");
        if (out) readStream(*pick.sender, out, true);
    }
    for (int i = 0, n = gst_structure_n_fields(reply); i < n; ++i) {
        const char *field = gst_structure_nth_field_name(reply, i);
        const GstStructure *s = child(reply, field);
        if (!s) continue;
        GstWebRTCStatsType type;
        if (!gst_structure_get(s, "type", GST_TYPE_WEBRTC_STATS_TYPE, &type, nullptr)) continue;
        if (type == GST_WEBRTC_STATS_CANDIDATE_PAIR) {
            const GstStructure *twcc = child(s, "gst-twcc-stats");
            if (twcc) {
                r.twccBitrateSent = count(twcc, "bitrate-sent");
                r.twccBitrateRecv = count(twcc, "bitrate-recv");
                r.twccPacketsSent = count(twcc, "packets-sent");
                r.twccPacketsRecv = count(twcc, "packets-recv");
                r.twccLossPct = real(twcc, "packet-loss-pct");
            }
            continue;
        }
        const char *kind = gst_structure_get_string(s, "kind");
        if (!kind) continue;
        Stream *stream = nullptr;
        if (type == GST_WEBRTC_STATS_OUTBOUND_RTP && g_strcmp0(kind, "audio") == 0)
            stream = &r.txAudio;
        else if (type == GST_WEBRTC_STATS_REMOTE_INBOUND_RTP && g_strcmp0(kind, "audio") == 0) {
            stream = &r.remoteAudio;
            r.remoteFractionLost = real(s, "fraction-lost");
            r.remoteRttSec = real(s, "round-trip-time");
        }
        // inbound-rtp and remote-outbound-rtp were picked above.
        if (!stream) continue;
        readStream(*stream, s, type == GST_WEBRTC_STATS_OUTBOUND_RTP);
    }
    return r;
}

} // namespace talq::webrtcStats
