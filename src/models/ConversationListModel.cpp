#include "models/ConversationListModel.h"
#include "core/Talk25Rooms.h"
#include "core/ToastGatePolicy.h"
#include "core/TopicLevelStore.h"
#include "models/ThreadListModel.h"
#include <QDateTime>
#include <QPointer>
#include <algorithm>
#include <memory>
#include <QHash>

namespace {
// Classified is sensitive for EVERY member (the server sets the flag on each
// join path), but the user can in principle flip their own switch afterwards;
// a classified room is treated as sensitive whatever the flag says.
bool isSensitiveRoom(const Conversation &c)
{
    return c.isSensitive || talq::isClassifiedRoom(c.attributes);
}

// What a colleague's status reads as here. The server says "offline" for anybody whose app has been
// closed for a quarter of an hour, and for "invisible" too, so the two cannot be told apart: both are
// shown as Away, and nobody as Offline.
QString shownPresence(const QString &state)
{
    return state == QLatin1String("offline") || state == QLatin1String("invisible")
        ? QStringLiteral("away") : state;
}
} // namespace

ConversationListModel::ConversationListModel(ApiClient *api, QObject *parent)
    : QAbstractListModel(parent)
    , m_api(api)
{
    qRegisterMetaType<NewUnreadInfo>();
    m_autoRefreshTimer.setInterval(30000); // 30s fallback — push provides real-time
    connect(&m_autoRefreshTimer, &QTimer::timeout, this, &ConversationListModel::refresh);

    m_statusPollTimer.setInterval(60 * 1000);
    connect(&m_statusPollTimer, &QTimer::timeout, this, &ConversationListModel::fetchUserStatuses);

    // Stuck-latch watchdog (see m_loadWatchdog in the header). If a /room
    // fetch hasn't returned within 15 s, assume the reply is never coming,
    // clear the latch and retry — otherwise the whole list would freeze until
    // an app restart. 15 s sits above any healthy fetch and below the 30 s
    // fallback timer.
    m_loadWatchdog.setSingleShot(true);
    m_loadWatchdog.setInterval(15 * 1000);
    connect(&m_loadWatchdog, &QTimer::timeout, this, [this]() {
        if (!m_loading) return;
        qWarning() << "ConversationListModel: /room refresh stalled >15s — "
                      "clearing latch and retrying";
        m_loading = false;
        refresh();
    });
}

int ConversationListModel::rowCount(const QModelIndex &) const
{
    return m_conversations.size();
}

QVariant ConversationListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_conversations.size())
        return {};

    const auto &c = m_conversations[index.row()];
    switch (role) {
        case TokenRole:         return c.token;
        case DisplayNameRole:   return c.displayName;
        case TypeRole:          return c.type;
        case UnreadCountRole:   return countedUnreadOf(c);
        // A mention in a chat that is not counted must not light the badge either.
        case UnreadMentionRole: return shownMentionOf(c, false) && countedUnreadOf(c) > 0;
        case UnreadMentionDirectRole: return shownMentionOf(c, true) && countedUnreadOf(c) > 0;
        case MutedUnreadRole:   return mutedUnreadOf(c);
        case FavoriteRole:      return c.favorite;
        case LastMessageRole:   return c.lastMessageText;
        case LastAuthorRole:    return c.lastMessageAuthor;
        case LastActivityRole:  return c.lastActivity;
        case ActorIdRole:       return c.name;
        case UserStatusRole: {
            // For 1:1 chats — prefer user_status API, fallback to room API
            if (c.type == 1 && !c.name.isEmpty()) {
                const QString state = m_userStatuses.value(c.name).state;
                return state.isEmpty() ? shownPresence(c.status) : state;   // empty = not known: nothing is drawn
            }
            return QString();
        }
        case UserStatusMessageRole: {
            if (c.type == 1 && !c.name.isEmpty())
                return m_userStatuses.value(c.name).message;
            return QString();
        }
        case UserStatusIconRole: {
            if (c.type == 1 && !c.name.isEmpty())
                return m_userStatuses.value(c.name).icon;
            return QString();
        }
        case HasTopicsRole:     return c.hasTopics;
        case NotificationLevelRole: return c.notificationLevel;
        case ParticipantTypeRole:   return c.participantType;
        case TagIdsRole:        return c.tagIds;
        case AttributesRole:    return c.attributes;
        case DescriptionRole:   return c.description;
        case ArchivedRole:      return c.archived;
        case ImportantRole:     return c.important;
        case HasCallRole:       return c.hasCall;
        case CallStartTimeRole: return c.callStartTime;
        default:                return {};
    }
}

QHash<int, QByteArray> ConversationListModel::roleNames() const
{
    return {
        {TokenRole,         "token"},
        {DisplayNameRole,   "displayName"},
        {TypeRole,          "conversationType"},
        {UnreadCountRole,   "unreadCount"},
        {UnreadMentionRole, "unreadMention"},
        {UnreadMentionDirectRole, "unreadMentionDirect"},
        {FavoriteRole,      "isFavorite"},
        {LastMessageRole,   "lastMessage"},
        {LastAuthorRole,    "lastAuthor"},
        {LastActivityRole,  "lastActivity"},
        {ActorIdRole,            "participantUserId"},
        {UserStatusRole,         "userStatus"},
        {UserStatusMessageRole,  "userStatusMessage"},
        {UserStatusIconRole,     "userStatusIcon"},
        {HasTopicsRole,          "hasTopics"},
        {NotificationLevelRole, "notificationLevel"},
        {ParticipantTypeRole,   "participantType"},
        {TagIdsRole,            "tagIds"},
        {AttributesRole,        "attributes"},
        {DescriptionRole,       "description"},
        {ArchivedRole,          "isArchived"},
        {ImportantRole,         "isImportant"},
        {MutedUnreadRole,       "mutedUnread"},
        {HasCallRole,           "hasCall"},
        {CallStartTimeRole,     "callStartTime"},
    };
}

