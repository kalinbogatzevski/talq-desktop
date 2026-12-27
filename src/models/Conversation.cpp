#include "models/Conversation.h"
#include "core/ChatSyncLogic.h"

#include <QJsonArray>
#include <QRegularExpression>

// The room list's last message comes as Talk sends it: "{object}", "{file}",
// "{mention-user1}" and so on, with what each stands for in messageParameters.
// The sidebar showed those words as they are ("Test TalQ 2: {object}" for a
// poll). Filled in the way Message::quoteText fills in a quote, in one pass:
// a person or a call reads "@name", anything else (a poll's question, a file's
// name) its name; a placeholder without a name stays as typed.
QString Conversation::previewWithParameters(const QString &text, const QJsonObject &params)
{
    if (params.isEmpty() || !text.contains(QLatin1Char('{')))
        return text;
    static const QRegularExpression placeholderRx(QStringLiteral(R"(\{([^{}\s]+)\})"));
    QString out;
    qsizetype pos = 0;
    auto it = placeholderRx.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        const QJsonValue v = params.value(m.captured(1));
        if (!v.isObject())
            continue;
        const QJsonObject p = v.toObject();
        QString name = p.value(QStringLiteral("name")).toString();
        if (name.isEmpty())
            continue;
        const QString type = p.value(QStringLiteral("type")).toString();
        const bool mention = type == QLatin1String("user")
            || type == QLatin1String("call") || type == QLatin1String("guest");
        if (type == QLatin1String("talk-poll"))
            name = QStringLiteral("\U0001F4CA ") + name;
        out += QStringView{text}.mid(pos, m.capturedStart() - pos);
        out += mention ? QStringLiteral("@") + name : name;
        pos = m.capturedEnd();
    }
    if (pos == 0)
        return text;
    out += QStringView{text}.mid(pos);
    return out;
}

Conversation Conversation::fromJson(const QJsonObject &json)
{
    Conversation c;
    c.token = json["token"].toString();
    c.isFederated = !json.value(QStringLiteral("remoteServer")).toString().isEmpty()
        || !json.value(QStringLiteral("remoteToken")).toString().isEmpty();
    c.displayName = json["displayName"].toString();
    c.type = json["type"].toInt();
    c.unreadMessages = json["unreadMessages"].toInt();
    c.unreadMention = json["unreadMention"].toBool();
    c.favorite = json["isFavorite"].toBool();
    c.lastActivity = json["lastActivity"].toInteger();
    c.lastReadMessage = json["lastReadMessage"].toInt();
    c.participantType = json["participantType"].toInt();
    c.actorId = json["actorId"].toString();
    c.name = json["name"].toString();
    c.status = json["status"].toString(); // 1:1 chats include user status
    c.statusMessage = json["statusMessage"].toString();
    c.statusIcon = json["statusIcon"].toString();
    c.hasCall = json["hasCall"].toBool();
    c.callStartTime = json["callStartTime"].toInteger(0);
    c.callFlag = json["callFlag"].toInt();
    c.participantInCallFlags = json["participantInCallFlags"].toInt();
    c.notificationLevel = json["notificationLevel"].toInt(0);
    // 0.65.3. Each of these defaults to the pre-0.65.3 behaviour when the key
    // is absent, so an older server is indistinguishable from today:
    //   canStartCall     absent -> true  (offer the action, let the server rule)
    //   notificationCalls absent -> true (Talk's own default is to ring)
    //   unreadMentionDirect absent -> false (fall back to the @all-or-direct
    //                                  badge TalQ has always painted)
    //   readOnly         absent -> 0 = writable
    c.canStartCall = json["canStartCall"].toBool(true);
    c.notificationCalls = json["notificationCalls"].toBool(true);
    c.unreadMentionDirect = json["unreadMentionDirect"].toBool(false);
    c.readOnly = json["readOnly"].toInt(0) != 0;
    c.description = json["description"].toString();
    c.callRecording = json["callRecording"].toInt(0);
    c.archived = json["isArchived"].toBool(false);
    c.important = json["isImportant"].toBool(false);
    c.sipEnabled = json["sipEnabled"].toInt(0);
    c.attendeePin = json["attendeePin"].toString();
    // Talk 24. Both keys are simply absent on older servers: toArray() yields
    // an empty array and toInt() yields 0, so an old server parses as
    // "untagged, no attributes" with no special-casing needed here.
    c.attributes = json["attributes"].toInt(0);
    // Talk 25. Absent on older servers; every default below is the
    // "behave as before" answer (see the field comments in Conversation.h).
    c.hasPermissions = json.contains(QStringLiteral("permissions"));
    c.permissions = json["permissions"].toInt(0);
    c.canLeave = json["canLeaveConversation"].toBool(true);
    c.canDelete = json["canDeleteConversation"].toBool(true);
    c.isSensitive = json["isSensitive"].toBool(false);
    c.objectType = json["objectType"].toString();
    const QJsonArray tagIds = json["tagIds"].toArray();
    c.tagIds.reserve(tagIds.size());
    for (const auto &t : tagIds) {
        // Strings only, deliberately. These are snowflake ids that EXCEED
        // 2^53, and QJsonValue stores every number as a double — so a value
        // that arrived as a JSON number has already lost precision by the time
        // we see it and cannot be recovered. Silently keeping a corrupted id
        // would be worse than dropping it: it would be sent back on the next
        // assign and tag the wrong conversation. The server sends
        // `numeric-string`, so this is the only path that should ever fire.
        if (!t.isString()) {
            qWarning() << "conversation" << c.token
                       << "sent a non-string tagId — ignoring (precision unsafe)";
            continue;
        }
        const QString id = t.toString();
        if (!id.isEmpty())
            c.tagIds.append(id);
    }

    // Extract last message preview
    QJsonObject lastMsg = json["lastMessage"].toObject();
    if (!lastMsg.isEmpty()) {
        c.lastMessageText = previewWithParameters(lastMsg["message"].toString(),
                                                  lastMsg["messageParameters"].toObject());
        c.lastMessageAuthor = lastMsg["actorDisplayName"].toString();
        c.lastMessageSilent = lastMsg["silent"].toBool();
        c.lastMessageId = lastMsg["id"].toInt();
        c.lastSystemMessage = lastMsg["systemMessage"].toString();
        c.lastMessageParams = lastMsg["messageParameters"].toObject();
        // The room's own actorType/actorId are THIS user's in the room. An absent
        // one never matches, so the entry is then judged as someone else's.
        const QString roomActorId = json["actorId"].toString();
        const bool own = !roomActorId.isEmpty()
            && lastMsg["actorId"].toString() == roomActorId
            && lastMsg["actorType"].toString() == json["actorType"].toString();
        // Only an own COMMENT (what Talk's unread counts): an own system row (a call the user
        // started on another device) is never in the unread, so it must not stand for the new
        // message of someone else that arrived just before it.
        const QString lastType = lastMsg["messageType"].toString();
        c.lastMessageOwn = own
            && (lastType == QLatin1String("comment") || lastType == QLatin1String("voice-message"))
            && lastMsg["systemMessage"].toString().isEmpty();
        c.lastMessageReadable = talq::lastEntryIsReadable(
            lastMsg["messageType"].toString().toStdString(),
            lastMsg["systemMessage"].toString().toStdString(), own);
        // `threadId` is sent on EVERY message (it is the message's own id when it
        // is in no topic); only `isThread` says it really is one. Same rule as
        // Message::fromJson.
        if (lastMsg["isThread"].toBool())
            c.lastMessageThreadId = lastMsg["threadId"].toInt();
    }

    return c;
}
