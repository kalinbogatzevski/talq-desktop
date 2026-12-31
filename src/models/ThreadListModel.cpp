#include "ThreadListModel.h"
#include "models/ConversationListModel.h"
#include "models/Conversation.h"
#include "core/TopicLevelStore.h"
#include "core/TopicOpenPolicy.h"
#include "core/TopicSeenSyncLogic.h"
#include <QGuiApplication>
#include <QJsonObject>
#include <QUrlQuery>
#include <QPointer>
#include <QSettings>
#include <QSet>
#include <QStringList>
#include <algorithm>
#include <climits>
#include <memory>

namespace {

// `account`: "" for the first account, "<slot>/" for another (core/Accounts.h): two of them can be in the same chat.
// What is saved for room `token` (see loadTopicSeen and loadHiddenTopics): per topic the newest
// message seen in it here ("threadId:seenId" pairs, 0 being General), and the topics hidden here.
QHash<int, int> savedTopicSeen(const QString &account, const QString &token)
{
    QHash<int, int> out;
    if (token.isEmpty()) return out;
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    const QStringList pairs =
        s.value(QStringLiteral("Topics/seen/") + account + token).toStringList();
    for (const QString &pair : pairs) {
        const int colon = pair.indexOf(QLatin1Char(':'));
        if (colon <= 0) continue;
        bool okT = false, okS = false;
        const int tid  = pair.left(colon).toInt(&okT);
        const int seen = pair.mid(colon + 1).toInt(&okS);
        // tid 0 is General's seen point (see m_topicSeen).
        if (okT && okS && tid >= 0 && seen > 0)
            out.insert(tid, seen);
    }
    return out;
}

void writeTopicSeen(const QString &account, const QString &token, const QHash<int, int> &seen)
{
    QStringList pairs;
    for (auto it = seen.cbegin(); it != seen.cend(); ++it)
        pairs << QStringLiteral("%1:%2").arg(it.key()).arg(it.value());
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    s.setValue(QStringLiteral("Topics/seen/") + account + token, pairs);
}

QSet<int> savedHiddenTopics(const QString &account, const QString &token)
{
    QSet<int> out;
    if (token.isEmpty()) return out;
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    const QStringList ids =
        s.value(QStringLiteral("Topics/hidden/") + account + token).toStringList();
    for (const QString &id : ids) {
        bool ok = false;
        const int v = id.toInt(&ok);
        if (ok && v > 0)
            out.insert(v);
    }
    return out;
}

} // namespace

ThreadListModel::ThreadListModel(ApiClient *api, QObject *parent)
    : QAbstractListModel(parent)
    , m_api(api)
{
    // The open topic is read only while TalQ is in front (the same rule as
    // MessageListModel::markAsRead). Whatever arrived in it while TalQ was in
    // the background is read the moment the user comes back to it.
    if (qGuiApp) {
        connect(qGuiApp, &QGuiApplication::applicationStateChanged, this,
                [this](Qt::ApplicationState st) {
            if (st == Qt::ApplicationActive && m_selectedThreadId > 0)
                markTopicRead(m_selectedThreadId);
        });
    }
}

int ThreadListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid())
        return 0;
    return m_threads.size();
}

QVariant ThreadListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_threads.size())
        return {};

    const auto &t = m_threads.at(index.row());
    switch (role) {
    case ThreadIdRole:    return t.threadId;
    case TitleRole:       return t.title;
    case LastMessageRole: return t.lastMessage;
    case LastAuthorRole:  return t.lastAuthor;
    case LastActivityRole:return t.lastActivity;
    case ReplyCountRole:  return t.replyCount;
    case IconColorRole:   return t.iconColor;
    case UnreadCountRole:   return t.unreadCount;
    case NotificationLevelRole: return t.notificationLevel;
    case IsAllMessagesRole: return t.isAllMessages;
    }
    return {};
}

QHash<int, QByteArray> ThreadListModel::roleNames() const
{
    return {
        {ThreadIdRole, "threadId"},
        {TitleRole, "title"},
        {LastMessageRole, "lastMessage"},
        {LastAuthorRole, "lastAuthor"},
        {LastActivityRole, "lastActivity"},
        {ReplyCountRole, "replyCount"},
        {IconColorRole, "iconColor"},
        {UnreadCountRole, "unreadCount"},
        {NotificationLevelRole, "notificationLevel"},
        {IsAllMessagesRole, "isAllMessages"},
    };
}

void ThreadListModel::setCache(MessageCache *cache)
{
    if (m_cache)
        disconnect(m_cache, &MessageCache::threadIndexLoaded, this, &ThreadListModel::onCachedThreadsLoaded);
    m_cache = cache;
    if (m_cache)
        connect(m_cache, &MessageCache::threadIndexLoaded, this, &ThreadListModel::onCachedThreadsLoaded);
}

void ThreadListModel::onCachedThreadsLoaded(const QString &token, const QVector<QJsonObject> &threads)
{
    // 0.40.7 — previously bailed when m_conversationType == 1 (one-to-one),
    // back when topics were group-only. 0.40.5 enabled topic creation in
    // 1:1 chats, so the cache path must also serve them — otherwise a user
    // who reopens a P2P with an existing topic sees nothing in the bar
    // until the API round-trip lands.
    if (token != m_token || threads.isEmpty())
        return;

    // Only use cache if we haven't loaded from API yet
    if (!m_threads.isEmpty())
        return;

    bool hadTopics = m_threads.size() > 1;

    QVector<ThreadInfo> cached;
    for (const auto &t : threads) {
        const int tid = t["threadId"].toInt();
        if (m_hiddenTopics.contains(tid))
            continue;   // user hid this topic (client-side, persisted)
        ThreadInfo info;
        info.threadId = tid;
        info.title = t["title"].toString();
        info.iconColor = t["iconColor"].toInt();
        info.lastActivity = t["lastActivity"].toInteger();
        info.lastMessage = t["lastMessage"].toString();
        info.lastAuthor = t["lastAuthor"].toString();
        info.replyCount = t["replyCount"].toInt();
        info.lastReadMessageId = t["lastReadMessageId"].toInt();
        info.notificationLevel = m_topicLevels.value(tid, 0);   // the cache keeps no levels; we do
        cached.append(info);
    }

    // Match the live ordering: most recent first (the cache carries no unread
    // counts, so unread-first is moot here — fetchThreads re-sorts with unread
    // once it lands).
    std::sort(cached.begin(), cached.end(), [](const ThreadInfo &a, const ThreadInfo &b) {
        if ((a.notificationLevel == 3) != (b.notificationLevel == 3))
            return b.notificationLevel == 3;
        return a.lastActivity > b.lastActivity;
    });

    // Add "All Messages" at index 0
    ThreadInfo allMsg;
    allMsg.threadId = 0;
    allMsg.title = "General";
    allMsg.isAllMessages = true;
    allMsg.iconColor = 0;
    cached.prepend(allMsg);

    beginResetModel();
    m_threads = std::move(cached);
    endResetModel();
    emit countChanged();

    if (hadTopics != (m_threads.size() > 1))
        emit hasTopicsChanged();
}