void ConversationListModel::refresh()
{
    // A refresh is already in flight — don't drop this request, remember it.
    // The in-flight fetch may have started BEFORE the event that prompted this
    // call (e.g. a push announcing a brand-new room), so its response could
    // miss that room. We run exactly one more refresh when it completes.
    if (m_loading) { m_pendingRefresh = true; return; }

    // Only show loading indicator on initial load (empty list)
    bool isInitialLoad = m_conversations.isEmpty();
    m_loading = true;
    m_loadWatchdog.start();   // self-heal if the reply never arrives
    if (isInitialLoad) emit loadingChanged();
    const quint64 seq = ++m_refreshSeq;   // see m_readAnsweredAt

    // includeStatus: the presence of every one-to-one partner comes with the list. The status app's own
    // list (fetchUserStatuses) is EMPTY on a server that limits account search to shared groups.
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("includeStatus"), QStringLiteral("true"));
    m_api->getArray("apps/spreed/api/v4/room", query, [this, isInitialLoad, seq](bool ok, const QJsonArray &data, int status) {
        m_loading = false;
        m_loadWatchdog.stop();
        // If a refresh was requested while this one was in flight, honour it
        // now (after the current response is fully applied below) so a new
        // room announced mid-fetch can't be lost. Deferred via the event loop
        // to avoid deep recursion on a burst of pushes.
        if (m_pendingRefresh) {
            m_pendingRefresh = false;
            QTimer::singleShot(0, this, &ConversationListModel::refresh);
        }
        if (isInitialLoad) emit loadingChanged();

        if (!ok) {
            emit errorOccurred("Failed to load conversations");
            if (status == 401) emit unauthorized();
            return;
        }

        // Snapshot old state for preservation across refresh
        QHash<QString, int> oldUnread;
        QHash<QString, bool> oldHasTopics;
        QHash<QString, bool> oldUnreadMention;
        QHash<QString, bool> oldUnreadMentionDirect;
        QHash<QString, int> oldLastMessageId;
        for (const auto &c : m_conversations) {
            oldUnread[c.token] = c.unreadMessages;
            oldHasTopics[c.token] = c.hasTopics;
            oldUnreadMention[c.token] = c.unreadMention;
            oldUnreadMentionDirect[c.token] = c.unreadMentionDirect;
            oldLastMessageId[c.token] = c.lastMessageId;
        }

        // Parse new data
        QVector<Conversation> newConversations;
        newConversations.reserve(data.size());
        for (const auto &val : data) {
            newConversations.append(Conversation::fromJson(val.toObject()));
        }
        std::sort(newConversations.begin(), newConversations.end());

        // The user's own debug-log room (#193) goes no further: dropped before anything below
        // counts, announces or shows a room. The only place it is hidden.
        QSet<QString> hidden;
        newConversations.erase(std::remove_if(newConversations.begin(), newConversations.end(),
            [this, &hidden](const Conversation &c) {
                if (!talq::debuglog::isHiddenRoom(m_debugRoomRule, c.token, c.type, c.name, c.participantType, c.archived))
                    return false;
                hidden.insert(c.token);
                return true;
            }), newConversations.end());
        m_hiddenTokens = hidden;

        // A read answered while this list was out: the server may have built the list before
        // that read, so its marker and unread numbers are older than the ones the read brought.
        // Keep those; the next list brings the server's numbers again.
        for (auto it = m_readAnsweredAt.begin(); it != m_readAnsweredAt.end(); ) {
            if (it.value() < seq)
                it = m_readAnsweredAt.erase(it);
            else
                ++it;
        }

        // Preserve hasTopics flag across refresh
        for (auto &c : newConversations) {
            c.hasTopics = oldHasTopics.value(c.token, false);
            if (m_readAnsweredAt.value(c.token, 0) >= seq) {
                const int oi = indexOfToken(c.token);   // m_conversations is still the old list
                if (oi >= 0) {
                    const Conversation &was = m_conversations.at(oi);
                    c.lastReadMessage = was.lastReadMessage;
                    c.unreadMessages = was.unreadMessages;
                    c.unreadMention = was.unreadMention;
                    c.unreadMentionDirect = was.unreadMentionDirect;
                }
            }
            // A sensitive (and so every classified) room carries NO message text
            // anywhere TalQ keeps it. Talk already leaves lastMessage out of the
            // room list for such a room; this keeps that true if a server ever
            // sent it, and it is decided here, on the FRESH room: the signal
            // below fires before m_conversations is replaced, so a lookup by
            // token at that point would read the previous list (and know
            // nothing of a room that has just appeared).
            if (isSensitiveRoom(c)) {
                c.lastMessageText.clear();
                c.lastMessageAuthor.clear();
            }
        }

        // Detect new unread messages and emit notifications
        int newTotalUnread = 0;
        for (const auto &c : newConversations) {
            newTotalUnread += countedUnreadOf(c);

            int prev = oldUnread.value(c.token, 0);
            if (c.unreadMessages > prev && prev >= 0 && !oldUnread.isEmpty()) {
                // This conversation has new unread messages since last check.
                // Skip emitting if the last message was sent silently — the
                // sender explicitly opted out of notifying us.
                if (!c.lastMessageSilent) {
                    NewUnreadInfo info;
                    info.name = c.displayName;
                    info.lastMessage = c.lastMessageText;
                    info.token = c.token;
                    info.sensitive = isSensitiveRoom(c);
                    info.notificationLevel = c.notificationLevel;
                    info.threadId = c.lastMessageThreadId;
                    info.messageParameters = c.lastMessageParams;
                    info.unreadMention = c.unreadMention;
                    // A mention that arrived since the last look: covers a reply to
                    // us, which the last message's own markup does not show.
                    info.newUnreadMention = c.unreadMention && !oldUnreadMention.value(c.token, false);
                    // The same flip for the direct-only flag (sticky too): it picks the sound.
                    info.newUnreadMentionDirect = c.unreadMentionDirect
                        && !oldUnreadMentionDirect.value(c.token, false);
                    info.type = c.type;
                    info.unreadMessages = c.unreadMessages;
                    info.previousUnread = prev;
                    info.lastMessageId = c.lastMessageId;
                    info.previousLastMessageId = oldLastMessageId.value(c.token, 0);
                    info.lastMessageOwn = c.lastMessageOwn;
                    info.lastReadMessage = c.lastReadMessage;
                    emit newUnreadMessage(info);
                }
            }

            // Detect incoming calls — use persistent m_callState so two
            // overlapping refreshes (push + auto-refresh) can't both miss the
            // false→true transition.  Only emit once per transition.
            // On the first load, seed m_callState silently (don't ring for
            // calls that were already active before we started).
            bool prevCall = m_callState.value(c.token, false);
            if (c.hasCall && !prevCall && m_callStateSeeded) {
                // 0.41.8-beta — multi-device self-ring suppression. If
                // `participantInCallFlags` is non-zero, OUR own user is
                // already in this call (presumably from a sibling
                // device — our other laptop, phone, etc.). Don't ring
                // ourselves; the user is busy elsewhere AND probably
                // the one who started the call. Mirrors the upstream
                // Talk web client's behaviour and matches the
                // userId-comparison check already in CallManager's
                // signaling-based detection path (CallManager.cpp:2125).
                if (c.participantInCallFlags > 0) {
                    qInfo() << "ConversationListModel: call started in"
                            << c.displayName
                            << "but our user is already in it (flags="
                            << c.participantInCallFlags
                            << ") — not ringing self";
                } else {
                    qDebug() << "ConversationListModel: call detected in"
                             << c.displayName << "token=" << c.token;
                    emit incomingCallDetected(c.displayName, c.token, c.callFlag);
                }
            }
            m_callState[c.token] = c.hasCall;
        }
        if (!m_callStateSeeded) m_callStateSeeded = true;

        // Prune stale call state entries for conversations no longer in the list
        QSet<QString> activeTokens;
        for (const auto &c : newConversations) activeTokens.insert(c.token);
        for (auto it = m_callState.begin(); it != m_callState.end(); ) {
            if (!activeTokens.contains(it.key())) it = m_callState.erase(it);
            else ++it;
        }

        // Update model — use beginResetModel only when structure changes
        int oldSize = m_conversations.size();
        int newSize = newConversations.size();

        if (oldSize == newSize) {
            // Same count — just update data in-place (fast, no delegate destruction)
            m_conversations = newConversations;
            if (newSize > 0)
                emit dataChanged(index(0), index(newSize - 1));
        } else {
            // Count changed — must reset (rare: conversation added/removed)
            beginResetModel();
            m_conversations = newConversations;
            endResetModel();
        }
        emit countChanged();
        takeRoomStatuses();
        fetchUserStatuses();

        if (m_totalUnread != newTotalUnread) {
            m_totalUnread = newTotalUnread;
            emit totalUnreadChanged();
        }
        reclassifySilenced();
        m_backgroundFailed.clear();
        refreshBackgroundTopicMuted();
        emit listRefreshed();
    });
}

