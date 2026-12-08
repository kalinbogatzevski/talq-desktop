#pragma once

// "Send debug log" (#193): the pure rules, the same as TalQ for Android. Every user sends into a
// private group room of their own with the organisation's receivers ("logTo" in the signed brand
// file, core/org/BrandPayload.h), and that room is hidden from its owner. The sender is
// DebugLogSender; the hiding is ConversationListModel::refresh() with a HideRule. Header-only,
// Qt Core only.

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>

#include <algorithm>

namespace talq::debuglog {

// A log file bigger than this keeps its end.
inline constexpr qint64 kMaxFileBytes = 20LL * 1024 * 1024;
// The longest room name, in code points; only the display name is cut.
inline constexpr qsizetype kMaxRoomName = 200;

// "<logRoom> · ": what every user's debug room is called first.
inline QString roomPrefix(const QString &logRoom)
{
    return logRoom + QStringLiteral(" \u00B7 ");
}

// The code points in s: a surrogate pair is one.
inline qsizetype codePoints(const QString &s)
{
    qsizetype n = 0;
    for (qsizetype i = 0; i < s.size(); ++i, ++n) {
        if (s.at(i).isHighSurrogate() && i + 1 < s.size() && s.at(i + 1).isLowSurrogate())
            ++i;
    }
    return n;
}

// "<logRoom> · <display name>", at most kMaxRoomName code points (the prefix counted too), never
// cut inside a surrogate pair. The display name tells the receivers whose room it is.
inline QString roomName(const QString &logRoom, const QString &displayName)
{
    const QString prefix = roomPrefix(logRoom);
    qsizetype left = kMaxRoomName - codePoints(prefix);
    qsizetype end = 0;
    while (left > 0 && end < displayName.size()) {
        const bool pair = displayName.at(end).isHighSurrogate() && end + 1 < displayName.size()
                       && displayName.at(end + 1).isLowSurrogate();
        end += pair ? 2 : 1;
        --left;
    }
    return prefix + displayName.left(end);
}

// A group room (type 2) this user owns (participantType 1) whose name starts with prefix: maybe
// the debug room this user made, on this device or another. Another moderator can rename a room
// to match, so this alone is only a candidate (checked by its participants) and never hides one.
inline bool isOwnedLogRoom(const QString &prefix, int type, const QString &name, int participantType)
{
    return !prefix.isEmpty() && type == 2 && participantType == 1 && name.startsWith(prefix);
}

// What keeps the user's own debug room out of every list. Active only for an account of the
// organisation whose brand file names receivers, and only when the user is not one of them (a
// receiver sees every room, their own included).
struct HideRule {
    bool active = false;
    QString prefix;        // roomPrefix(logRoom)
    QString storedToken;   // the room stored for this account; "" when none
    bool operator==(const HideRule &o) const
    {
        return active == o.active && prefix == o.prefix && storedToken == o.storedToken;
    }
};

// The stored room (only ever one that passed the check), or a group room the user owns under
// prefix that is archived for them. Archive is the user's own setting, which no other participant
// can change, so a rename alone never hides a room.
inline bool isHiddenRoom(const HideRule &r, const QString &token, int type, const QString &name,
                         int participantType, bool archived)
{
    if (!r.active)
        return false;
    if (!r.storedToken.isEmpty() && token == r.storedToken)
        return true;
    return archived && isOwnedLogRoom(r.prefix, type, name, participantType);
}

// Steps a and b, on the account's whole room list as the server sent it (before any hiding): the
// rooms a send tries, in turn. The stored room while the list still has it, then every group room
// the user owns under prefix, oldest first (so every device settles on the same one), each once.
// Each is only a candidate: the room is the first whose participants pass onlyUserAndReceivers.
// Empty: a room is made.
inline QStringList logRoomCandidates(const QJsonArray &rooms, const QString &storedToken,
                                     const QString &prefix)
{
    bool storedListed = false;
    QList<QPair<qint64, QString>> owned;
    for (const QJsonValue &v : rooms) {
        const QJsonObject r = v.toObject();
        const QString token = r.value(QLatin1String("token")).toString();
        if (token.isEmpty())
            continue;
        if (!storedToken.isEmpty() && token == storedToken) {
            storedListed = true;
            continue;
        }
        if (isOwnedLogRoom(prefix, r.value(QLatin1String("type")).toInt(),
                           r.value(QLatin1String("name")).toString(),
                           r.value(QLatin1String("participantType")).toInt()))
            owned.append(qMakePair(r.value(QLatin1String("id")).toInteger(), token));
    }
    std::sort(owned.begin(), owned.end());
    QStringList out;
    if (storedListed)
        out.append(storedToken);
    for (const QPair<qint64, QString> &o : owned) {
        if (!out.contains(o.second))
            out.append(o.second);
    }
    return out;
}

// The receivers the room still lacks: every id of logTo but the user's own that no "users"
// participant has. Compared case-insensitively, as Nextcloud finds a user by id.
inline QStringList receiversToAdd(const QStringList &logTo, const QString &selfId,
                                  const QJsonArray &participants)
{
    QSet<QString> present;
    for (const QJsonValue &v : participants) {
        const QJsonObject p = v.toObject();
        if (p.value(QLatin1String("actorType")).toString() == QLatin1String("users"))
            present.insert(p.value(QLatin1String("actorId")).toString().toLower());
    }
    QStringList out;
    for (const QString &id : logTo) {
        if (id != selfId && !present.contains(id.toLower()))
            out.append(id);
    }
    return out;
}

// Nobody but the user and the receivers is in the room: every participant is a "users" one whose
// id is the user's or one of logTo (case-insensitively, as above). A guest, group, team, e-mail,
// federated or any other user = false: the room is passed over, never kept or posted into.
inline bool onlyUserAndReceivers(const QStringList &logTo, const QString &selfId,
                                 const QJsonArray &participants)
{
    QSet<QString> allowed;
    allowed.insert(selfId.toLower());
    for (const QString &id : logTo)
        allowed.insert(id.toLower());
    for (const QJsonValue &v : participants) {
        const QJsonObject p = v.toObject();
        if (p.value(QLatin1String("actorType")).toString() != QLatin1String("users")
            || !allowed.contains(p.value(QLatin1String("actorId")).toString().toLower()))
            return false;
    }
    return true;
}

// The user id as it goes into a file name: every character outside [A-Za-z0-9._-] is '_'.
inline QString fileUserPart(const QString &userId)
{
    QString out = userId;
    for (QChar &ch : out) {
        const char16_t c = ch.unicode();
        const bool ok = (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9')
                     || c == u'.' || c == u'_' || c == u'-';
        if (!ok)
            ch = QLatin1Char('_');
    }
    return out;
}

// "talq-log-<user>-<yyyyMMdd-HHmmss>.log", local time.
inline QString logFileName(const QString &userId, const QDateTime &localNow)
{
    return QStringLiteral("talq-log-") + fileUserPart(userId) + QLatin1Char('-')
         + localNow.toString(QStringLiteral("yyyyMMdd-HHmmss")) + QStringLiteral(".log");
}

// The QSettings key of the room token stored for an account (scopeKey from
// talq::accountScopeKey); "" without one.
inline QString roomTokenKey(const QString &scopeKey)
{
    return scopeKey.isEmpty() ? QString() : QStringLiteral("DebugLog/") + scopeKey + QStringLiteral("/room");
}

} // namespace talq::debuglog