void ThreadListModel::setConversationToken(const QString &token)
{
    if (m_token == token)
        return;
    if (m_conversations && !m_token.isEmpty())
        m_conversations->setTopicMutedUnread(m_token, -1);
    m_token = token;
    emit tokenChanged();
    loadHiddenTopics();   // per-room hidden set
    loadTopicSeen();      // per-room, per-topic read state
    loadTopicLevels();    // per-room, per-topic notification level
    // The open topic belongs to the previous room; MainWindow re-selects one.
    m_selectedThreadId = -1;
    m_lastScanNewestId = 0;
    m_seenLowered = false;
    m_extraTopics.clear();
    // General's floor as it stands now, before the General view marks anything seen: what the
    // first scan judges General's unread against (topicToOpenNow). Unknown without a room marker.
    {
        const int read = (m_conversations && !m_token.isEmpty()) ? roomReadFloor() : 0;
        m_generalFloorAtOpen = read > 0 ? qMax(read, m_topicSeen.value(0, 0)) : -1;
        m_generalUnreadAtOpen = -1;
    }

    // Blank the list immediately — without this, the previous room's topics
    // stay visible (and also gate out the cache path, which bails when
    // m_threads isn't empty).
    const bool hadTopics = m_threads.size() > 1;
    beginResetModel();
    m_threads.clear();
    endResetModel();
    emit countChanged();
    // Loading from here on, not only from the second request: whoever shows the topics must be able to
    // tell "none yet" from "none". The scan ends it, whatever it finds.
    if (m_loading == m_token.isEmpty()) {
        m_loading = !m_token.isEmpty();
        emit loadingChanged();
    }
    if (hadTopics) emit hasTopicsChanged();

    if (!m_token.isEmpty()) {
        // Cache load is async and paints instantly when it returns;
        // fetchThreads then overwrites with fresh server data.
        if (m_cache)
            m_cache->loadThreadIndex(m_token);
        fetchThreads();
    }
}

void ThreadListModel::refresh()
{
    if (!m_token.isEmpty())
        fetchThreads();
}

void ThreadListModel::publishMutedUnread()
{
    if (!m_conversations || m_token.isEmpty()) return;
    int total = 0;
    for (const ThreadInfo &t : m_threads) {
        if (t.threadId > 0 && t.unreadCountKnown && m_topicLevels.value(t.threadId, 0) == 3)
            total += t.unreadCount;
    }
    m_conversations->setTopicMutedUnread(m_token, total);
}

void ThreadListModel::markTopicRead(int threadId)
{
    if (threadId <= 0) return;
    m_seenLowered = false;
    m_unreadCaps.remove(m_token);
    for (int i = 0; i < m_threads.size(); ++i) {
        if (m_threads[i].threadId != threadId) continue;
        // Seen only as far as the room's read marker: what lies below it is read on the server
        // anyway. Above it the topic is seen only where its view has loaded it, which the read
        // sync works out (MessageListModel::syncReadMarker, H9): a topic with more new messages
        // than its first page must not pass the ones that never came on screen.
        const int roomRead = roomReadFloor();
        const int upTo = qMin(m_threads[i].lastMessageId, roomRead);
        if (upTo > m_topicSeen.value(threadId, 0)) {
            m_topicSeen.insert(threadId, upTo);
            saveTopicSeen();
        }
        if (m_threads[i].unreadCount > 0) {
            m_threads[i].unreadCount = 0;
            emit dataChanged(index(i), index(i), {UnreadCountRole});
            publishMutedUnread();
        }
        break;
    }
}

void ThreadListModel::markAllSeen(const QString &token, int upTo)
{
    if (token.isEmpty() || upTo <= 0) return;
    // "Mark as read" on the whole conversation: every topic is seen here up to the message the list
    // showed, General too. The room's grey (muted) number is counted from these points, so without
    // this it stayed after the server's own number went to 0. A room this model does not hold is
    // changed in what was saved for it; its topics never seen here count from the room marker.
    const bool held = token == m_token;
    QHash<int, int> seen = held ? m_topicSeen : savedTopicSeen(m_account, token);
    if (held) {
        for (const ThreadInfo &t : m_threads)
            if (t.threadId > 0 && !seen.contains(t.threadId))
                seen.insert(t.threadId, 0);
    }
    bool raised = false;
    for (auto it = seen.begin(); it != seen.end(); ++it) {
        if (it.value() < upTo) {
            it.value() = upTo;
            raised = true;
        }
    }
    m_unreadCaps.remove(token);
    if (!held) {
        if (raised) {
            writeTopicSeen(m_account, token, seen);
            emit seenSaved(token);
        }
        return;
    }
    m_seenLowered = false;
    m_topicSeen = seen;
    if (raised) saveTopicSeen();
    bool counts = false;
    for (int i = 0; i < m_threads.size(); ++i) {
        if (m_threads[i].threadId >= 0 && m_threads[i].unreadCount > 0   // General (0) too
            && m_threads[i].lastMessageId <= upTo) {
            m_threads[i].unreadCount = 0;
            emit dataChanged(index(i), index(i), {UnreadCountRole});
            counts = true;
        }
    }
    if (counts) publishMutedUnread();
}

void ThreadListModel::selectTopic(int threadId)
{
    m_selectedThreadId = threadId;
    markTopicRead(threadId);
}