void ConversationListModel::setDebugRoomRule(const talq::debuglog::HideRule &rule)
{
    if (rule == m_debugRoomRule)
        return;
    m_debugRoomRule = rule;
    if (m_api && m_api->isAuthenticated())
        refresh();
}

void ConversationListModel::takeRoomStatuses()
{
    QHash<QString, UserStatus> statuses = m_userStatuses;
    for (const auto &c : std::as_const(m_conversations)) {
        if (c.type != Conversation::OneToOne || c.name.isEmpty() || c.status.isEmpty())
            continue;
        statuses[c.name] = UserStatus{shownPresence(c.status), c.statusMessage, c.statusIcon};
    }
    applyUserStatuses(statuses);
}

void ConversationListModel::applyUserStatuses(const QHash<QString, UserStatus> &statuses)
{
    if (statuses == m_userStatuses)
        return;
    m_userStatuses = statuses;
    if (!m_conversations.isEmpty())
        emit dataChanged(index(0), index(m_conversations.size() - 1),
                         {UserStatusRole, UserStatusMessageRole, UserStatusIconRole});
}

void ConversationListModel::fetchUserStatuses()
{
    m_api->getArray("apps/user_status/api/v1/statuses",
        [this](bool ok, const QJsonArray &data, int) {
            // Empty = the server does not give this list out (see refresh()), not "nobody is there":
            // the user's own status alone would be in it. Keep what the room list said.
            if (!ok || data.isEmpty()) return;
            QHash<QString, UserStatus> statuses;
            for (const auto &val : data) {
                QJsonObject o = val.toObject();
                UserStatus u;
                u.state   = shownPresence(o.value("status").toString());
                u.message = o.value("message").toString();
                u.icon    = o.value("icon").toString();
                statuses[o.value("userId").toString()] = u;
            }
            applyUserStatuses(statuses);
        });
}

void ConversationListModel::refreshUserStatuses()
{
    fetchUserStatuses();
}

int ConversationListModel::conversationTypeForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations) {
        if (c.token == token) return c.type;
    }
    return 0;
}

int ConversationListModel::attributesForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations) {
        if (c.token == token) return c.attributes;
    }
    return 0;
}

QStringList ConversationListModel::tagIdsForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations) {
        if (c.token == token) return c.tagIds;
    }
    return {};
}

void ConversationListModel::startAutoRefresh()
{
    m_autoRefreshTimer.start();
    m_statusPollTimer.start();
}

void ConversationListModel::stopAutoRefresh()
{
    m_autoRefreshTimer.stop();
    m_statusPollTimer.stop();
}

void ConversationListModel::forgetAccount()
{
    stopAutoRefresh();
    m_loadWatchdog.stop();
    m_pendingRefresh = false;
    if (m_loading) {
        m_loading = false;
        emit loadingChanged();
    }
    m_callStateSeeded = false;         // before the reset, as in takeAccount()
    beginResetModel();
    m_conversations.clear();
    endResetModel();
    m_callState.clear();
    m_userStatuses.clear();
    m_readAnsweredAt.clear();
    m_hiddenTokens.clear();
    m_totalUnread = 0;
    emit totalUnreadChanged();
    emit countChanged();
}

void ConversationListModel::takeAccount(const ConversationListModel *from)
{
    forgetAccount();
    if (!from || !from->m_callStateSeeded) return;
    m_callState = from->m_callState;
    m_userStatuses = from->m_userStatuses;
    m_hiddenTokens = from->m_hiddenTokens;
    m_callStateSeeded = true;          // before the reset: who draws the list asks loadedOnce() in it
    beginResetModel();
    m_conversations = from->m_conversations;
    endResetModel();
    recountUnread();
    emit countChanged();
}

QString ConversationListModel::tokenAt(int index) const
{
    if (index >= 0 && index < m_conversations.size())
        return m_conversations[index].token;
    return {};
}

int ConversationListModel::indexOfToken(const QString &token) const
{
    for (int i = 0; i < m_conversations.size(); ++i) {
        if (m_conversations[i].token == token)
            return i;
    }
    return -1;
}

void ConversationListModel::clearUnreadForToken(const QString &token)
{
    int i = indexOfToken(token);
    if (i < 0 || m_conversations[i].unreadMessages == 0) return;

    m_totalUnread = qMax(0, m_totalUnread - countedUnreadOf(m_conversations[i]));
    m_conversations[i].unreadMessages = 0;
    m_conversations[i].unreadMention = false;
    // Cleared with unreadMention: the next refresh compares against this value, and a stale true
    // would hide the flag turning on again, so a later mention would not play the Direct sound.
    m_conversations[i].unreadMentionDirect = false;
    m_silencedUnread.remove(token);
    m_localUnread.remove(token);
    emit dataChanged(index(i), index(i), {UnreadCountRole, MutedUnreadRole, UnreadMentionRole,
                                          UnreadMentionDirectRole});
    emit totalUnreadChanged();
}

void ConversationListModel::markReadAt(const QString &token, int lastReadMessageId)
{
    int i = indexOfToken(token);
    if (i < 0) return;
    bool changed = false;
    // What this chat adds to the total is judged BEFORE the read marker moves: the silenced-unread
    // figure is tied to the marker, so afterwards it would not be applied and the full number would be
    // taken off a total that only held the counted part.
    const int counted = countedUnreadOf(m_conversations[i]);
    if (lastReadMessageId > m_conversations[i].lastReadMessage) {
        m_conversations[i].lastReadMessage = lastReadMessageId;
        changed = true;
    }
    if (m_conversations[i].unreadMessages > 0) {
        m_totalUnread = qMax(0, m_totalUnread - counted);
        m_conversations[i].unreadMessages = 0;
        m_conversations[i].unreadMention = false;
        m_conversations[i].unreadMentionDirect = false;   // as in clearUnreadForToken
        m_silencedUnread.remove(token);
        m_localUnread.remove(token);
        changed = true;
        emit totalUnreadChanged();
    }
    if (changed) {
        emit dataChanged(index(i), index(i), {UnreadCountRole, MutedUnreadRole, UnreadMentionRole,
                                              UnreadMentionDirectRole});
    }
}

