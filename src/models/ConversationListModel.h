#pragma once

#include <QAbstractListModel>
#include <QVector>
#include <QHash>
#include <QSet>
#include <QTimer>
#include "models/Conversation.h"
#include "core/ApiClient.h"
#include "core/DebugLogLogic.h"

class ThreadListModel;

// What the popup gate (core/ToastGatePolicy.h) is told when a chat that is not open
// gets new unread messages. Everything describes the room as the server just sent
// it, because the model's own list is replaced only after the announcement.
struct NewUnreadInfo {
    QString name;                     // the chat's display name (the popup's title)
    QString lastMessage;              // the server's lastMessage.message (empty for a sensitive room)
    QString token;
    bool sensitive = false;           // judged on the fresh room; a classified room always is
    int notificationLevel = 0;        // the chat's own: 0 default .. 3 never
    int threadId = 0;                 // the topic the LAST message was written in (0 = none)
    QJsonObject messageParameters;    // the last message's mention markup
    // The room's unread-mention flag (set by a mention OR a reply to us) and whether
    // it turned on since the previous look. The flag is sticky: it stays on after
    // later plain messages, so only the flip means "a new mention".
    bool unreadMention = false;
    bool newUnreadMention = false;
    // Talk's unreadMentionDirect (a mention by name or an answer to us, not @all) turned on since
    // the previous look: such a message plays the Direct sound (core/ChatSoundLogic.h).
    bool newUnreadMentionDirect = false;
    int type = 0;                     // Conversation::Type, judged on the fresh room (the sound's kind)
    int unreadMessages = 0;           // RAW counts (what the server says), not the shown ones
    int previousUnread = 0;
    int lastMessageId = 0;
    int previousLastMessageId = 0;    // the newest message of this room seen before (0 = unknown)
    // The last message is the user's own (Conversation::lastMessageOwn), written on another device:
    // the room list's text is then never a popup. The server's unread counts it all the same.
    bool lastMessageOwn = false;
    int lastReadMessage = 0;          // the room's read marker (0 = unknown)
};
Q_DECLARE_METATYPE(NewUnreadInfo)

/**
 * QAbstractListModel exposing conversations to QML.
 * Fetches from Talk API and keeps the list sorted (favorites first, then by activity).
 * Auto-refreshes every 30 seconds to catch new messages in all conversations.
 */
class ConversationListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(bool loading READ isLoading NOTIFY loadingChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(int totalUnread READ totalUnread NOTIFY totalUnreadChanged)

public:
    enum Roles {
        TokenRole = Qt::UserRole + 1,
        DisplayNameRole,
        TypeRole,
        UnreadCountRole,
        UnreadMentionRole,
        // 0.65.3 - someone mentioned YOU, as opposed to @all.
        // unreadMention is true for both, so without this an @all in a
        // busy room lights the same alarm badge as a direct mention.
        UnreadMentionDirectRole,
        FavoriteRole,
        LastMessageRole,
        LastAuthorRole,
        LastActivityRole,
        ActorIdRole,
        UserStatusRole,     // "online", "away", "busy", "dnd"; empty = not known. Never "offline"
        UserStatusMessageRole,
        UserStatusIconRole,
        HasTopicsRole,
        NotificationLevelRole,
        ParticipantTypeRole,
        TagIdsRole,        // QStringList — Talk 24 conversation tags
        AttributesRole,    // int bit-flags — Talk 24 (bit 0 = voice room)
        DescriptionRole,   // room description, so the info dialog can round-trip it
        ArchivedRole,      // out of the default list, but still joined
        ImportantRole,     // keeps notifying even while archived
        // The muted part of the room's unread number, or the larger sum of exact unread counts
        // in topics on Never. Drawn as a grey count beside UnreadCountRole's.
        MutedUnreadRole,
        HasCallRole,        // a call is running in this room (anyone's, ours included)
        CallStartTimeRole,  // when it started, unix seconds; 0 if unknown
    };

    explicit ConversationListModel(ApiClient *api, QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE void refresh();
    Q_INVOKABLE void startAutoRefresh();
    // Nobody is signed in any more, or another account comes: nothing of this one's list is compared with
    // the next, which would announce every unread chat and ring for calls already running.
    void forgetAccount();
    // Another account comes on screen: its list as it was kept in the background (null: nobody kept one), so it
    // shows at once and what has arrived since is told as new.
    void takeAccount(const ConversationListModel *from);
    // The list has been here once: an empty one means there are no chats.
    bool loadedOnce() const { return m_callStateSeeded; }
    Q_INVOKABLE void stopAutoRefresh();
    // Force-refresh the user_status map outside the 60 s poll. MainWindow
    // calls this on window-activate so the sidebar dots update as soon as
    // the user returns to TalQ, rather than waiting up to a minute.
    Q_INVOKABLE void refreshUserStatuses();
    Q_INVOKABLE QString tokenAt(int index) const;
    Q_INVOKABLE int lastReadMessageForToken(const QString &token) const;
    Q_INVOKABLE QString userStatusForToken(const QString &token) const;
    Q_INVOKABLE QString userStatusMessageForToken(const QString &token) const;
    Q_INVOKABLE QString userStatusIconForToken(const QString &token) const;

    // Presence by userId. The hash is already keyed this way -- the token
    // accessors above exist only because the sidebar holds a token and not an
    // id, and they linear-scan to get here.
    //
    // Coverage caveat worth knowing before trusting a blank: this is populated
    // from the CONVERSATION LIST, so a colleague who appears in a group room
    // the user has never messaged privately legitimately has no entry. That
    // renders as no presence line, which is correct -- "never fetched" is not
    // "offline" and must not be drawn as one.
    Q_INVOKABLE QString userStatusForUserId(const QString &userId) const;
    Q_INVOKABLE QString userStatusMessageForUserId(const QString &userId) const;

    // The existing 1:1 with this person, or empty if there is none yet.
    Q_INVOKABLE QString oneToOneTokenForUserId(const QString &userId) const;
    // Conversation type (1 = one_to_one, 2 = group, 3 = public, etc.).
    // Returns 0 if the token isn't in the cached list. Used by the
    // composer to decide whether to auto-prepend a bot mention in 1:1s.
    Q_INVOKABLE int conversationTypeForToken(const QString &token) const;
    // Talk 24 conversation attribute bit-flags (bit 0 = voice room). Returns 0
    // for an unknown token and on any pre-24 server, which reads as "no
    // attributes" — see talq::isVoiceRoom(), which additionally gates on the
    // presets capability before this value is allowed to mean anything.
    Q_INVOKABLE int attributesForToken(const QString &token) const;
    // Ids of the user's tags on this conversation (Talk 24). Empty on older
    // servers and for untagged conversations — the two are indistinguishable
    // by design, since both mean "show no tags".
    QStringList tagIdsForToken(const QString &token) const;
    Q_INVOKABLE void clearUnreadForToken(const QString &token);
    // Mirror a server-side read advance into our cache without a round-trip:
    // sets lastReadMessage and clears unreadMessages for `token`. Used after
    // a successful POST /chat/{token}/read so the next conversation switch
    // doesn't reload a stale lastReadMessage (which would re-show the
    // "New messages" divider).
    Q_INVOKABLE void markReadAt(const QString &token, int lastReadMessageId);
    // Take the server's answer to POST /chat/{token}/read, or to GET room/{token} (the room as the
    // server now has it): its read marker, in either direction, and its unread numbers. The
    // marker may stop short of the room's last message (a topic view does not read the other
    // topics), so the room keeps the server's count rather than 0, and the next refresh sees no
    // rise and raises no popup.
    // An answer without the numbers falls back to markReadAt(token, postedId).
    void applyReadAnswer(const QString &token, const QJsonObject &room, int postedId);
    // The read-marker sync's own figures for a room whose marker it keeps below a message not
    // seen yet in another topic (MessageListModel::syncReadMarker). The server counts every
    // message after the marker, our own posts and what was already read here included; the room's
    // number shows only what is from others and not seen here. They hold while the room's marker
    // is `lastRead`; messages after `upTo` are added as the server counts them (too high rather
    // than too low), and the server's number comes back when they cannot be told apart.
    //   serverCounted  how many of the messages in (lastRead, upTo] the server counts
    //   unseen         of those, the ones from others not seen here, outside muted topics
    //   muted          the ones from others in a topic silenced, or hidden here
    //   mentionFree    none of the unseen ones can carry a mention of the user
    void setLocalUnread(const QString &token, int lastRead, int upTo, int serverCounted,
                        int unseen, int muted, bool mentionFree);
    Q_INVOKABLE void setHasTopics(const QString &token, bool has);
    Q_INVOKABLE void setNotificationLevel(int index, int level);
    // --- 0.65.3 ---------------------------------------------------------
    // Favourite state. TalQ has always PAINTED favourites (dot, top-of-list
    // sort, its own filter and section) but had no way to set one, so a
    // TalQ-only user had to open the web UI to pin anything.
    Q_INVOKABLE bool favoriteAt(int index) const;
    Q_INVOKABLE void setFavorite(int index, bool favorite);
    // Per-room call ringing (`notification-calls`), separate from the chat
    // notification level.
    Q_INVOKABLE bool notificationCallsAt(int index) const;
    Q_INVOKABLE void setNotificationCalls(int index, bool notify);
    // Whether this user may start a call here. Defaults true for an unknown
    // token so callers behave as they did before this was readable.
    Q_INVOKABLE bool canStartCallForToken(const QString &token) const;
    // Talk participant type (1 owner, 2 moderator, 3 user, 6 guest-moderator…);
    // used to hide moderator-only actions rather than let them 403.
    Q_INVOKABLE int participantTypeForToken(const QString &token) const;
    // Talk's callRecording state for a room (0 none / 1 video / 2 audio /
    // 3 video-starting / 4 audio-starting / 5 failed). 0 for an unknown
    // token, which reads as "not recording".
    Q_INVOKABLE int callRecordingForToken(const QString &token) const;
    // SIP dial-in state and this user's dial-in PIN for a room.
    Q_INVOKABLE int sipEnabledForToken(const QString &token) const;
    Q_INVOKABLE QString attendeePinForToken(const QString &token) const;
    // Talk 25. A copy of the room, for the guards that need several of its
    // fields at once (composer, info dialog, notice bar). False for an unknown
    // token, in which case `out` is left untouched and callers behave as before.
    bool conversationForToken(const QString &token, Conversation *out) const;
    QVector<Conversation> all() const { return m_conversations; }
    // User ids of the people the user already has a one-to-one chat with.
    QSet<QString> oneToOnePartnerIds() const;
    // The user's "hide message content" switch for this room; false if unknown.
    bool isSensitiveForToken(const QString &token) const;
    // The user's notification level for this room (0 default .. 3 never); 0 if unknown.
    int notificationLevelForToken(const QString &token) const;
    // Whether a call in this chat is told at all: a group's can be switched off, and one set to Never does not ring.
    bool callRingsForToken(const QString &token) const;
    // Display name for a token, so a cross-conversation search hit can say
    // WHICH conversation it is in. Empty for an unknown token.
    Q_INVOKABLE QString displayNameForToken(const QString &token) const;
    Q_INVOKABLE bool archivedAt(int index) const;
    Q_INVOKABLE void setArchived(int index, bool archived);
    // The user is talking in this room: an archived one comes back out of the archive at once (the
    // row returns to the list) and the server is told. Not archived, or unknown: nothing happens.
    void unarchiveIfArchived(const QString &token);
    Q_INVOKABLE bool importantAt(int index) const;
    Q_INVOKABLE void setImportant(int index, bool important);
    Q_INVOKABLE void updateLastMessage(const QString &token, const QString &author, const QString &text);

    bool isLoading() const { return m_loading; }
    int totalUnread() const { return m_totalUnread; }

    // Whether a chat set to Never still adds to unread NUMBERS (its badge, a folder's
    // total, the tray and taskbar count). Off by default: they muted it so as not to
    // be told about it. Changing it recounts at once. See countedUnread().
    void setCountMutedChats(bool on);
    void setThreadListModel(ThreadListModel *threads) { m_threads = threads; }
    // The user's own Nextcloud user id (not always the login name ApiClient holds): to tell a message
    // of ours from someone else's when working out how many of a chat's unread messages sit in topics
    // the user silenced. Without it the login name is used.
    void setSelfUserId(const QString &id)
    {
        if (id == m_selfUserId)
            return;
        m_selfUserId = id;
        // Another account: nothing worked out for the last one may be applied to this one, and an
        // answer still on its way for the last one must be dropped when it arrives (m_silencedGen).
        ++m_silencedGen;
        m_silencedUnread.clear();
        m_topicMutedUnread.clear();
        m_backgroundTopicMutedUnread.clear();
        m_backgroundChecked.clear();
        m_backgroundFailed.clear();
        m_backgroundInFlight.clear();
        m_silencedTopicsCache.clear();
        m_silencedInFlight.clear();
        m_localUnread.clear();
    }
    // The user's levels for the topics of this chat changed (silenced, un-silenced, or learned from the
    // server): the figure of how much of its unread is in silenced topics is worked out again.
    void noteTopicLevelsChanged(const QString &token);
    // Exact unread counts from the open room's topic strip. A negative count releases its override.
    void setTopicMutedUnread(const QString &token, int count);
    // The topics' seen points of `token` moved (Mark as read): its muted figure is worked out again.
    void topicsSeenChanged(const QString &token);
    // The grey (muted) number the list shows for `token`.
    int mutedUnreadForToken(const QString &token) const;
    // The user's own debug-log room (#193, core/DebugLogLogic.h) never enters the list: refresh()
    // drops it where the server's list becomes the model's, so every view, filter, count, badge,
    // popup, ring and picker that reads this model is spared it. A changed rule reloads the list.
    void setDebugRoomRule(const talq::debuglog::HideRule &rule);
    // Whether refresh() held `token` back, for lists the server sends apart from this model
    // (search hits).
    bool isHiddenRoom(const QString &token) const { return m_hiddenTokens.contains(token); }
    // What the server says is unread in this room, whatever is SHOWN (UnreadCountRole
    // is 0 for a muted chat that is not counted). For "is there something to read".
    int rawUnreadAt(int index) const;

signals:
    void loadingChanged();
    void countChanged();
    void totalUnreadChanged();
    void errorOccurred(const QString &error);
    // The server answered the list with 401: maybe it no longer takes the password.
    void unauthorized();
    // Emitted when a conversation gets new unread messages (see NewUnreadInfo).
    // The room list carries only the LAST message of a room, so what a popup can be
    // decided from is limited; main.cpp reads the real messages when that is not
    // enough (core/ToastGatePolicy.h, needsCatchUp).
    void newUnreadMessage(const NewUnreadInfo &info);
    // Emitted when someone starts a call in a conversation
    void incomingCallDetected(const QString &conversationName, const QString &token, int callFlag);
    // The server's room list was read and the model now holds it (every successful refresh).
    void listRefreshed();

private:
    int indexOfToken(const QString &token) const;
    void fetchUserStatuses();
    void takeRoomStatuses();   // the partners' presence that came with the room list
    // Re-sort in place after a change that moves a row (favouriting).
    void resort();

    struct UserStatus {
        QString state;
        QString message;
        QString icon;
        bool operator==(const UserStatus &other) const {
            return state == other.state && message == other.message && icon == other.icon;
        }
        bool operator!=(const UserStatus &other) const { return !(*this == other); }
    };
    void applyUserStatuses(const QHash<QString, UserStatus> &statuses);

    ApiClient *m_api;
    QVector<Conversation> m_conversations;
    QHash<QString, UserStatus> m_userStatuses;  // userId → UserStatus
    QHash<QString, bool> m_callState;        // persistent call state — survives across refreshes
    bool m_callStateSeeded = false;          // true after first load — prevents ringing for stale calls
    QTimer m_autoRefreshTimer;
    QTimer m_statusPollTimer;
    // Watchdog for the m_loading latch. m_loading is cleared only inside the
    // /room reply callback; if that reply never completes (a hung/half-open
    // connection with no transfer timeout), m_loading would stay true forever
    // and EVERY later refresh() would early-return at `if (m_loading) return;`
    // — the list freezes until an app restart. The watchdog force-clears the
    // latch and retries so it can self-heal.
    QTimer m_loadWatchdog;
    bool m_loading = false;
    // Set when a refresh() is requested while one is already in flight (e.g. a
    // push arrives mid-load). Instead of silently dropping it, we run one more
    // refresh after the in-flight one completes, so new rooms are never missed.
    bool m_pendingRefresh = false;
    // Every refresh() that sends a request takes the next number. applyReadAnswer notes, per room,
    // the number of the newest refresh sent by then: a refresh with a number not above it may
    // have been built before that read, so it keeps the read's marker and unread numbers.
    quint64 m_refreshSeq = 0;
    QHash<QString, quint64> m_readAnsweredAt;
    int m_totalUnread = 0;
    bool m_countMutedChats = false;
    // For a chat with silenced topics: how many of its `forUnread` unread messages are in them, worked
    // out from the chat's newest messages (core/ToastGatePolicy.h silencedUnreadCount). The chat's
    // shown number leaves them out (countedUnreadOf), so a topic the user silenced does not keep
    // lighting up its chat, the folder and the tray. Recomputed whenever the chat's unread or the set
    // of silenced topics changes; until then the old figure (clamped to the unread) stands.
    // It is valid only for the chat's read position it was worked out at (`lastRead`) and while the
    // unread has not fallen below it: otherwise (read elsewhere, partly read) it is not applied.
    // `lastMsg`: the newest message of the room list it was worked out for. `verifiedAtMs`: when the
    // server last confirmed the silenced topics; a figure above 0 is only believed for a few minutes
    // (a topic may be switched back on from another device at any time) and then asked again.
    // `ids`: the silenced messages themselves, so messages newer than a local figure can be split too.
    // `own` / `ownIds`: the user's OWN messages after the marker, found by the same walk (Talk's unread
    // counts them; core/ToastGatePolicy.h ownUnreadCount). Same validity rules as `silenced`, but
    // applied whether or not muted things are counted: an own message is never unread.
    struct SilencedUnread { int forUnread = 0; int lastRead = 0; int lastMsg = 0; QString topicsKey;
                            int silenced = 0; qint64 verifiedAtMs = 0; QVector<int> ids;
                            int own = 0; QVector<int> ownIds; };
    QHash<QString, SilencedUnread> m_silencedUnread;
    // Per-topic seen points can leave unread topics after the room's unread reaches zero.
    QHash<QString, int> m_topicMutedUnread;
    QHash<QString, int> m_backgroundTopicMutedUnread;
    QHash<QString, int> m_backgroundChecked; // room -> last message id checked
    QSet<QString> m_backgroundInFlight;
    QSet<QString> m_backgroundFailed; // retried on the next room-list refresh
    ThreadListModel *m_threads = nullptr;
    void refreshBackgroundTopicMuted();
    // The silenced topics of each chat, read from the settings once and kept (the list refreshes on
    // every push); noteTopicLevelsChanged drops an entry.
    mutable QHash<QString, QSet<int>> m_silencedTopicsCache;
    QSet<int> silencedTopicsFor(const QString &token) const;
    QSet<QString> m_silencedInFlight;
    QString m_selfUserId;
    talq::debuglog::HideRule m_debugRoomRule;
    QSet<QString> m_hiddenTokens;   // what the last refresh held back (setDebugRoomRule)
    int m_silencedGen = 0;          // bumped on an account change: older answers are dropped
    // The walk's figures for `c` when they still apply (its validity rules), else null.
    const SilencedUnread *walkFigureOf(const Conversation &c) const;
    int silencedUnreadOf(const Conversation &c) const;
    // Of those, how many are newer than `afterId` (0 while the figure does not apply).
    int silencedNewerThan(const Conversation &c, int afterId) const;
    // The user's own messages among the room's unread (0 while no figure applies), and how many of
    // them are newer than `afterId`.
    int ownUnreadOf(const Conversation &c) const;
    int ownNewerThan(const Conversation &c, int afterId) const;
    void reclassifySilenced();
    // Every message of room `token` after its read marker `lastRead`, newest pages first, for
    // reclassifySilenced: one page of the newest, then 200 at a time further back until a page
    // reaches the marker or the room's start, at most kUnreadWindowCap rows. A later page that
    // fails ends the walk with what was read (ok): the older unread then stay in the coloured
    // number. Never marks anything read.
    static constexpr int kUnreadWindowCap = 1000;
    void fetchUnreadWindow(const QString &token, int lastRead, int unread, ApiClient::ArrayCallback done);
    // See setLocalUnread.
    struct LocalUnread { int lastRead = 0; int upTo = 0; int serverCounted = 0; int unseen = 0;
                         int muted = 0; bool mentionFree = false; };
    QHash<QString, LocalUnread> m_localUnread;
    // The local figures of `c` when they still hold, and in `newer` what the server counts after
    // them; false when the server's number is to be shown.
    bool localUnreadOf(const Conversation &c, LocalUnread *out, int *newer) const;
    // Of `newer` (localUnreadOf), the silenced share and the user's own share, never more than it.
    void splitNewer(const Conversation &c, const LocalUnread &lu, int newer,
                    int *newerSilenced, int *newerOwn) const;
    // The room's unread-mention flag as shown: off when every message that could carry it was seen
    // here (setLocalUnread).
    bool shownMentionOf(const Conversation &c, bool direct) const;
    // The unread number SHOWN for a room: 0 for a muted chat unless muted chats count.
    int countedUnreadOf(const Conversation &c) const;
    // What countedUnreadOf leaves out, including unread in silenced topics past the room marker.
    int mutedUnreadOf(const Conversation &c) const;
    // Recompute m_totalUnread (and tell the views) after a change that alters what counts.
    void recountUnread();
};