void ThreadListModel::noteSeen(const QString &token, int bucket, int id)
{
    if (token.isEmpty() || token != m_token || bucket < 0 || id <= 0) return;
    m_seenLowered = false;
    m_unreadCaps.remove(token);
    if (id > m_topicSeen.value(bucket, 0)) {
        m_topicSeen.insert(bucket, id);
        saveTopicSeen();
    }
    // General is bucket 0 and has its own row (threadId 0) with a count since 1.2.2.
    for (int i = 0; i < m_threads.size(); ++i) {
        if (m_threads[i].threadId != bucket) continue;
        if (m_threads[i].unreadCount > 0) {
            m_threads[i].unreadCount = 0;
            emit dataChanged(index(i), index(i), {UnreadCountRole});
            publishMutedUnread();
        }
        break;
    }
}

talq::SeenFloors ThreadListModel::seenFloors(const QString &token, talq::MutedBuckets *muted) const
{
    talq::SeenFloors seen;
    if (muted) muted->clear();
    if (token.isEmpty()) return seen;
    // The room this model holds from memory; any other from what was saved for it.
    const bool held = token == m_token;
    const QHash<int, int> topicSeen = held ? m_topicSeen : savedTopicSeen(m_account, token);
    const QSet<int> hidden = held ? m_hiddenTopics : savedHiddenTopics(m_account, token);
    const QSet<int> silenced = talq::topiclevels::silencedIds(
        held ? m_topicLevels : talq::topiclevels::loadLevels(levelsKeyFor(token)));
    for (auto it = topicSeen.cbegin(); it != topicSeen.cend(); ++it)
        seen[it.key()] = it.value();
    // A topic silenced (Never) keeps its seen point and holds the marker like any other (the owner's
    // decision, 2026-12-06, as TalQ for Android does): its unread stays counted on the server, so the
    // room shows it as the grey (muted) number, here and on the other devices. It used to be INT_MAX,
    // passable: reading or posting anywhere in the room then dropped its unread on the server, and
    // the room showed no number at all while the topic strip still showed 99+. Its messages stay out
    // of the coloured number (`muted` below). A topic hidden here does the same: it is hidden on this
    // device only, and still unread on the others.
    if (muted) {
        for (int tid : silenced) muted->insert(tid);
        for (int tid : hidden) muted->insert(tid);
    }
    return seen;
}

void ThreadListModel::ensureTopicListed(const QString &token, int threadId, int messageId,
                                        const QString &title)
{
    if (token.isEmpty() || token != m_token || threadId <= 0 || m_hiddenTopics.contains(threadId))
        return;
    for (const ThreadInfo &t : m_threads) {
        if (t.threadId == threadId)
            return;   // in the bar already
    }
    auto known = m_extraTopics.find(threadId);
    if (known != m_extraTopics.end()) {
        if (messageId > known->lastMessageId)
            known->lastMessageId = messageId;
        return;       // on its way into the bar
    }
    ThreadInfo info;
    info.threadId = threadId;
    info.title = title.isEmpty() ? tr("Topic") : title;
    info.lastMessageId = messageId;
    info.notificationLevel = m_topicLevels.value(threadId, 0);
    m_extraTopics.insert(threadId, info);
    // A scan that is out already merges it when it lands.
    if (!m_loading)
        refresh();
    if (!title.isEmpty() || !m_api)
        return;
    // The message carried no title: ask the server for the topic's.
    QPointer<ThreadListModel> guard(this);
    m_api->fetchThread(token, threadId,
        [this, guard, token, threadId](bool ok, const QJsonObject &data, int) {
            if (!guard || !ok || token != m_token) return;
            auto it = m_extraTopics.find(threadId);
            if (it == m_extraTopics.end()) return;
            const QJsonObject th = data.value(QStringLiteral("thread")).toObject();
            const QString name = th.value(QStringLiteral("title")).toString();
            if (name.isEmpty()) return;
            it->title = name;
            it->lastActivity = th.value(QStringLiteral("lastActivity")).toVariant().toLongLong();
            it->replyCount = th.value(QStringLiteral("numReplies")).toInt();
            const QJsonObject last = data.value(QStringLiteral("last")).toObject();
            it->lastMessage = last.value(QStringLiteral("message")).toString();
            it->lastAuthor = last.value(QStringLiteral("actorDisplayName")).toString();
            if (!m_loading)
                refresh();
        });
}

void ThreadListModel::lowerSeen(const QString &token, int boundary)
{
    if (token.isEmpty() || token != m_token) return;
    const int to = qMax(0, boundary);
    bool lowered = false;
    for (auto it = m_topicSeen.begin(); it != m_topicSeen.end(); ++it) {
        if (it.value() > to) {
            it.value() = to;
            lowered = true;
        }
    }
    // Even when nothing here was above it: a server position must not come back above it either.
    const int cap = m_unreadCaps.value(token, 0);
    m_unreadCaps.insert(token, cap > 0 ? qMin(cap, qMax(1, to)) : qMax(1, to));
    if (!lowered) return;
    m_seenLowered = true;
    saveTopicSeen();
    refresh();   // the chips count again from the lowered points
}

bool ThreadListModel::mergeServerSeen(const QString &token, const talq::SeenFloors &server)
{
    if (token.isEmpty() || server.empty()) return false;
    const bool held = token == m_token;
    const QHash<int, int> before = held ? m_topicSeen : savedTopicSeen(m_account, token);
    talq::SeenFloors local;
    for (auto it = before.cbegin(); it != before.cend(); ++it)
        local[it.key()] = it.value();
    if (!talq::seensync::mergeMax(local, server, m_unreadCaps.value(token, 0)))
        return false;
    QHash<int, int> merged;
    for (const auto &[bucket, id] : local)
        merged.insert(bucket, id);
    if (!held) {
        writeTopicSeen(m_account, token, merged);
        emit seenSaved(token);
        return true;
    }
    m_topicSeen = merged;
    saveTopicSeen();
    // The chips are counted from the seen points: count them again (a scan already out reads the
    // new points when it lands, and only ever raises them).
    if (!m_loading)
        refresh();
    return true;
}

int ThreadListModel::notificationLevelForThread(int threadId) const
{
    // The remembered level, not a field of the list: the list is rebuilt wholesale on every
    // inbound batch, and until it learned to carry the level this answered "Default" a moment
    // after the user had chosen "Never".
    return m_topicLevels.value(threadId, 0);
}

QString ThreadListModel::levelsKeyFor(const QString &token) const
{
    return talq::topiclevels::levelsKey(m_api ? m_api->user() : QString(), token);
}

