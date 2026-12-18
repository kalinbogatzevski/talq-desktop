#pragma once
// Per-topic seen positions synced across the user's devices through the server app
// `talq_thread_read` (contract v1). Pure decisions, no network: reading the server's maps,
// merging them into this device's seen floors, and working out what to send.
//
// Why: Talk keeps one read marker per room and none per topic, so each device keeps its own
// "newest message seen in each topic" (talq::SeenFloors, bucket 0 = General). Without a shared
// copy, reading a topic on the phone left its unread standing on the desktop. The server keeps,
// per user, room and bucket, the MAX of every position sent, so a position never moves back.
//
// Rules (the contract, shared with TalQ for Android):
//  - the local floors stay the source of truth for drawing; a server map is merged into them by
//    max per bucket and never lowers a local value;
//  - after a local floor rose, the buckets that are above what the server is known to hold are
//    sent for that room (debounced and coalesced per room by the caller);
//  - a push text `talq_thread_read {"token":"abc"}` says room abc changed on the server.
#include "core/ChatSyncLogic.h"
#include "core/TalkToken.h"

#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <algorithm>
#include <climits>
#include <cmath>

namespace talq::seensync {

// The server refuses a body with more buckets than this (400).
constexpr int kMaxBuckets = 500;

// A bucket key: the decimal form of an int >= 0, nothing else ("0", "41263"; not "-1", "1.5", "").
inline bool parseBucketKey(const QString &key, int *bucket)
{
    if (key.isEmpty() || key.size() > 10)
        return false;
    for (const QChar ch : key)
        if (ch < QLatin1Char('0') || ch > QLatin1Char('9'))
            return false;
    bool ok = false;
    const qlonglong v = key.toLongLong(&ok);
    if (!ok || v < 0 || v > INT_MAX)
        return false;
    *bucket = int(v);
    return true;
}

// A message id: a whole number > 0 that fits an int. JSON numbers arrive as doubles.
inline bool parseMessageId(const QJsonValue &v, int *id)
{
    if (!v.isDouble())
        return false;
    const double d = v.toDouble();
    if (!(d >= 1.0) || d > double(INT_MAX) || std::floor(d) != d)
        return false;
    *id = int(d);
    return true;
}

// One room's map, `{ "<bucket>": id, ... }`. An entry that is not a valid bucket and id is skipped,
// so one bad entry from a newer server cannot cost the rest.
inline SeenFloors parseSeenMap(const QJsonObject &seen)
{
    SeenFloors out;
    for (auto it = seen.constBegin(); it != seen.constEnd(); ++it) {
        int bucket = 0, id = 0;
        if (parseBucketKey(it.key(), &bucket) && parseMessageId(it.value(), &id))
            out[bucket] = id;
    }
    return out;
}

// GET/POST /seen/{token}: ocs.data = { "token": "abc", "seen": {...} }.
inline SeenFloors parseRoomAnswer(const QJsonObject &data)
{
    return parseSeenMap(data.value(QLatin1String("seen")).toObject());
}

// GET /seen: ocs.data = { "rooms": { "abc": {...}, ... } }. A room with nothing valid is left out,
// and so is a key that is not a Talk token (it becomes part of a settings key and a request path).
inline QHash<QString, SeenFloors> parseAllRooms(const QJsonObject &data)
{
    QHash<QString, SeenFloors> out;
    const QJsonObject rooms = data.value(QLatin1String("rooms")).toObject();
    for (auto it = rooms.constBegin(); it != rooms.constEnd(); ++it) {
        if (!talq::isTalkToken(it.key()) || !it.value().isObject())
            continue;
        SeenFloors room = parseSeenMap(it.value().toObject());
        if (!room.empty())
            out.insert(it.key(), std::move(room));
    }
    return out;
}

// Merge a server map into the local floors: per bucket the larger value; a local value is never
// lowered. `cap` > 0 limits what the server may raise a bucket to: the user marked the room unread
// from that message on here ("Mark as unread" stays on this device, and the server keeps the max,
// so its older, higher position must not undo it). True when anything changed.
inline bool mergeMax(SeenFloors &local, const SeenFloors &server, int cap = 0)
{
    bool changed = false;
    for (const auto &[bucket, serverId] : server) {
        if (bucket < 0 || serverId <= 0)
            continue;
        const int to = cap > 0 ? std::min(serverId, cap) : serverId;
        auto it = local.find(bucket);
        if (it == local.end()) {
            local[bucket] = to;
            changed = true;
        } else if (to > it->second) {
            it->second = to;
            changed = true;
        }
    }
    return changed;
}

// The buckets to send: every local floor above what the server is known to hold (`serverKnown`:
// its last answer for the room, merged with what it accepted since; no entry = nothing). At most
// kMaxBuckets, lowest bucket first; the rest stay above `serverKnown` and go with the next send.
inline SeenFloors risenSince(const SeenFloors &local, const SeenFloors &serverKnown)
{
    SeenFloors out;
    for (const auto &[bucket, id] : local) {
        if (bucket < 0 || id <= 0 || id <= seenIn(serverKnown, bucket))
            continue;
        out[bucket] = id;
        if (int(out.size()) >= kMaxBuckets)
            break;
    }
    return out;
}

// The POST body's `seen` object.
inline QJsonObject toJson(const SeenFloors &seen)
{
    QJsonObject out;
    for (const auto &[bucket, id] : seen)
        out.insert(QString::number(bucket), id);
    return out;
}

// A notify_push text message `talq_thread_read {"token":"abc"}`: true when it is one, with the
// room in `token` (empty when the payload names none, or something that is not a Talk token: the
// token goes into a request path. Then every room is asked).
inline bool parsePush(const QString &message, QString *token)
{
    static const QLatin1String kPrefix("talq_thread_read");
    const QString msg = message.trimmed();
    if (!msg.startsWith(kPrefix))
        return false;
    const QString rest = msg.mid(kPrefix.size());
    if (!rest.isEmpty() && !rest.at(0).isSpace())
        return false;                                   // another event that merely starts alike
    if (token) {
        token->clear();
        const QJsonObject payload = QJsonDocument::fromJson(rest.trimmed().toUtf8()).object();
        const QString named = payload.value(QLatin1String("token")).toString();
        if (talq::isTalkToken(named))
            *token = named;
    }
    return true;
}

} // namespace talq::seensync
