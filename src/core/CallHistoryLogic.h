#pragma once

#include "core/CallKind.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QVector>

#include <algorithm>

namespace talq {

struct CallEntry {
    QString token;
    CallKind kind = CallKind::Placed;
    qint64 at = 0;       // when it began, unix seconds
    int seconds = 0;     // how long, 0 = nobody talked
    qint64 id = 0;       // the message it began with (or, when that is out of reach, ended with)
    qint64 end = 0;      // unix seconds; not kept
};

struct CallScan {
    QVector<CallEntry> calls;   // oldest first
    qint64 upTo = 0;            // the next scan goes on after this message
};

/**
 * The calls in a stretch of a room's messages. Talk has no list of calls, but it writes each one into the chat:
 * call_started, call_joined and call_left with who it was, then call_ended (call_ended_everyone), or in a one-to-one chat
 * without an answer call_missed for the one side and call_tried for the other. So the list is the account's, whatever
 * device a call was made on. A call that still runs is not in it: the next scan begins at its start again.
 *
 * `messages`: in any order. `after`: the message the stretch begins after (0 = it is the newest page of the room).
 */
inline CallScan callsIn(const QJsonArray &messages, const QString &token, bool oneToOne, const QString &me, qint64 after = 0)
{
    QVector<QJsonObject> sorted;
    sorted.reserve(messages.size());
    for (const QJsonValue &v : messages) sorted.append(v.toObject());
    std::sort(sorted.begin(), sorted.end(), [](const QJsonObject &a, const QJsonObject &b) {
        return a.value(QLatin1String("id")).toInteger() < b.value(QLatin1String("id")).toInteger();
    });

    CallScan out;
    out.upTo = after;
    bool open = false, byMe = false, mine = false, others = false;
    qint64 startId = 0, startAt = 0, beforeStart = after;

    for (const QJsonObject &m : std::as_const(sorted)) {
        const qint64 id = m.value(QLatin1String("id")).toInteger();
        const qint64 at = m.value(QLatin1String("timestamp")).toInteger();
        const QString what = m.value(QLatin1String("systemMessage")).toString();
        const bool own = m.value(QLatin1String("actorType")).toString() == QLatin1String("users")
                      && m.value(QLatin1String("actorId")).toString() == me;
        if (what == QLatin1String("call_started")) {
            open = true;
            byMe = mine = own;
            others = !own;
            startId = id;
            startAt = at;
            beforeStart = out.upTo;
        } else if (what == QLatin1String("call_joined") || what == QLatin1String("call_left")) {
            // Also without a start: that one is on an older page.
            (own ? mine : others) = true;
        } else if (what == QLatin1String("call_missed") || what == QLatin1String("call_tried")
                   || what == QLatin1String("call_ended") || what == QLatin1String("call_ended_everyone")) {
            CallEntry e;
            e.token = token;
            e.id = open ? startId : id;
            e.at = open ? startAt : at;
            e.end = at;
            const bool nobody = what == QLatin1String("call_missed") || what == QLatin1String("call_tried");
            if (what == QLatin1String("call_tried"))       e.kind = CallKind::Unanswered;
            else if (what == QLatin1String("call_missed")) e.kind = CallKind::Missed;
            else if (open && byMe)                         e.kind = others ? CallKind::Placed : CallKind::Unanswered;
            else if (mine)                                 e.kind = oneToOne ? CallKind::Answered : CallKind::Joined;
            else                                           e.kind = CallKind::Missed;
            if (open && !nobody && e.kind != CallKind::Unanswered && e.kind != CallKind::Missed) e.seconds = int(qMax<qint64>(0, at - startAt));
            // Without its start only what is certain is told.
            if (open || nobody || mine) out.calls.append(e);
            open = byMe = mine = others = false;
        }
        out.upTo = id;
    }
    if (open) out.upTo = beforeStart;
    return out;
}

} // namespace talq