void ThreadListModel::loadTopicLevels()
{
    m_topicLevels.clear();
    if (m_token.isEmpty()) return;
    m_topicLevels = talq::topiclevels::loadLevels(levelsKeyFor(m_token));
}

void ThreadListModel::rememberTopicLevel(const QString &token, int threadId, int level)
{
    if (token.isEmpty() || threadId <= 0) return;
    const QString key = levelsKeyFor(token);
    talq::topiclevels::Levels levels = talq::topiclevels::loadLevels(key);
    if (talq::topiclevels::isStorable(threadId, level)) levels.insert(threadId, level);
    else                                                levels.remove(threadId);
    talq::topiclevels::saveLevels(key, levels);
    if (token == m_token)
        m_topicLevels = levels;
    // The chat list leaves silenced topics out of a chat's number: tell it now, so the number follows
    // the user's choice at once instead of at the next refresh.
    if (m_conversations)
        m_conversations->noteTopicLevelsChanged(token);
    if (token == m_token)
        publishMutedUnread();
}

void ThreadListModel::setThreadNotificationLevel(int threadId, int level)
{
    if (threadId <= 0 || m_token.isEmpty() || !m_api) return;
    const QString token = m_token;
    QPointer<ThreadListModel> guard(this);
    m_api->setThreadNotificationLevel(token, threadId, level,
        [this, guard, token, threadId, level](bool ok, const QJsonObject &, int) {
            if (!guard || !ok) return;
            // Remember it first, for the room it was set in: the user may have moved on by now.
            rememberTopicLevel(token, threadId, level);
            if (token != m_token) return;
            for (int i = 0; i < m_threads.size(); ++i) {
                if (m_threads[i].threadId != threadId) continue;
                m_threads[i].notificationLevel = level;
                emit dataChanged(index(i), index(i), {NotificationLevelRole});
                publishMutedUnread();
                refresh();   // a silenced topic goes to the end, or comes back from there
                break;
            }
        });
}

QString ThreadListModel::titleForThread(int threadId) const
{
    for (const auto &t : m_threads) {
        if (t.threadId == threadId) return t.title;
    }
    return {};
}

int ThreadListModel::colorForThread(int threadId) const
{
    for (const auto &t : m_threads) {
        if (t.threadId == threadId)
            return t.iconColor;
    }
    return 0;
}

void ThreadListModel::renameTopic(int threadId, const QString &title)
{
    const QString wanted = title.trimmed();
    if (threadId <= 0 || m_token.isEmpty() || !m_api || wanted.isEmpty()) return;
    const QString token = m_token;
    QPointer<ThreadListModel> guard(this);
    m_api->renameThread(token, threadId, wanted,
        [this, guard, token, threadId, wanted](bool ok, const QJsonObject &, int) {
            if (!guard || token != m_token) return;
            if (ok) {
                for (int i = 0; i < m_threads.size(); ++i) {
                    if (m_threads[i].threadId != threadId) continue;
                    m_threads[i].title = wanted;
                    emit dataChanged(index(i), index(i), {TitleRole});
                    break;
                }
                refresh();
            }
            emit topicRenameFinished(threadId, wanted, ok);
        });
}

void ThreadListModel::deleteTopic(int threadId)
{
    if (threadId <= 0 || m_token.isEmpty())
        return;

    const QString token = m_token;
    QUrlQuery params;
    params.addQueryItem("limit", "200");
    params.addQueryItem("lookIntoFuture", "0");
    params.addQueryItem("setReadMarker", "0");  // collecting a topic's msgs to delete must not mark the room read (server default is 1)
    // ...and must not dismiss the user's notifications either. setReadMarker
    // and markNotificationsAsRead are SEPARATE switches, both defaulting to 1:
    // suppressing only the first still cleared notifications as a side effect
    // of a background scan. Capability: chat-keep-notifications.
    params.addQueryItem("markNotificationsAsRead", "0");

    QPointer<ThreadListModel> guard(this);
    // No server-side thread delete exists (upstream #17146), so collect the
    // topic's messages — the root (id == threadId) plus any reply whose
    // threadId matches — and delete each individually, best-effort.
    m_api->getArray("apps/spreed/api/v1/chat/" + token, params,
        [this, guard, token, threadId](bool ok, const QJsonArray &data, int) {
        if (!guard || token != m_token || !ok)
            return;

        QVector<int> ids;
        for (const QJsonValue &v : data) {
            const QJsonObject m = v.toObject();
            const int id  = m["id"].toInt();
            const int tId = m["threadId"].toInt();
            if (id > 0 && (id == threadId || tId == threadId))
                ids.append(id);
        }

        if (ids.isEmpty()) {
            emit topicDeleteFinished(threadId, 0, 0);
            refresh();
            return;
        }

        // Shared tally across the async per-message deletes; the last callback
        // to land reports the result and refreshes the bar.
        auto remaining = std::make_shared<int>(ids.size());
        auto failed    = std::make_shared<int>(0);
        const int total = ids.size();

        for (int id : ids) {
            const QString path = "apps/spreed/api/v1/chat/" + token
                                 + "/" + QString::number(id);
            m_api->del(path, [this, guard, threadId, total, remaining, failed]
                              (bool delOk, const QJsonObject &, int) {
                if (!delOk)
                    ++(*failed);
                if (--(*remaining) == 0 && guard) {
                    // Talk only tombstones messages, so a FULLY-deleted topic
                    // would otherwise linger (full of "deleted" markers) — hide
                    // it client-side so it disappears as the user expects. But if
                    // anything could NOT be deleted (others' messages, or past
                    // the edit window), the topic still holds real content, so
                    // do NOT hide it — leave it visible and just report what
                    // remained.
                    if (*failed == 0)
                        hideTopic(threadId);
                    emit topicDeleteFinished(threadId, total - *failed, *failed);
                }
            });
        }
    });
}