void ConversationListModel::applyReadAnswer(const QString &token, const QJsonObject &room,
                                            int postedId)
{
    // A list already out may have been built before this read: it must not undo it.
    m_readAnsweredAt.insert(token, m_refreshSeq);
    if (!room.contains(QStringLiteral("unreadMessages"))) {
        markReadAt(token, room.value(QStringLiteral("lastReadMessage")).toInt(postedId));
        return;
    }
    const int i = indexOfToken(token);
    if (i < 0) return;
    Conversation &c = m_conversations[i];
    // The server stores exactly the id posted, so that is its marker if the answer leaves it out.
    c.lastReadMessage = room.value(QStringLiteral("lastReadMessage")).toInt(postedId);
    c.unreadMessages = room.value(QStringLiteral("unreadMessages")).toInt();
    c.unreadMention = room.value(QStringLiteral("unreadMention")).toBool();
    c.unreadMentionDirect = room.value(QStringLiteral("unreadMentionDirect")).toBool(false);
    emit dataChanged(index(i), index(i), {UnreadCountRole, MutedUnreadRole, UnreadMentionRole,
                                          UnreadMentionDirectRole});
    recountUnread();
    reclassifySilenced();   // the share in silenced topics was worked out for the old marker
}

int ConversationListModel::lastReadMessageForToken(const QString &token) const
{
    int i = indexOfToken(token);
    return (i >= 0) ? m_conversations[i].lastReadMessage : 0;
}

QString ConversationListModel::userStatusForUserId(const QString &userId) const
{
    return m_userStatuses.value(userId).state;
}

QString ConversationListModel::userStatusMessageForUserId(const QString &userId) const
{
    return m_userStatuses.value(userId).message;
}

QString ConversationListModel::oneToOneTokenForUserId(const QString &userId) const
{
    if (userId.isEmpty())
        return {};
    for (const auto &c : m_conversations) {
        // A 1:1 room's `name` IS the peer's user id -- the same fact the
        // presence accessors above rely on.
        if (c.type == Conversation::OneToOne && c.name == userId)
            return c.token;
    }
    return {};
}

QString ConversationListModel::userStatusForToken(const QString &token) const
{
    for (const auto &c : m_conversations) {
        if (c.token == token)
            return m_userStatuses.value(c.name).state;
    }
    return {};
}

QString ConversationListModel::userStatusMessageForToken(const QString &token) const
{
    for (const auto &c : m_conversations) {
        if (c.token == token)
            return m_userStatuses.value(c.name).message;
    }
    return {};
}

QString ConversationListModel::userStatusIconForToken(const QString &token) const
{
    for (const auto &c : m_conversations) {
        if (c.token == token)
            return m_userStatuses.value(c.name).icon;
    }
    return {};
}

void ConversationListModel::setHasTopics(const QString &token, bool has)
{
    int i = indexOfToken(token);
    if (i < 0 || m_conversations[i].hasTopics == has) return;

    m_conversations[i].hasTopics = has;
    emit dataChanged(index(i), index(i), {HasTopicsRole});
}

void ConversationListModel::setNotificationLevel(int idx, int level)
{
    if (idx < 0 || idx >= m_conversations.size()) return;
    QString token = m_conversations[idx].token;
    m_api->setNotificationLevel(token, level,
        [this, token, level](bool success, const QJsonObject &, int status) {
            if (!success) {
                qWarning() << "ConversationListModel: notification level" << level
                           << "refused, HTTP" << status;
                return;
            }
            int i = indexOfToken(token);
            if (i < 0) return;
            m_conversations[i].notificationLevel = level;
            emit dataChanged(index(i), index(i), {NotificationLevelRole, UnreadCountRole, MutedUnreadRole,
                                                  UnreadMentionRole, UnreadMentionDirectRole});
            // Muting (or un-muting) changes what counts toward the totals.
            recountUnread();
        });
}

void ConversationListModel::setLocalUnread(const QString &token, int lastRead, int upTo,
                                           int serverCounted, int unseen, int muted, bool mentionFree)
{
    LocalUnread lu;
    lu.lastRead = lastRead;
    lu.upTo = upTo;
    lu.serverCounted = qMax(0, serverCounted);
    lu.unseen = qMax(0, unseen);
    lu.muted = qMax(0, muted);
    lu.mentionFree = mentionFree;
    m_localUnread.insert(token, lu);
    const int i = indexOfToken(token);
    if (i >= 0)
        emit dataChanged(index(i), index(i), {UnreadCountRole, MutedUnreadRole, UnreadMentionRole,
                                              UnreadMentionDirectRole});
    recountUnread();
}

bool ConversationListModel::localUnreadOf(const Conversation &c, LocalUnread *out, int *newer) const
{
    const auto it = m_localUnread.constFind(c.token);
    // Worked out for another marker (read here or elsewhere since, or moved back): not this room's.
    if (it == m_localUnread.constEnd() || it->lastRead != c.lastReadMessage)
        return false;
    int after = 0;
    if (c.lastMessageId > it->upTo) {
        // Messages after the ones judged: what the server counts of them is its number less what
        // it counted of those. A number below that (a message was deleted) cannot be split up.
        if (c.unreadMessages < it->serverCounted)
            return false;
        after = c.unreadMessages - it->serverCounted;
    }
    *out = it.value();
    *newer = after;
    return true;
}

bool ConversationListModel::shownMentionOf(const Conversation &c, bool direct) const
{
    if (!(direct ? c.unreadMentionDirect : c.unreadMention))
        return false;
    LocalUnread lu;
    int newer = 0;
    // Every message that could have set it was judged, and none of them is unseen here.
    if (localUnreadOf(c, &lu, &newer) && lu.mentionFree && c.lastMessageId <= lu.upTo)
        return false;
    return true;
}

void ConversationListModel::splitNewer(const Conversation &c, const LocalUnread &lu, int newer,
                                       int *newerSilenced, int *newerOwn) const
{
    *newerSilenced = newer > 0 ? qMin(newer, silencedNewerThan(c, lu.upTo)) : 0;
    *newerOwn = newer > 0 ? qMin(newer - *newerSilenced, ownNewerThan(c, lu.upTo)) : 0;
}

int ConversationListModel::countedUnreadOf(const Conversation &c) const
{
    LocalUnread lu;
    int newer = 0;
    if (localUnreadOf(c, &lu, &newer)) {
        // Only what is from others and not seen here (and what came after it, as counted). The
        // muted part is the silenced topics' share, as silencedUnreadOf is otherwise. What came after
        // the local figure (often while the chat was closed) is split by the silenced messages' ids;
        // without that it all stayed in the coloured number until the chat was opened again. The
        // user's own posts among it (written on another device) are split off the same way.
        int newerSilenced = 0, newerOwn = 0;
        splitNewer(c, lu, newer, &newerSilenced, &newerOwn);
        return talq::toastgate::countedUnread(c.notificationLevel, lu.unseen + lu.muted + newer,
                                              m_countMutedChats, lu.muted + newerSilenced, newerOwn);
    }
    return talq::toastgate::countedUnread(c.notificationLevel, c.unreadMessages, m_countMutedChats,
                                          silencedUnreadOf(c), ownUnreadOf(c));
}

