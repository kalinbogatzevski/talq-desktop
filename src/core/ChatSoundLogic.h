// Which sound a chat message plays (#187): one sound for direct messages and mentions, one for
// group messages, and a sound of a chat's own. Spec:
// docs/superpowers/specs/2026-12-07-chat-sounds-design.md (shared with TalQ for Android: the kind
// rule and the vectors K, S and B must give the same answer in both apps).
//
// The sound that existed before IS the Direct sound (Notifications/soundId). The Group sound is new
// and, while unset, follows the Direct sound, so every message plays what it played before until the
// user picks something.
//
// Pure: Qt Core only, no QSettings, no tr(), so the whole rule is unit-tested
// (chat-sound-logic-test).

#pragma once

#include "core/ToastGatePolicy.h"

#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVector>

namespace talq::chatsound {

// What the Group sound stores when the user picks "Same as direct messages". Absent (never picked)
// means the same; the two are kept apart so a later settings sync can tell "never picked" from
// "picked" (spec C14).
inline constexpr char kGroupSoundSame[] = "same";

// The version of the stored chat-sound map. A value written by a newer TalQ (higher "v") sharing
// this PC's settings store is read-only here.
inline constexpr int kChatSoundsVersion = 1;

// Talk's one-to-one chat (Conversation::OneToOne). A plain number so this header stays Qt Core only.
inline bool isOneToOneChat(int chatType)
{
    return chatType == 1;
}

// Is a chat message Direct (else Group)? Every message of a one-to-one chat, and a message that names
// you or answers you anywhere. @all and group mentions are NOT Direct: they are what a busy group is
// full of, and the point of a second sound is to hear your own name over them.
inline bool isDirectMessage(int chatType, bool namesMe)
{
    return isOneToOneChat(chatType) || namesMe;
}

// Who may have a sound of their own: chats someone else writes in (one-to-one, group, public). Not a
// note-to-self, a former one-to-one or the changelog (spec C15).
inline bool offersChatSound(int chatType)
{
    return chatType == 1 || chatType == 2 || chatType == 3;
}

// "Names me" for a chat that is not open, where only the room list is known: the room's
// unreadMentionDirect flag turned on since the previous look (set by a mention by name or an answer,
// not by @all), or the last message names me. The flag is sticky, so only its turning on counts.
inline bool cheapNamesMe(bool unreadMentionDirectTurnedOn, const QJsonObject &lastMessageParameters,
                         const QString &me)
{
    return unreadMentionDirectTurnedOn || toastgate::namesUser(lastMessageParameters, me);
}

// Step 2 of the spec: the sound one message (or one popup's batch) plays.
//   directKind   the message's kind (isDirectMessage, or batchIsDirect for a batch)
//   directSound  Notifications/soundId: always an id this build has (NotificationManager rewrites
//                an unknown one to chime at start)
//   groupSound   Notifications/groupSoundId as stored: empty (never picked), "same", or an id
//   chatSound    the chat's own sound, empty for none
//   knownIds     every id this build can play: none, system and the bundled tones
// A chat's own sound replaces only its own kind's sound (a one-to-one: Direct; any other chat:
// Group), so a message that names you in a group with a sound of its own still plays the Direct
// sound: "nothing for this group, but still hear my name". An id this build does not have (written
// by a newer TalQ) is passed over, never played and never rewritten.
inline QString resolveChatSound(bool directKind, const QString &directSound, const QString &groupSound,
                                int chatType, const QString &chatSound, const QStringList &knownIds)
{
    const bool chatKindIsDirect = isOneToOneChat(chatType);
    if (!chatSound.isEmpty() && knownIds.contains(chatSound) && directKind == chatKindIsDirect)
        return chatSound;
    if (directKind)
        return directSound;
    if (groupSound.isEmpty() || groupSound == QLatin1String(kGroupSoundSame)
        || !knownIds.contains(groupSound))
        return directSound;
    return groupSound;
}

// The kind of one popup that stands for a whole poll batch: Direct when ANY message the gate lets
// through is Direct. Judged with the same levels as toastgate::firstAllowed, so a mention the gate
// drops (a topic on Never, "mentions only" for a plain message) never makes a batch Direct.
inline bool batchIsDirect(int chatType, int roomLevel, const QVector<toastgate::Candidate> &candidates,
                          const QHash<int, int> &threadLevels)
{
    for (const toastgate::Candidate &c : candidates) {
        const int threadLevel = c.threadId > 0 ? threadLevels.value(c.threadId, 0) : 0;
        if (toastgate::allowsPopup(toastgate::effectiveLevel(roomLevel, threadLevel), c.mentionsMe)
            && isDirectMessage(chatType, c.namesMe))
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// The chat sounds of one account, kept in the shared settings store as ONE string value at
// ChatSounds/<scopeKey>: {"chats":{"<token>":"<sound id>",...},"v":1}
//
// Why one JSON value and not one key per chat: the Windows registry compares key names without
// case, while Talk compares room tokens with case, so a token must be data, never a key name. And one
// value is one atomic write.
// ---------------------------------------------------------------------------------------------

inline QString storeKey(const QString &scopeKey)
{
    return scopeKey.isEmpty() ? QString() : QStringLiteral("ChatSounds/") + scopeKey;
}

struct ChatSoundsState {
    QMap<QString, QString> chats;   // token -> sound id, as stored (an id this build lacks is kept)
    bool readOnly = false;          // written by a newer TalQ: nothing played from it, nothing written
    bool damaged = false;           // a value was there but could not be read: read as empty
};

// Absent = no chat has a sound. Not JSON, not an object, or "chats" not an object of strings: empty
// and damaged (the next pick replaces it). "v" above kChatSoundsVersion: read-only. An absent "v" is
// read as this version.
inline ChatSoundsState decodeChatSounds(const QString &stored)
{
    ChatSoundsState r;
    if (stored.isEmpty())
        return r;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(stored.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        r.damaged = true;
        return r;
    }
    const QJsonObject root = doc.object();
    const QJsonValue v = root.value(QLatin1String("v"));
    if (v.isDouble() && v.toDouble() > kChatSoundsVersion) {
        r.readOnly = true;
        return r;
    }
    const QJsonValue chats = root.value(QLatin1String("chats"));
    if (!chats.isObject()) {
        r.damaged = true;
        return r;
    }
    const QJsonObject map = chats.toObject();
    for (auto it = map.begin(); it != map.end(); ++it) {
        if (it.key().isEmpty() || !it.value().isString()) {
            r.chats.clear();
            r.damaged = true;
            return r;
        }
        r.chats.insert(it.key(), it.value().toString());
    }
    return r;
}

// The map after a pick in the chat's menu: an empty soundId is "Default" and removes the entry.
inline QMap<QString, QString> withChatSound(QMap<QString, QString> chats, const QString &token,
                                            const QString &soundId)
{
    if (token.isEmpty())
        return chats;
    if (soundId.isEmpty())
        chats.remove(token);
    else
        chats.insert(token, soundId);
    return chats;
}

// Compact JSON, members in ascending order (QJsonObject keeps its keys sorted, as the settings sync
// sidecar relies on too). EMPTY for an empty map: the caller then removes the key rather than store a
// map of nothing.
inline QString encodeChatSounds(const QMap<QString, QString> &chats)
{
    if (chats.isEmpty())
        return QString();
    QJsonObject map;
    for (auto it = chats.cbegin(); it != chats.cend(); ++it)
        map.insert(it.key(), it.value());
    QJsonObject root;
    root.insert(QStringLiteral("chats"), map);
    root.insert(QStringLiteral("v"), kChatSoundsVersion);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
}

} // namespace talq::chatsound
