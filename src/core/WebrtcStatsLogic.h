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

inline Report parse(const GstStructure *reply)
{
    Report r;
    if (!reply) return r;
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
        } else if (type == GST_WEBRTC_STATS_INBOUND_RTP)
            stream = g_strcmp0(kind, "audio") == 0 ? &r.rxAudio
                   : g_strcmp0(kind, "video") == 0 ? &r.rxVideo : nullptr;
        else if (type == GST_WEBRTC_STATS_REMOTE_OUTBOUND_RTP)
            stream = g_strcmp0(kind, "audio") == 0 ? &r.senderAudio
                   : g_strcmp0(kind, "video") == 0 ? &r.senderVideo : nullptr;
        if (!stream) continue;
        stream->bytes = count(s, type == GST_WEBRTC_STATS_OUTBOUND_RTP
                                 || type == GST_WEBRTC_STATS_REMOTE_OUTBOUND_RTP ? "bytes-sent" : "bytes-received");
        stream->packets = count(s, type == GST_WEBRTC_STATS_OUTBOUND_RTP
                                   || type == GST_WEBRTC_STATS_REMOTE_OUTBOUND_RTP ? "packets-sent" : "packets-received");
        stream->lost = signedCount(s, "packets-lost");
        stream->jitterSec = real(s, "jitter");
        stream->nack = count(s, "nack-count");
        stream->pli = count(s, "pli-count");
    }
    return r;
}

} // namespace talq::webrtcStats