int ConversationListModel::mutedUnreadOf(const Conversation &c) const
{
    LocalUnread lu;
    int newer = 0;
    // The unread of its muted topics as the topic strip counts them (per-topic seen points), when
    // the room's own number lost them: the room marker passed them (before 1.0.10 a Never topic did
    // not hold it). The larger figure wins, so a message both still count is not shown twice. Not
    // while muted chats and topics are counted in the coloured number.
    const int topicMuted = m_countMutedChats ? 0
        : m_topicMutedUnread.value(c.token, m_backgroundTopicMutedUnread.value(c.token, 0));
    // The user's own messages are in neither number.
    if (localUnreadOf(c, &lu, &newer)) {
        int newerSilenced = 0, newerOwn = 0;
        splitNewer(c, lu, newer, &newerSilenced, &newerOwn);
        return qMax(talq::toastgate::mutedUnread(lu.unseen + lu.muted + newer, newerOwn, countedUnreadOf(c)),
                    topicMuted);
    }
    return qMax(talq::toastgate::mutedUnread(c.unreadMessages, ownUnreadOf(c), countedUnreadOf(c)),
                topicMuted);
}

void ConversationListModel::setTopicMutedUnread(const QString &token, int count)
{
    if (token.isEmpty()) return;
    if (count < 0) {
        m_topicMutedUnread.remove(token);
        m_backgroundTopicMutedUnread.remove(token);
        m_backgroundChecked.remove(token);
        m_backgroundFailed.remove(token);
        const int i = indexOfToken(token);
        if (i >= 0) emit dataChanged(index(i), index(i), {MutedUnreadRole});
        refreshBackgroundTopicMuted();
        return;
    }
    count = qMax(0, count);
    if (m_topicMutedUnread.contains(token) && m_topicMutedUnread.value(token) == count) return;
    m_topicMutedUnread.insert(token, count);
    const int i = indexOfToken(token);
    if (i >= 0)
        emit dataChanged(index(i), index(i), {MutedUnreadRole});
}

// The room list has no reliable topics flag until a room has been opened. Probe every room once,
// then repeat when its newest message changes. Only rooms with a Never topic need a message page.
void ConversationListModel::refreshBackgroundTopicMuted()
{
    if (!m_api || !m_threads || !m_threads->threadsCapable()) return;
    constexpr int kMaxInFlight = 3;
    for (const Conversation &c : m_conversations) {
        if (m_backgroundInFlight.size() >= kMaxInFlight) break;
        if (m_backgroundInFlight.contains(c.token) || m_backgroundFailed.contains(c.token)
            || (m_backgroundChecked.contains(c.token)
                && m_backgroundChecked.value(c.token) == c.lastMessageId))
            continue;
        // A room that changed keeps its last figure until the new one lands (no blink).
        const QString token = c.token;
        const int lastMsg = c.lastMessageId;
        const int gen = m_silencedGen;
        m_backgroundChecked.insert(token, lastMsg);
        m_backgroundInFlight.insert(token);
        QPointer<ConversationListModel> guard(this);
        m_api->fetchRecentThreads(token, 50,
            [guard, token, lastMsg, gen](bool ok, const QJsonArray &list, int) {
                if (!guard || guard->m_silencedGen != gen) return;
                auto finish = [guard, token]() {
                    guard->m_backgroundInFlight.remove(token);
                    QTimer::singleShot(0, guard.data(), [guard]() {
                        if (guard) guard->refreshBackgroundTopicMuted();
                    });
                };
                if (!ok) {
                    guard->m_backgroundChecked.remove(token);
                    guard->m_backgroundFailed.insert(token);
                    finish();
                    return;
                }
                if (!list.isEmpty()) guard->setHasTopics(token, true);
                const QString key = talq::topiclevels::levelsKey(guard->m_api->user(), token);
                const auto known = talq::topiclevels::loadLevels(key);
                const auto listed = talq::topiclevels::listedFromThreadsRecent(list);
                bool changed = false;
                const auto levels = talq::topiclevels::applyServer(known, listed, &changed);
                if (changed) {
                    talq::topiclevels::saveLevels(key, levels);
                    guard->noteTopicLevelsChanged(token);
                }
                const QSet<int> silenced = talq::topiclevels::silencedIds(levels);
                const int i = guard->indexOfToken(token);
                if (i < 0 || guard->m_conversations[i].lastMessageId != lastMsg) {
                    finish();
                    return;
                }
                if (silenced.isEmpty()) {
                    guard->m_backgroundTopicMutedUnread.remove(token);
                    emit guard->dataChanged(guard->index(i), guard->index(i), {MutedUnreadRole});
                    finish();
                    return;
                }
                guard->m_api->fetchLatestMessages(token, 100,
                    [guard, token, lastMsg, gen, silenced, finish](bool pageOk, const QJsonArray &page, int) {
                        if (!guard || guard->m_silencedGen != gen) return;
                        const int row = guard->indexOfToken(token);
                        if (!pageOk) {
                            guard->m_backgroundChecked.remove(token);
                            guard->m_backgroundFailed.insert(token);
                        }
                        if (pageOk && row >= 0 && guard->m_conversations[row].lastMessageId == lastMsg
                            && guard->silencedTopicsFor(token) == silenced) {
                            const auto seen = guard->m_threads->seenFloors(token);
                            // A topic never seen on this device counts from the room's read marker,
                            // as the topic strip seeds it when the room is first opened here.
                            const int roomRead = guard->m_conversations[row].lastReadMessage;
                            const QString me = guard->m_selfUserId.isEmpty() ? guard->m_api->davUser()
                                                                              : guard->m_selfUserId;
                            int unread = 0;
                            for (const QJsonValue &v : page) {
                                const QJsonObject m = v.toObject();
                                const int id = m.value(QLatin1String("id")).toInt();
                                const int threadId = m.value(QLatin1String("threadId")).toInt();
                                if (id <= 0 || (lastMsg > 0 && id > lastMsg)
                                    || !m.value(QLatin1String("isThread")).toBool()
                                    || !silenced.contains(threadId))
                                    continue;
                                const auto sp = seen.find(threadId);
                                if (id <= (sp != seen.end() ? sp->second : roomRead))
                                    continue;
                                const QString type = m.value(QLatin1String("messageType")).toString();
                                if ((type != QLatin1String("comment") && type != QLatin1String("voice-message"))
                                    || !m.value(QLatin1String("systemMessage")).toString().isEmpty())
                                    continue;
                                if (talq::isOwnMessage(m, me))
                                    continue;
                                ++unread;
                            }
                            guard->m_backgroundTopicMutedUnread.insert(token, unread);
                            emit guard->dataChanged(guard->index(row), guard->index(row), {MutedUnreadRole});
                        }
                        finish();
                    });
            });
    }
}