void ThreadListModel::hideTopic(int threadId)
{
    if (threadId <= 0) return;
    if (!m_hiddenTopics.contains(threadId)) {
        m_hiddenTopics.insert(threadId);
        saveHiddenTopics();
    }
    if (m_selectedThreadId == threadId)
        m_selectedThreadId = -1;
    // Remove the chip immediately (no server round-trip); the persisted hidden
    // set filters it out of every future rebuild.
    for (int i = 0; i < m_threads.size(); ++i) {
        if (m_threads[i].threadId == threadId) {
            const bool hadTopics = m_threads.size() > 1;
            beginRemoveRows(QModelIndex(), i, i);
            m_threads.removeAt(i);
            endRemoveRows();
            emit countChanged();
            if (hadTopics != (m_threads.size() > 1))
                emit hasTopicsChanged();
            publishMutedUnread();
            break;
        }
    }
}

void ThreadListModel::unhideAllTopics()
{
    if (m_hiddenTopics.isEmpty()) return;
    m_hiddenTopics.clear();
    saveHiddenTopics();
    refresh();   // re-fetch to bring the previously-hidden topics back
}

void ThreadListModel::loadHiddenTopics()
{
    m_hiddenTopics = savedHiddenTopics(m_account, m_token);
}

void ThreadListModel::loadTopicSeen()
{
    m_topicSeenDirty = false;
    m_topicSeen = savedTopicSeen(m_account, m_token);
}

void ThreadListModel::saveTopicSeen()
{
    m_topicSeenDirty = false;
    if (m_token.isEmpty()) return;
    QStringList pairs;
    for (auto it = m_topicSeen.cbegin(); it != m_topicSeen.cend(); ++it)
        pairs << QStringLiteral("%1:%2").arg(it.key()).arg(it.value());
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    s.setValue(QStringLiteral("Topics/seen/") + m_account + m_token, pairs);
    emit seenSaved(m_token);
}

int ThreadListModel::roomReadFloor() const
{
    int read = m_conversations ? m_conversations->lastReadMessageForToken(m_token) : m_roomLastReadId;
    // The list may show the server's move to our own post, about to be put back below messages
    // not seen here: a seen point seeded or raised to it would pass them.
    if (read > 0 && m_readFloor) {
        const int floor = m_readFloor(m_token);
        if (floor > 0 && floor < read)
            read = floor;
    }
    return read;
}

int ThreadListModel::topicReadFloor(int threadId)
{
    const auto it = m_topicSeen.constFind(threadId);
    if (it != m_topicSeen.cend())
        return it.value();
    // First sighting on this install: everything the room marker already
    // covers was read before TalQ started tracking this topic. After this the
    // room marker no longer moves the topic's floor.
    if (m_roomLastReadId <= 0)
        return -1;
    // A topic that first shows up in a later scan was created after the
    // previous one; a room marker that has meanwhile moved past it (a newer
    // message read in "All messages") says nothing about the topic.
    const int seed = m_lastScanNewestId > 0 ? qMin(m_roomLastReadId, m_lastScanNewestId)
                                            : m_roomLastReadId;
    m_topicSeen.insert(threadId, seed);
    m_topicSeenDirty = true;
    return seed;
}

void ThreadListModel::saveHiddenTopics()
{
    if (m_token.isEmpty()) return;
    QStringList ids;
    for (int id : m_hiddenTopics)
        ids << QString::number(id);
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    s.setValue(QStringLiteral("Topics/hidden/") + m_account + m_token, ids);
}

// Ask the server for its own list of recently-active threads, then scan.
//
// Ordering matters and is deliberate: the scan is what commits the model, so
// the server list must already be in m_serverThreads when it runs. Both the
// failure and the no-capability paths fall through to the scan unchanged, so
// an older server -- or a server that simply refuses this call -- behaves
// exactly as 0.65.2 did.
void ThreadListModel::fetchThreads()
{
    if (m_token.isEmpty() || !m_api) return;
    if (!m_threadsCapable) {          // older server: scan-only, as before
        scanThreadsFromMessages();
        return;
    }

    const QString capturedToken = m_token;
    QPointer<ThreadListModel> guard(this);
    // 50, NOT 100. ThreadController::getRecentActiveThreads declares
    // `@param int<1, 50> $limit`, so 100 is rejected with a bare HTTP 400 --
    // every call, every room, since this endpoint was adopted. The failure was
    // invisible because fetchThreads() falls back to scanning recent messages,
    // which mostly looks right; what it loses is exactly what the server list
    // was added to fix (a thread whose root has scrolled out of the scan
    // window). The neighbouring /threads (subscribed) endpoint DOES allow 100,
    // which is how the two came to be confused.
    m_api->fetchRecentThreads(m_token, 50,
        [this, guard, capturedToken](bool ok, const QJsonArray &list, int) {
            if (!guard || capturedToken != m_token) return;   // destroyed or stale
            m_serverThreads.clear();
            // Refresh the room read marker BEFORE deriving unread flags below.
            // The scan sets this too, but it runs after us, so on the first
            // fetch after opening a room it would still be 0 here and every
            // server-only topic would come back marked read.
            if (m_conversations)
                m_roomLastReadId = roomReadFloor();
            if (ok) {
                // Already unwrapped from the OCS envelope by getArray().
                for (const QJsonValue &v : list) {
                    const QJsonObject o = v.toObject();
                    const QJsonObject th = o.value(QStringLiteral("thread")).toObject();
                    const int id = th.value(QStringLiteral("id")).toInt();
                    if (id <= 0) continue;
                    ThreadInfo info;
                    info.threadId     = id;
                    info.title        = th.value(QStringLiteral("title")).toString();
                    info.lastActivity = th.value(QStringLiteral("lastActivity"))
                                            .toVariant().toLongLong();
                    info.replyCount   = th.value(QStringLiteral("numReplies")).toInt();
                    info.notificationLevel = o.value(QStringLiteral("attendee")).toObject()
                                              .value(QStringLiteral("notificationLevel")).toInt(0);
                    // `last` is the thread's most recent message, or null.
                    const QJsonObject last = o.value(QStringLiteral("last")).toObject();
                    info.lastMessage  = Conversation::previewWithParameters(
                        last.value(QStringLiteral("message")).toString(),
                        last.value(QStringLiteral("messageParameters")).toObject());
                    info.lastAuthor   = last.value(QStringLiteral("actorDisplayName")).toString();
                    // Unread is derived in the scan's merge, against the
                    // topic's own read floor.
                    info.lastMessageId = th.value(QStringLiteral("lastMessageId")).toInt();
                    info.lastIsOwn = last.value(QStringLiteral("actorType")).toString()
                                         == QLatin1String("users")
                                     && last.value(QStringLiteral("actorId")).toString()
                                         == m_api->davUser();   // the uid, not the login name (#233)
                    m_serverThreads.insert(id, info);
                }
                // The server's word on the topics it listed wins; a topic it did not list (it only
                // lists the recent ones) keeps what we knew (core/TopicLevelStore.h).
                talq::topiclevels::Levels listed;
                for (auto it = m_serverThreads.cbegin(); it != m_serverThreads.cend(); ++it)
                    listed.insert(it.key(), it.value().notificationLevel);
                bool changed = false;
                m_topicLevels = talq::topiclevels::applyServer(m_topicLevels, listed, &changed);
                if (changed) {
                    talq::topiclevels::saveLevels(levelsKeyFor(m_token), m_topicLevels);
                    if (m_conversations)
                        m_conversations->noteTopicLevelsChanged(m_token);   // changed elsewhere
                }
            } else {
                qWarning() << "topics: threads/recent failed for" << capturedToken
                           << "- falling back to the message scan alone";
            }
            scanThreadsFromMessages();
        });
}

