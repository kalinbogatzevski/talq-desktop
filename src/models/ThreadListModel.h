#pragma once
#include <QAbstractListModel>
#include <QVector>
#include <QJsonArray>
#include <QSet>
#include <QHash>
#include "core/ApiClient.h"
#include "core/ChatSyncLogic.h"
#include "core/MessageCache.h"
#include <functional>

class ConversationListModel;

struct ThreadInfo {
    int threadId = 0;
    QString title;
    QString lastMessage;
    QString lastAuthor;
    qint64 lastActivity = 0;
    int replyCount = 0;
    int iconColor = 0;
    int unreadCount = 0;
    bool unreadCountKnown = false;  // false for a server-only "some unread" chip
    int lastReadMessageId = 0;
    int lastMessageId = 0;      // newest real message in the topic (what "read" means for it)
    bool lastIsOwn = false;     // server-only topics: that newest message is our own
    // Where this topic's unread begins (TopicOpenPolicy.h): its oldest unread message, or its read
    // floor + 1 when that may lie before the scanned window. 0 = nothing unread.
    int firstUnreadId = 0;
    // firstUnreadId is only the read floor + 1 (the topic's unread may begin anywhere after it), so it
    // cannot decide which of several topics holds the oldest unread message.
    bool firstUnreadEstimated = false;
    // Per-topic notification level (0 default / 1 all / 2 mentions / 3 never).
    // Talk keeps this per THREAD as well as per room, which is what lets a
    // busy conversation stay readable: follow the two topics that matter and
    // mute the rest. Only the server's thread list reports it.
    int notificationLevel = 0;
    bool isAllMessages = false;
};

class ThreadListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(QString conversationToken READ conversationToken WRITE setConversationToken NOTIFY tokenChanged)
    Q_PROPERTY(bool loading READ isLoading NOTIFY loadingChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(bool hasTopics READ hasTopics NOTIFY hasTopicsChanged)

public:
    enum Roles {
        ThreadIdRole = Qt::UserRole + 1,
        TitleRole,
        LastMessageRole,
        LastAuthorRole,
        LastActivityRole,
        ReplyCountRole,
        IconColorRole,
        UnreadCountRole,
        NotificationLevelRole,
        IsAllMessagesRole,
    };

    explicit ThreadListModel(ApiClient *api, QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString conversationToken() const { return m_token; }
    void setConversationToken(const QString &token);
    bool isLoading() const { return m_loading; }
    bool hasTopics() const { return m_threads.size() > 1; }

    int conversationType() const { return m_conversationType; }
    Q_INVOKABLE void setConversationType(int type) { m_conversationType = type; }
    void setCache(MessageCache *cache);
    // The account whose seen points and hidden topics are read and written (core/Accounts.h; "" is the first).
    void setAccount(const QString &slot) { m_account = slot.isEmpty() ? QString() : slot + QLatin1Char('/'); }

    Q_INVOKABLE void refresh();
    Q_INVOKABLE void markTopicRead(int threadId);
    // Every topic of `token` seen here up to `upTo` (the conversation's "Mark as read").
    void markAllSeen(const QString &token, int upTo);
    Q_INVOKABLE void selectTopic(int threadId);
    // The user looked at `bucket` (a topic id, 0 for General) of room `token` up to message
    // `id`. Only raises the seen point; for a topic it also clears that chip's count. Nothing
    // happens for another room than the one this model holds.
    void noteSeen(const QString &token, int bucket, int id);
    // Per bucket, the newest id seen on this device in room `token`, for the read marker cap
    // (core/ChatSyncLogic.h readCap). Any room: one this model does not hold is read from what
    // was saved for it. A topic silenced (Never) or hidden here keeps its seen point and holds the
    // marker like any other (a silenced one did not until 2026-12-06). `muted`, when
    // given, gets the silenced and the hidden topics: the room's number leaves them out.
    talq::SeenFloors seenFloors(const QString &token, talq::MutedBuckets *muted = nullptr) const;
    // The read-marker sync stopped below message `messageId` of topic `threadId` in room `token`,
    // a topic the user has not seen there. If the bar does not show it (the server lists only the
    // 50 most recently active topics, and the scan reads only the newest 200 messages), it is
    // added, so the user can open it and read it here: otherwise it would hold the marker for
    // good. Not for a topic hidden here. `title`: the message's topic title, if it carries one.
    void ensureTopicListed(const QString &token, int threadId, int messageId, const QString &title);
    // "Mark as unread" from `boundary` on: no seen point of room `token` stays above it.
    void lowerSeen(const QString &token, int boundary);
    // Seen points of room `token` that another device of the user reached, as the server app keeps
    // them (core/TopicSeenSyncLogic.h): merged in by max, never lowering one held here, and never
    // above where "Mark as unread" put the room on this device since. For the room this model
    // holds the chips are counted again (refresh). True when anything changed.
    bool mergeServerSeen(const QString &token, const talq::SeenFloors &server);
    Q_INVOKABLE int colorForThread(int threadId) const;
    // Topic title by id; empty for an unknown id.
    Q_INVOKABLE QString titleForThread(int threadId) const;
    // The topic this room should open on right after a click in the chat list, judged from the
    // last scan (core/TopicOpenPolicy.h); 0 = stay in General. General counts as unread when it
    // had unread at the moment the room was opened, or when that cannot be told.
    int topicToOpenNow() const;
    // Per-topic notification level. This is the setting that makes a busy
    // conversation usable: follow the two topics that matter and mute the
    // rest, without muting the whole room. Server-side per thread; needs
    // `threads`. Levels: 0 default / 1 all / 2 mentions only / 3 never.
    Q_INVOKABLE int notificationLevelForThread(int threadId) const;
    Q_INVOKABLE void setThreadNotificationLevel(int threadId, int level);

    // Best-effort "delete topic". Nextcloud Talk has NO thread-delete endpoint
    // (upstream issue #17146), so a topic is a grouping of messages with no
    // entity to remove. This deletes the topic's MESSAGES (root + replies) via
    // the per-message delete API — bounded by server rules (own messages within
    // the edit window; others' only with moderator rights). Messages that can't
    // be deleted remain; topicDeleteFinished reports the tally and refresh()
    // drops the chip once the topic has no surviving messages.
    Q_INVOKABLE void deleteTopic(int threadId);
    // Changes the topic's title on the server, for everyone.
    void renameTopic(int threadId, const QString &title);

    // Client-side hide. Talk has no thread delete and only tombstones messages,
    // so the only reliable way to make a topic disappear from view is to hide
    // it locally. Persisted per-conversation in QSettings and filtered out of
    // the chip list; survives restarts. The topic still exists server-side and
    // on other clients. unhideAllTopics() restores them.
    Q_INVOKABLE void hideTopic(int threadId);
    Q_INVOKABLE void unhideAllTopics();
    int hiddenTopicCount() const { return m_hiddenTopics.size(); }

    // The room's read marker (this user's lastReadMessage for the whole
    // conversation). Per-topic unread = messages in that topic with id > this.
    // Fed by MainWindow; the next refresh()/scan uses it to populate the chip
    // counters. Set it BEFORE refreshing so the counts reflect the latest read
    // position.
    void setRoomLastReadId(int id) { m_roomLastReadId = id; }

    // Lets the model pull the room's read marker itself at scan time (kept in
    // sync by ConversationListModel's poll), so per-topic counts stay current
    // without per-refresh wiring.
    void setConversations(ConversationListModel *c) { m_conversations = c; }
    // Where a room's read marker may be taken to stand for seeding and capping seen points, when
    // lower than the room list's: a put-back after our own post still due, or an own post still
    // out (MessageListModel::readFloorFor). The list may already show the server's move to that
    // post. 0 = nothing lower known.
    void setReadFloorSource(std::function<int(const QString &)> source) { m_readFloor = std::move(source); }

private slots:
    void onCachedThreadsLoaded(const QString &token, const QVector<QJsonObject> &threads);

signals:
    // `ok` false: the server refused (not yours to rename, read-only chat) or could not be reached.
    void topicRenameFinished(int threadId, const QString &title, bool ok);
    void tokenChanged();
    void loadingChanged();
    void countChanged();
    void hasTopicsChanged();
    // A scan of room `token` answered (ok) or failed, after the list was rebuilt. Not for the
    // cached list, which carries no unread counts.
    void topicsScanned(const QString &token, bool ok);
    // Every topic of `token` the list now holds (root id -> title), after each
    // rebuild. The message model re-files a root it still holds as in no topic.
    void topicsListed(const QString &token, const QHash<int, QString> &topics);
    // Emitted when deleteTopic() finishes: how many of the topic's messages were
    // deleted vs left behind (server permission/time limits).
    void topicDeleteFinished(int threadId, int deleted, int failed);
    // The seen points of room `token` were written (raised, seeded or lowered). TopicSeenSync sends
    // what rose to the server app; it works out itself whether anything did.
    void seenSaved(const QString &token);

private:
    void publishMutedUnread();
    void fetchThreads();
    // 0.65.3 — the message-window scan that fetchThreads() used to be. Kept as
    // the source of per-topic unread counts and previews, and as the whole
    // implementation when the server has no `threads` capability.
    void scanThreadsFromMessages();
    // Topics the SERVER reports as recently active, keyed by thread id.
    // Merged into the scan's result so a topic whose root has scrolled out of
    // the 200-message window still appears in the bar.
    QHash<int, ThreadInfo> m_serverThreads;
    // Whether this server supports `threads`. Set by the owner; false means
    // scan-only, i.e. exactly the 0.65.2 behaviour.
    bool m_threadsCapable = false;

public:
    void setThreadsCapable(bool capable) { m_threadsCapable = capable; }
    // The server has topics: every room then opens in its General view.
    bool threadsCapable() const { return m_threadsCapable; }

private:
    void loadHiddenTopics();   // from QSettings for m_token
    void saveHiddenTopics();
    // The levels this user has on the topics of THIS room (1..3; default is no entry), remembered
    // across rebuilds of the list and restarts -- see core/TopicLevelStore.h for why and for the
    // rule that combines them with the server's answer.
    void loadTopicLevels();
    void rememberTopicLevel(const QString &token, int threadId, int level);
    QString levelsKeyFor(const QString &token) const;
    void loadTopicSeen();      // from QSettings for m_token
    void saveTopicSeen();
    // The id at or below which topic `threadId` counts as read, or -1 when it
    // cannot be known yet (no read marker for the room so far).
    int topicReadFloor(int threadId);
    // The room's read marker for seeding and capping seen points: the room list's, or lower where
    // the read floor source says so (setReadFloorSource).
    int roomReadFloor() const;
    std::function<int(const QString &)> m_readFloor;

    ApiClient *m_api;
    QVector<ThreadInfo> m_threads;
    QString m_token;
    bool m_loading = false;
    MessageCache *m_cache = nullptr;
    QString m_account;
    int m_selectedThreadId = -1;
    int m_conversationType = 0;
    int m_roomLastReadId = 0;
    ConversationListModel *m_conversations = nullptr;
    QSet<int> m_hiddenTopics;   // per-room, persisted; filtered from the chips
    QHash<int, int> m_topicLevels;   // per-room, persisted: topic id -> notification level 1..3
    // Per-topic read state, per room, persisted: the newest message id the user
    // has seen IN that topic. Talk keeps one read marker per room and none per
    // topic, and the room marker advances whenever the user reads anything newer
    // anywhere in the room -- measured against it, every topic's count was wiped
    // the moment a message was read in "All messages" or another topic. A topic
    // is seeded from the room marker the first time it is seen, then advances
    // only when that topic itself is open. Key 0 is General: the newest General
    // message seen here (it has no count; it only caps the room's read marker).
    QHash<int, int> m_topicSeen;
    bool m_topicSeenDirty = false;
    // Set by lowerSeen ("Mark as unread"): the scan must not raise the open topic's seen
    // point back on its own. Cleared when the user reads again (noteSeen, markTopicRead)
    // and on a room switch.
    bool m_seenLowered = false;
    // Per room, where "Mark as unread" put its seen points on this device (lowerSeen): a position
    // from the server may not raise them past it, since the server keeps the max and would undo it.
    // Dropped when the user reads in that room again. In memory only.
    QHash<QString, int> m_unreadCaps;
    // Topics of this room that hold its read marker but that neither the server's list nor the
    // scan shows (ensureTopicListed). The scan adds them to the bar. Cleared on a room switch.
    QHash<int, ThreadInfo> m_extraTopics;
    // Newest message id the previous scan of this room saw (0 = no scan yet).
    // Seeds a topic first seen by a LATER scan: its messages above this are new
    // to TalQ even if the room marker already moved past them.
    int m_lastScanNewestId = 0;
    // General's read floor when this room was opened (the room marker or what General showed here,
    // whichever is newer), -1 = not known. Taken at the switch: the General view marks itself seen
    // as soon as it is on screen, and judged later it would always look read.
    int m_generalFloorAtOpen = -1;
    // Whether General had unread past that floor, by the last scan: 1 yes, 0 no, -1 cannot be told.
    int m_generalUnreadAtOpen = -1;
};