const ConversationListModel::SilencedUnread *ConversationListModel::walkFigureOf(const Conversation &c) const
{
    if (c.unreadMessages <= 0)
        return nullptr;
    const auto it = m_silencedUnread.constFind(c.token);
    if (it == m_silencedUnread.constEnd())
        return nullptr;
    // Valid only for the read position it was worked out at, and only while the unread has not
    // shrunk below what it was worked out for. Anything else (the chat was read, or partly read,
    // elsewhere) and the figure is not applied: showing the full number for a moment is safe,
    // hiding a message that is not silenced (or not ours) is not.
    if (it->lastRead != c.lastReadMessage || c.unreadMessages < it->forUnread)
        return nullptr;
    // The same unread count but another newest message: one was deleted and another arrived, so the
    // figure may no longer fit. (A larger unread keeps the old figure as a lower bound until the
    // next answer, which can only leave the number a little high.)
    if (c.unreadMessages == it->forUnread && c.lastMessageId != it->lastMsg)
        return nullptr;
    return &it.value();
}

int ConversationListModel::silencedUnreadOf(const Conversation &c) const
{
    if (m_countMutedChats)
        return 0;
    const SilencedUnread *w = walkFigureOf(c);
    return w ? qMin(w->silenced, c.unreadMessages) : 0;
}

int ConversationListModel::silencedNewerThan(const Conversation &c, int afterId) const
{
    if (silencedUnreadOf(c) <= 0)          // its validity rules
        return 0;
    const SilencedUnread *w = walkFigureOf(c);
    int n = 0;
    for (int id : w->ids)
        if (id > afterId)
            ++n;
    return n;
}

int ConversationListModel::ownUnreadOf(const Conversation &c) const
{
    const SilencedUnread *w = walkFigureOf(c);
    return w ? qMin(w->own, c.unreadMessages) : 0;
}

int ConversationListModel::ownNewerThan(const Conversation &c, int afterId) const
{
    const SilencedUnread *w = walkFigureOf(c);
    if (!w)
        return 0;
    int n = 0;
    for (int id : w->ownIds)
        if (id > afterId)
            ++n;
    return n;
}

QSet<int> ConversationListModel::silencedTopicsFor(const QString &token) const
{
    const auto it = m_silencedTopicsCache.constFind(token);
    if (it != m_silencedTopicsCache.constEnd())
        return it.value();
    const QSet<int> ids = talq::topiclevels::silencedIds(talq::topiclevels::loadLevels(
        talq::topiclevels::levelsKey(m_api ? m_api->user() : QString(), token)));
    m_silencedTopicsCache.insert(token, ids);
    return ids;
}

void ConversationListModel::topicsSeenChanged(const QString &token)
{
    // The background figure was counted from the old seen points; an answer still on its way reads
    // the new ones when it lands (seenFloors is asked then).
    m_backgroundTopicMutedUnread.remove(token);
    if (!m_backgroundInFlight.contains(token))
        m_backgroundChecked.remove(token);
    const int i = indexOfToken(token);
    if (i >= 0)
        emit dataChanged(index(i), index(i), {MutedUnreadRole});
    refreshBackgroundTopicMuted();
}

int ConversationListModel::mutedUnreadForToken(const QString &token) const
{
    const int i = indexOfToken(token);
    return i < 0 ? 0 : mutedUnreadOf(m_conversations[i]);
}

void ConversationListModel::noteTopicLevelsChanged(const QString &token)
{
    m_silencedTopicsCache.remove(token);
    m_silencedUnread.remove(token);          // worked out for the old set
    m_backgroundTopicMutedUnread.remove(token);
    if (!m_backgroundInFlight.contains(token))
        m_backgroundChecked.remove(token);
    const int i = indexOfToken(token);
    if (i >= 0)
        emit dataChanged(index(i), index(i), {UnreadCountRole, MutedUnreadRole, UnreadMentionRole, UnreadMentionDirectRole});
    recountUnread();
    reclassifySilenced();
    refreshBackgroundTopicMuted();
}

void ConversationListModel::fetchUnreadWindow(const QString &token, int lastRead, int unread,
                                              ApiClient::ArrayCallback done)
{
    static constexpr int kPage = 200;   // Talk's largest page (static: used inside the lambdas)
    struct Walk {
        QJsonArray rows;
        std::function<void(bool, const QJsonArray &, int)> step;
    };
    auto walk = std::make_shared<Walk>();
    QPointer<ConversationListModel> guard(this);
    // The step holds the walk only weakly; each request's callback holds it strongly, so the walk
    // lives as long as a request for it is out and goes with the last one.
    std::weak_ptr<Walk> weak = walk;
    const int firstLimit = qBound(20, unread * 2 + 10, kPage);
    auto request = [guard, token](int beforeId, int limit, std::shared_ptr<Walk> w) {
        auto cb = [w](bool ok, const QJsonArray &page, int status) { w->step(ok, page, status); };
        if (beforeId <= 0)
            guard->m_api->fetchLatestMessages(token, limit, cb);
        else
            guard->m_api->fetchMessagesBefore(token, beforeId, limit, cb);
    };
    walk->step = [guard, weak, lastRead, done, request, firstLimit](bool ok, const QJsonArray &page, int status) {
        auto w = weak.lock();
        if (!guard || !w) return;
        const bool first = w->rows.isEmpty();
        if (!ok) {
            // The first page failing is a failure; a later one (304 at the room's start included)
            // ends the walk with what was read.
            if (first) done(false, {}, status);
            else done(true, w->rows, 200);
            return;
        }
        int oldest = 0;
        for (const QJsonValue &v : page) {
            w->rows.append(v);
            const int id = v.toObject().value(QLatin1String("id")).toInt();
            if (id > 0 && (oldest == 0 || id < oldest))
                oldest = id;
        }
        const int asked = first ? firstLimit : kPage;
        const bool reachedMarker = lastRead > 0 && oldest > 0 && oldest <= lastRead;
        const bool roomStart = page.size() < asked || oldest <= 0;
        const int room = kUnreadWindowCap - int(w->rows.size());
        if (reachedMarker || roomStart || room <= 0) {
            done(true, w->rows, 200);
            return;
        }
        request(oldest, qMin(kPage, room), w);
    };
    request(0, firstLimit, walk);
}