// The historical implementation: infer the topic list by scanning a window of
// recent chat messages. Still the source of per-topic UNREAD counts and last
// message previews, which the thread endpoint does not provide, and still the
// whole implementation on a server without `threads`.
void ThreadListModel::scanThreadsFromMessages()
{
    m_loading = true;
    emit loadingChanged();

    QUrlQuery params;
    params.addQueryItem("limit", "200");
    params.addQueryItem("lookIntoFuture", "0");
    params.addQueryItem("setReadMarker", "0");  // fetching the thread list must not mark the room read (server default is 1)
    params.addQueryItem("markNotificationsAsRead", "0");  // nor dismiss notifications (separate switch, also defaults to 1)

    const QString path = "apps/spreed/api/v1/chat/" + m_token;

    const QString capturedToken = m_token;
    QPointer<ThreadListModel> guard(this);
    m_api->getArray(path, params, [this, guard, capturedToken](bool success, const QJsonArray &data, int /*statusCode*/) {
        if (!guard || capturedToken != m_token) return;  // destroyed or stale
        if (!success) {
            m_loading = false;
            emit loadingChanged();
            emit topicsScanned(capturedToken, false);
            return;
        }

        // Pull the room's current read marker so per-topic unread counts reflect
        // the latest read position at scan time (ConversationListModel keeps it
        // fresh via its poll). Falls back to any value set via setRoomLastReadId.
        if (m_conversations)
            m_roomLastReadId = roomReadFloor();

        // Use the API-provided thread fields:
        //   isThread: true    — message belongs to a thread
        //   threadId: N       — the thread root message ID
        //   threadTitle: "X"  — the thread name
        // Non-thread messages have threadId == their own id and no isThread field.
        struct ThreadAccumulator {
            int threadRootId = 0;
            QString threadTitle;
            qint64 latestTimestamp = 0;
            QString latestMessage;
            QString latestAuthor;
            int count = 0;
            int newestId = 0;          // newest real comment, own ones included
            QVector<int> othersIds;    // real comments by someone else
            bool fromServerOnly = false;
            bool serverLastIsOwn = false;
        };
        const QString me = m_api->davUser();   // the uid, not the login name (#233)
        QHash<int, ThreadAccumulator> threadMap;
        int scanNewestId = 0;
        // The oldest message the window holds: a read floor at or above it means everything unread
        // past that floor is in the window.
        int windowOldestId = INT_MAX;
        // Someone else's message in General past General's floor at the switch.
        bool generalUnread = false;
        // General's own count (1.2.2), the way each topic's is counted after the loop: its newest
        // message (own ones included) and the messages from someone else that count.
        int generalNewestId = 0;
        QVector<int> generalOthersIds;
        // What General's row shows as its last message.
        qint64 generalLastTs = 0;
        QString generalLastText, generalLastAuthor;

        for (const QJsonValue &val : data) {
            const QJsonObject msg = val.toObject();
            scanNewestId = qMax(scanNewestId, msg["id"].toInt());
            const int msgId = msg["id"].toInt();
            if (msgId > 0)
                windowOldestId = qMin(windowOldestId, msgId);

            // A message belongs to a thread if EITHER:
            //   (a) it carries isThread:true (the API tags replies inside
            //       a thread this way), OR
            //   (b) it carries a non-empty threadTitle (which is how the
            //       API marks a titled thread ROOT — the seed message
            //       itself does NOT get isThread:true, only its replies do).
            // 0.40.7 — previously we only checked (a), so a freshly-created
            // topic with zero replies never showed up in the bar even after
            // refresh(): the seed message was filtered out here.
            const bool isThreadFlag      = msg["isThread"].toBool();
            const QString threadTitleStr = msg["threadTitle"].toString();
            if (!isThreadFlag && threadTitleStr.isEmpty()) {
                // A General message. Anything but a system line or a deleted one counts here, more
                // than Talk counts as unread: General looking unread only keeps the room where it
                // opens, which is the safe side (TopicOpenPolicy.h).
                const QString type = msg["messageType"].toString();
                const bool counts = type != QLatin1String("system")
                                    && type != QLatin1String("comment_deleted");
                const bool own = msg["actorType"].toString() == QLatin1String("users")
                                 && msg["actorId"].toString() == me;
                if (counts && msgId > 0) {
                    generalNewestId = qMax(generalNewestId, msgId);
                    if (!own)
                        generalOthersIds.append(msgId);
                    const qint64 ts = msg["timestamp"].toVariant().toLongLong();
                    if (ts > generalLastTs) {
                        generalLastTs = ts;
                        generalLastText = Conversation::previewWithParameters(
                            msg["message"].toString(), msg["messageParameters"].toObject());
                        generalLastAuthor = msg["actorDisplayName"].toString();
                    }
                }
                if (m_generalFloorAtOpen > 0 && msgId > m_generalFloorAtOpen && counts && !own)
                    generalUnread = true;
                continue;
            }

            const int threadRootId = msg["threadId"].toInt();
            if (threadRootId == 0)
                continue;

            auto &acc = threadMap[threadRootId];
            acc.threadRootId = threadRootId;

            // Only real comments count toward the reply count and unread badge —
            // exclude deleted tombstones (messageType "comment_deleted") and
            // system events ("system"), so a topic whose messages were all
            // deleted shows 0, not the count of "You deleted a message" markers.
            const bool isRealComment = (msg["messageType"].toString() == QLatin1String("comment"));

            // The root contributes its existence but not a "reply" — count only
            // the replies (isThread:true), and only real comments.
            if (isThreadFlag && isRealComment)
                acc.count++;

            // Per-topic unread is counted after the loop, against the topic's
            // own read floor; here only collect the candidates. Our own
            // messages are never unread (the room marker used to cover that,
            // because the server advances it when we send).
            if (isRealComment) {
                const int mid = msg["id"].toInt();
                acc.newestId = qMax(acc.newestId, mid);
                const bool own = msg["actorType"].toString() == QLatin1String("users")
                                 && msg["actorId"].toString() == me;
                if (!own)
                    acc.othersIds.append(mid);
            }

            // Use the API-provided thread title
            if (acc.threadTitle.isEmpty() && !threadTitleStr.isEmpty())
                acc.threadTitle = threadTitleStr;

            // Track the most recent message in this thread
            const qint64 ts = msg["timestamp"].toVariant().toLongLong();
            if (ts > acc.latestTimestamp) {
                acc.latestTimestamp = ts;
                acc.latestMessage = Conversation::previewWithParameters(
                    msg["message"].toString(), msg["messageParameters"].toObject());
                acc.latestAuthor = msg["actorDisplayName"].toString();
            }
        }

        // Fold in every topic the SERVER knows about that the message scan
        // did not see. This is the fix for topics silently vanishing: the scan
        // reads only the last 200 messages, so a topic whose root and recent
        // replies have both scrolled past that window disappeared from the bar
        // entirely -- in a busy room, after days rather than months, and with
        // no indication anything was missing.
        //
        // The scan still wins where it has data, because it is the only source
        // of per-topic unread counts. This merge only ADDS topics, and gives
        // them an unread count derived from the topic's read floor: the thread
        // endpoint reports lastMessageId but not how many of the messages
        // below it are unread, so this is "something unread" (1) rather than a
        // precise tally. Better an approximate badge on a visible topic than an
        // exact badge on a topic the user cannot see.
        for (auto it = m_serverThreads.cbegin(); it != m_serverThreads.cend(); ++it) {
            if (threadMap.contains(it.key()))
                continue;
            ThreadAccumulator acc;
            acc.threadRootId   = it.value().threadId;
            acc.threadTitle    = it.value().title;
            acc.latestTimestamp = it.value().lastActivity;
            acc.latestMessage  = it.value().lastMessage;
            acc.latestAuthor   = it.value().lastAuthor;
            acc.count          = it.value().replyCount;
            acc.newestId       = it.value().lastMessageId;
            acc.fromServerOnly = true;
            acc.serverLastIsOwn = it.value().lastIsOwn;
            threadMap.insert(it.key(), acc);
        }
        // And every topic the read-marker sync found holding the room's marker that neither of
        // those shows (ensureTopicListed): without a chip it could never be opened, so never read
        // here. Its message is from someone else and not seen yet, so it counts as unread.
        for (auto it = m_extraTopics.cbegin(); it != m_extraTopics.cend(); ++it) {
            if (threadMap.contains(it.key()))
                continue;
            ThreadAccumulator acc;
            acc.threadRootId   = it.value().threadId;
            acc.threadTitle    = it.value().title;
            acc.latestTimestamp = it.value().lastActivity;
            acc.latestMessage  = it.value().lastMessage;
            acc.latestAuthor   = it.value().lastAuthor;
            acc.count          = it.value().replyCount;
            acc.newestId       = it.value().lastMessageId;
            acc.fromServerOnly = true;
            acc.serverLastIsOwn = false;
            threadMap.insert(it.key(), acc);
        }

        // General as it was at the switch: unread seen, or none for sure once the window reaches
        // its floor; otherwise it cannot be told (a long backlog, no room marker).
        if (generalUnread)
            m_generalUnreadAtOpen = 1;
        else if (m_generalFloorAtOpen > 0 && windowOldestId <= m_generalFloorAtOpen)
            m_generalUnreadAtOpen = 0;
        else
            m_generalUnreadAtOpen = -1;

        // Build ThreadInfo list
        QVector<ThreadInfo> threads;
        threads.reserve(threadMap.size());

        for (auto it = threadMap.cbegin(); it != threadMap.cend(); ++it) {
            const auto &acc = it.value();
            if (m_hiddenTopics.contains(acc.threadRootId))
                continue;   // user hid this topic (client-side, persisted)
            ThreadInfo info;
            info.threadId = acc.threadRootId;
            info.title = acc.threadTitle;
            // The user's own notification level for this topic. Left out here until now, which is
            // why a silenced topic looked like every other one after the first rebuild.
            info.notificationLevel = m_topicLevels.value(acc.threadRootId, 0);

            info.lastMessage = acc.latestMessage;
            info.lastAuthor = acc.latestAuthor;
            info.lastActivity = acc.latestTimestamp;
            info.replyCount = acc.count;
            info.lastMessageId = acc.newestId;
            const bool isOpen = acc.threadRootId == m_selectedThreadId
                                && m_selectedThreadId > 0;
            const bool inFront = !qGuiApp
                || QGuiApplication::applicationState() == Qt::ApplicationActive;
            // The open topic is being read. Seen here only as far as the room's read marker,
            // as in markTopicRead: above it, only what the topic's view has loaded is seen, and
            // the read sync raises the seen point over that (H9).
            const int seenUpTo = qMin(acc.newestId, m_roomLastReadId);
            if (isOpen && inFront && !m_seenLowered
                && seenUpTo > m_topicSeen.value(acc.threadRootId, 0)) {
                m_topicSeen.insert(acc.threadRootId, seenUpTo);
                m_topicSeenDirty = true;
            }
            const int floor = topicReadFloor(acc.threadRootId);
            int unread = 0;
            if (floor >= 0) {
                if (acc.fromServerOnly) {
                    unread = (acc.newestId > floor && !acc.serverLastIsOwn) ? 1 : 0;
                } else {
                    for (int mid : acc.othersIds)
                        if (mid > floor) ++unread;
                }
            }
            // 0.52.7 — the topic the user is CURRENTLY viewing is read by
            // definition; never recompute it as unread. Without this, opening a
            // topic clears its count optimistically (markTopicRead) but the next
            // fetchThreads recomputes from the room read marker, which lags a
            // round-trip behind the just-performed read — so the count would flash
            // back on the open topic the instant any message arrived. (0.52.7 made
            // fetchThreads fire on every inbound batch, which would have made that
            // flicker constant.)
            info.unreadCount = isOpen ? 0 : unread;
            info.unreadCountKnown = floor >= 0 && !acc.fromServerOnly;
            // Where its unread begins, for the order of topicToOpenNow: the oldest unread message
            // when the window reaches the topic's floor; otherwise (a topic only the server listed,
            // or a floor older than the window) it may begin anywhere after the floor, so the floor
            // + 1 stands for it. Only an order: no message is looked up by it.
            int firstUnread = 0;
            bool firstUnreadEstimated = false;
            if (floor >= 0 && unread > 0) {
                if (acc.fromServerOnly || floor < windowOldestId) {
                    firstUnread = floor + 1;
                    firstUnreadEstimated = true;
                } else {
                    for (int mid : acc.othersIds)
                        if (mid > floor && (firstUnread == 0 || mid < firstUnread))
                            firstUnread = mid;
                }
            }
            info.firstUnreadId = isOpen ? 0 : firstUnread;
            info.firstUnreadEstimated = !isOpen && firstUnreadEstimated;

            // Deterministic color from title hash
            uint hash = qHash(info.title);
            info.iconColor = static_cast<int>(hash % 6);

            threads.append(info);
        }

        // Sort: topics with unread first, then by most recent activity. Keeps
        // the topics that need attention at the front of the bar; everything
        // else is ordered by the last message received. Silenced topics (level 3)
        // come after all others, whatever waits in them.
        std::sort(threads.begin(), threads.end(), [](const ThreadInfo &a, const ThreadInfo &b) {
            const bool as = a.notificationLevel == 3;
            const bool bs = b.notificationLevel == 3;
            if (as != bs) return bs;
            const bool au = a.unreadCount > 0;
            const bool bu = b.unreadCount > 0;
            if (au != bu) return au;
            return a.lastActivity > b.lastActivity;
        });

        // Insert "All Messages" at index 0
        ThreadInfo allMsg;
        allMsg.threadId = 0;
        allMsg.title = "General";
        allMsg.isAllMessages = true;
        allMsg.iconColor = 0;  // teal
        allMsg.lastActivity = generalLastTs;
        allMsg.lastMessage = generalLastText;
        allMsg.lastAuthor = generalLastAuthor;
        // 1.2.2 -- General's unread count, so its chip says when a message in no topic waits (it
        // showed none, and such a message went unnoticed beside topics that had counts). Counted as
        // a topic's: others' messages past General's own read point (topicReadFloor(0), which the
        // read sync moves through noteSeen(bucket 0)), never our own, none while General is the
        // view on screen; and while it is on screen and TalQ in front its read point follows the
        // room's read marker, as the open topic's does above.
        {
            const bool generalOpen = m_selectedThreadId == 0;
            const bool inFront = !qGuiApp
                || QGuiApplication::applicationState() == Qt::ApplicationActive;
            const int seenUpTo = qMin(generalNewestId, m_roomLastReadId);
            if (generalOpen && inFront && !m_seenLowered && seenUpTo > m_topicSeen.value(0, 0)) {
                m_topicSeen.insert(0, seenUpTo);
                m_topicSeenDirty = true;
            }
            const int floor = topicReadFloor(0);
            int unread = 0;
            if (floor >= 0)
                for (int mid : generalOthersIds)
                    if (mid > floor) ++unread;
            allMsg.unreadCount = generalOpen ? 0 : unread;
            allMsg.unreadCountKnown = floor >= 0;
            allMsg.lastMessageId = generalNewestId;
        }
        threads.prepend(allMsg);

        bool hadTopics = m_threads.size() > 1;  // BEFORE update

        if (m_topicSeenDirty)
            saveTopicSeen();
        m_lastScanNewestId = qMax(m_lastScanNewestId, scanNewestId);

        beginResetModel();
        m_threads = std::move(threads);
        endResetModel();
        publishMutedUnread();

        m_loading = false;
        emit loadingChanged();
        emit countChanged();

        // The message model files a topic's root it still holds as in no topic
        // (see MessageListModel::refileTopicRoots).
        if (m_threads.size() > 1) {
            QHash<int, QString> roots;
            for (int i = 1; i < m_threads.size(); ++i)
                roots.insert(m_threads[i].threadId, m_threads[i].title);
            emit topicsListed(capturedToken, roots);
        }

        // Persist to SQLite (skip "All Messages" at index 0)
        if (m_cache && m_threads.size() > 1) {
            QVector<QJsonObject> toSave;
            for (int i = 1; i < m_threads.size(); ++i) {
                QJsonObject t;
                t["threadId"] = m_threads[i].threadId;
                t["title"] = m_threads[i].title;
                t["iconColor"] = m_threads[i].iconColor;
                t["lastActivity"] = m_threads[i].lastActivity;
                t["lastMessage"] = m_threads[i].lastMessage;
                t["lastAuthor"] = m_threads[i].lastAuthor;
                t["replyCount"] = m_threads[i].replyCount;
                t["lastReadMessageId"] = m_threads[i].lastReadMessageId;
                toSave.append(t);
            }
            m_cache->saveThreadIndex(m_token, toSave);
        }

        if (hadTopics != (m_threads.size() > 1))
            emit hasTopicsChanged();
        emit topicsScanned(capturedToken, true);
    });
}

int ThreadListModel::topicToOpenNow() const
{
    std::vector<talq::topicopen::Topic> topics;
    topics.reserve(static_cast<size_t>(m_threads.size()));
    for (const ThreadInfo &t : m_threads) {
        if (t.isAllMessages || t.threadId <= 0)
            continue;
        talq::topicopen::Topic topic;
        topic.threadId = t.threadId;
        topic.firstUnreadId = t.firstUnreadId;
        topic.estimated = t.firstUnreadEstimated;
        // The remembered level, not the list entry's (see notificationLevelForThread).
        topic.level = notificationLevelForThread(t.threadId);
        topics.push_back(topic);
    }
    // General unknown counts as unread: the room then stays where it opens.
    return talq::topicopen::topicToOpen(m_generalUnreadAtOpen != 0, topics);
}
