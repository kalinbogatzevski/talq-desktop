// Is a chat message the signed-in user's own?
//
// The user's own messages are never unread and never announce themselves (no number, no badge,
// no popup, no sound), also when they were written on ANOTHER device of the same account and
// reach this one like anyone else's: through the room list, a poll or a push. Talk itself is not
// enough here: a room's `unreadMessages` counts every comment after the read marker, the user's
// own included, so an own post that lies after a held-back marker shows up in the server's number.
//
// "Own" is decided by the actor, never by the display name: actorType "users" AND actorId equal to
// the signed-in user's id. A guest, a federated or bridged actor, or a bot that happens to carry
// the same id or the same name is someone else. With no user id known nothing is own (the safe
// side: a number a little high, never a message of someone else hidden).
//
// Pure: no widgets, no network.

#pragma once

#include <QJsonObject>
#include <QString>

namespace talq {

inline bool isOwnActor(const QString &actorType, const QString &actorId, const QString &me)
{
    return !me.isEmpty() && actorType == QLatin1String("users") && actorId == me;
}

// `m` is a chat message as the chat API sends it.
inline bool isOwnMessage(const QJsonObject &m, const QString &me)
{
    return isOwnActor(m.value(QLatin1String("actorType")).toString(),
                      m.value(QLatin1String("actorId")).toString(), me);
}

} // namespace talq