// After the list was replaced: for every chat that has a silenced topic and unread messages, make sure
// the figure of how many of them are in silenced topics is up to date, and ask for it if not. One read
// of the chat's newest messages (setReadMarker=0: nothing is marked read), only for a chat whose unread
// or silenced topics changed since the last answer. The same walk counts the user's OWN messages after
// the marker (the server's unread includes them; they are held behind a marker kept back while silenced
// topics have unread, here or on another device), and the shown numbers leave those out too. So every
// room with unread is walked, once per change of its unread, marker or newest message.
void ConversationListModel::reclassifySilenced()
{
    constexpr qint64 kReverifyMs = 3 * 60 * 1000;   // how long a figure above 0 is believed unasked
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    bool dropped = false;
    for (const Conversation &c : m_conversations) {
        QSet<int> topics;
        if (!m_countMutedChats && c.unreadMessages > 0 && c.notificationLevel != 3)
            topics = silencedTopicsFor(c.token);
        const auto have = m_silencedUnread.constFind(c.token);
        // The user's own posts may lie after the marker (written on another device while the
        // marker was held back, or before someone else answered), and the server counts them as
        // unread. Every room with unread is walked once per change of its unread, marker or newest
        // message, whatever its level or the "count muted" setting (own posts count nowhere): a
        // small page per new message, against an own post showing in the coloured number.
        const bool ownWatch = c.unreadMessages > 0;
        if (topics.isEmpty() && !ownWatch) {
            // Nothing to leave out here (or nothing unread): forget the old figure.
            if (m_silencedUnread.remove(c.token) > 0)
                dropped = true;
            continue;
        }
        const QString key = talq::topiclevels::topicsKey(topics);
        if (have != m_silencedUnread.constEnd() && have->forUnread == c.unreadMessages
            && have->lastRead == c.lastReadMessage && have->lastMsg == c.lastMessageId
            && have->topicsKey == key
            && (have->silenced == 0 || nowMs - have->verifiedAtMs < kReverifyMs))
            continue;                                   // up to date
        if (m_silencedInFlight.contains(c.token))
            continue;                                   // its answer will say; the next refresh re-checks
        m_silencedInFlight.insert(c.token);

        // Every unread message is judged, read back to the room's marker (fetchUnreadWindow, at most
        // kUnreadWindowCap rows). Judging only the newest 50 left a room with 96 unread, all in
        // Never topics, showing 44 in its coloured number. Past the cap the older ones stay counted.
        const int wanted = c.unreadMessages;
        QPointer<ConversationListModel> guard(this);
        const QString token = c.token;
        const int unread = c.unreadMessages;
        const int lastRead = c.lastReadMessage;
        const int lastMsg = c.lastMessageId;
        const int gen = m_silencedGen;
        fetchUnreadWindow(token, lastRead, unread,
            [guard, token, unread, lastRead, lastMsg, gen, topics, wanted](bool ok, const QJsonArray &page, int) {
                if (!guard || guard->m_silencedGen != gen) return;   // gone, or another account since
                if (!ok) { guard->m_silencedInFlight.remove(token); return; }   // retried on the next refresh
                const QString me = guard->m_selfUserId.isEmpty() ? guard->m_api->davUser()
                                                                  : guard->m_selfUserId;
                // The answer is applied only if the chat is still the way it was asked about: it may
                // have been read (here or elsewhere) while the request was out.
                auto stillCurrent = [guard, token, lastRead]() {
                    const int i = guard->indexOfToken(token);
                    return i >= 0 && guard->m_conversations[i].unreadMessages > 0
                           && guard->m_conversations[i].lastReadMessage == lastRead;
                };
                // The user's own messages after the marker (another device's posts while the marker is
                // held back): the server's unread counts them, the shown numbers leave them out.
                QVector<int> ownIds;
                const int own = talq::toastgate::ownUnreadCount(page, me, lastRead, lastMsg, &ownIds);
                // `keyIds` is the silenced set the figure is keyed by (what the next refresh compares).
                auto apply = [guard, token, unread, lastRead, lastMsg, own, ownIds](const QSet<int> &keyIds,
                                                                                    int silenced,
                                                                                    const QVector<int> &ids) {
                    SilencedUnread su;
                    su.forUnread = unread;
                    su.lastRead = lastRead;
                    su.lastMsg = lastMsg;
                    su.topicsKey = talq::topiclevels::topicsKey(keyIds);
                    su.silenced = silenced;
                    su.ids = ids;
                    su.own = own;
                    su.ownIds = ownIds;
                    su.verifiedAtMs = QDateTime::currentMSecsSinceEpoch();
                    guard->m_silencedUnread.insert(token, su);
                    const int i = guard->indexOfToken(token);
                    if (i >= 0)
                        emit guard->dataChanged(guard->index(i), guard->index(i),
                                                {UnreadCountRole, MutedUnreadRole, UnreadMentionRole, UnreadMentionDirectRole});
                    guard->recountUnread();
                };
                const int n = talq::toastgate::silencedUnreadCount(page, me, wanted, topics, lastMsg,
                                                                   nullptr, lastRead);
                if (n == 0) {
                    guard->m_silencedInFlight.remove(token);
                    if (stillCurrent()) apply(topics, 0, {});
                    return;
                }
                // Something would be left out of the chat's number, and the level that says so was
                // learned when this chat was last open: it may have been changed since, on another
                // device. Ask the server and use ITS word before hiding anything.
                guard->m_api->fetchRecentThreads(token, 50,
                    [guard, token, gen, page, me, wanted, lastRead, lastMsg, stillCurrent, apply](bool ok2, const QJsonArray &list, int) {
                        if (!guard || guard->m_silencedGen != gen) return;
                        guard->m_silencedInFlight.remove(token);
                        if (!ok2) return;           // unverified: the full number stays, retried later
                        const QString key = talq::topiclevels::levelsKey(guard->m_api->user(), token);
                        const talq::topiclevels::Levels known = talq::topiclevels::loadLevels(key);
                        const talq::topiclevels::Levels listed = talq::topiclevels::listedFromThreadsRecent(list);
                        bool changed = false;
                        const talq::topiclevels::Levels now = talq::topiclevels::applyServer(known, listed, &changed);
                        if (changed)
                            talq::topiclevels::saveLevels(key, now);
                        const QSet<int> ids = talq::topiclevels::silencedIds(now);
                        guard->m_silencedTopicsCache.insert(token, ids);
                        // Only a topic the SERVER's list shows as silenced is left out of the number.
                        // The list holds the ~50 most recently active topics and an unread message can
                        // be older than that: a topic it does not show keeps its messages counted (too
                        // high is safe; a stale local "silenced" must not hide a message).
                        QSet<int> confirmed;
                        for (auto it = listed.constBegin(); it != listed.constEnd(); ++it)
                            if (it.value() == 3)
                                confirmed.insert(it.key());
                        if (stillCurrent()) {
                            QVector<int> silencedIds;
                            const int n2 = talq::toastgate::silencedUnreadCount(page, me, wanted, confirmed,
                                                                                lastMsg, &silencedIds, lastRead);
                            apply(ids, n2, silencedIds);
                        }
                    });
            });
    }
    if (dropped) {
        if (!m_conversations.isEmpty())
            emit dataChanged(index(0), index(m_conversations.size() - 1),
                             {UnreadCountRole, MutedUnreadRole, UnreadMentionRole, UnreadMentionDirectRole});
        recountUnread();
    }
}

int ConversationListModel::rawUnreadAt(int idx) const
{
    if (idx < 0 || idx >= m_conversations.size()) return 0;
    return m_conversations[idx].unreadMessages;
}

void ConversationListModel::recountUnread()
{
    int total = 0;
    for (const Conversation &c : m_conversations)
        total += countedUnreadOf(c);
    if (total == m_totalUnread) return;
    m_totalUnread = total;
    emit totalUnreadChanged();
}

void ConversationListModel::setCountMutedChats(bool on)
{
    if (m_countMutedChats == on) return;
    m_countMutedChats = on;
    if (!m_conversations.isEmpty())
        emit dataChanged(index(0), index(m_conversations.size() - 1),
                         {UnreadCountRole, MutedUnreadRole, UnreadMentionRole, UnreadMentionDirectRole});
    recountUnread();
    reclassifySilenced();    // off: the figures are needed again; on: they are dropped
}

// --- 0.65.3 ---------------------------------------------------------------

// Re-apply Conversation::operator< in place. A full model reset rather than a
// dataChanged: favouriting moves the row to the top of the list, and the
// sidebar's selection is index-based, so anything cheaper would leave the
// painted order and the model disagreeing until the next poll.
void ConversationListModel::resort()
{
    beginResetModel();
    std::sort(m_conversations.begin(), m_conversations.end());
    endResetModel();
}

bool ConversationListModel::favoriteAt(int idx) const
{
    if (idx < 0 || idx >= m_conversations.size()) return false;
    return m_conversations[idx].favorite;
}

void ConversationListModel::setFavorite(int idx, bool favorite)
{
    if (idx < 0 || idx >= m_conversations.size()) return;
    const QString token = m_conversations[idx].token;
    m_api->setFavorite(token, favorite,
        [this, token, favorite](bool success, const QJsonObject &, int) {
            if (!success) return;
            const int i = indexOfToken(token);
            if (i < 0) return;
            m_conversations[i].favorite = favorite;
            // Favourites sort to the top (Conversation::operator<), so the row
            // does not merely repaint — it MOVES. Re-sorting through the same
            // path the refresh uses keeps the list ordered without waiting for
            // the next poll, which would otherwise leave the star set but the
            // row still sitting in its old position.
            resort();
        });
}

QString ConversationListModel::displayNameForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations) {
        if (c.token == token) return c.displayName;
    }
    return {};
}

bool ConversationListModel::archivedAt(int idx) const
{
    if (idx < 0 || idx >= m_conversations.size()) return false;
    return m_conversations[idx].archived;
}

void ConversationListModel::setArchived(int idx, bool archived)
{
    if (idx < 0 || idx >= m_conversations.size()) return;
    const QString token = m_conversations[idx].token;
    m_api->setArchived(token, archived,
        [this, token, archived](bool ok, const QJsonObject &, int) {
            if (!ok) return;
            const int i = indexOfToken(token);
            if (i < 0) return;
            m_conversations[i].archived = archived;
            // Archiving REMOVES the row from the default list, so this is a
            // structural change, not a repaint -- reset so the sidebar rebuilds
            // its visible set rather than leaving a row it should no longer show.
            resort();
        });
}

// Archiving hides a chat from every normal view, which is right for one the user is done with and
// wrong for one they have just written in. Done at once on the local list, so the chat is back in the
// list the moment they send; the server is told in the same breath. If it refuses, the chat really is
// still archived there and the list says so again. A refresh that lands before the server has
// processed the request can bring the old state back for a moment: the next send, or the next
// refresh, settles it.
void ConversationListModel::unarchiveIfArchived(const QString &token)
{
    const int i = indexOfToken(token);
    if (i < 0 || !m_conversations[i].archived)
        return;
    m_conversations[i].archived = false;
    resort();
    QPointer<ConversationListModel> guard(this);
    m_api->setArchived(token, false, [guard, token](bool ok, const QJsonObject &, int) {
        if (!guard || ok)
            return;
        const int j = guard->indexOfToken(token);
        if (j < 0)
            return;
        guard->m_conversations[j].archived = true;      // the server kept it archived
        guard->resort();
    });
}

bool ConversationListModel::importantAt(int idx) const
{
    if (idx < 0 || idx >= m_conversations.size()) return false;
    return m_conversations[idx].important;
}

void ConversationListModel::setImportant(int idx, bool important)
{
    if (idx < 0 || idx >= m_conversations.size()) return;
    const QString token = m_conversations[idx].token;
    m_api->setImportant(token, important,
        [this, token, important](bool ok, const QJsonObject &, int) {
            if (!ok) return;
            const int i = indexOfToken(token);
            if (i < 0) return;
            m_conversations[i].important = important;
            emit dataChanged(index(i), index(i), {ImportantRole});
        });
}

bool ConversationListModel::callRingsForToken(const QString &token) const
{
    const int i = indexOfToken(token);
    if (i < 0 || m_conversations[i].type == Conversation::OneToOne) return true;
    return m_conversations[i].notificationCalls && m_conversations[i].notificationLevel != 3;
}

bool ConversationListModel::notificationCallsAt(int idx) const
{
    if (idx < 0 || idx >= m_conversations.size()) return true;
    return m_conversations[idx].notificationCalls;
}

void ConversationListModel::setNotificationCalls(int idx, bool notify)
{
    if (idx < 0 || idx >= m_conversations.size()) return;
    const QString token = m_conversations[idx].token;
    m_api->setNotificationCalls(token, notify,
        [this, token, notify](bool success, const QJsonObject &, int) {
            if (!success) return;
            const int i = indexOfToken(token);
            if (i < 0) return;
            m_conversations[i].notificationCalls = notify;
        });
}

bool ConversationListModel::canStartCallForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations) {
        // Default TRUE for an unknown token: the caller should offer the
        // action and let the server rule on it, which is what TalQ did before
        // this was readable at all.
        if (c.token == token) return c.canStartCall;
    }
    return true;
}

int ConversationListModel::callRecordingForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations) {
        if (c.token == token) return c.callRecording;
    }
    return 0;
}

int ConversationListModel::sipEnabledForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations) {
        if (c.token == token) return c.sipEnabled;
    }
    return 0;
}

QString ConversationListModel::attendeePinForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations) {
        if (c.token == token) return c.attendeePin;
    }
    return {};
}

int ConversationListModel::participantTypeForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations) {
        if (c.token == token) return c.participantType;
    }
    return 0;
}

bool ConversationListModel::conversationForToken(const QString &token, Conversation *out) const
{
    for (const Conversation &c : m_conversations) {
        if (c.token == token) {
            if (out) *out = c;
            return true;
        }
    }
    return false;
}

bool ConversationListModel::isSensitiveForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations)
        if (c.token == token) return isSensitiveRoom(c);
    return false;
}

int ConversationListModel::notificationLevelForToken(const QString &token) const
{
    for (const Conversation &c : m_conversations)
        if (c.token == token) return c.notificationLevel;
    return 0;
}

void ConversationListModel::updateLastMessage(const QString &token, const QString &author, const QString &text)
{
    int i = indexOfToken(token);
    if (i < 0) return;
    // A sensitive (and so every classified) room: the server leaves the last
    // message out of the room list on purpose. Filling it back in from the live
    // chat would put the text on the sidebar row, where anyone looking at the
    // screen reads it.
    if (isSensitiveRoom(m_conversations[i])) return;
    m_conversations[i].lastMessageText = text;
    m_conversations[i].lastMessageAuthor = author;
    emit dataChanged(index(i), index(i), {LastMessageRole, LastAuthorRole});
}

QSet<QString> ConversationListModel::oneToOnePartnerIds() const
{
    QSet<QString> ids;
    for (const Conversation &c : m_conversations)
        if (c.type == Conversation::OneToOne && !c.name.isEmpty())
            ids.insert(c.name);
    return ids;
}
