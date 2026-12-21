#pragma once

#include <QObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QImage>
#include <QUrl>
#include <QUrlQuery>
#include <QVector>
#include <QTimer>
#include <functional>
#include "EntryTransport.h"
#include "MentionCandidate.h"
#include "BotInfo.h"
#include "NcFileEntry.h"
#include "NcUser.h"
#include "Reminder.h"
#include "RoomParticipant.h"
#include "SearchHit.h"

/**
 * HTTP client for Nextcloud OCS API.
 * Handles authentication headers, base URL construction, and OCS response unwrapping.
 */
class ApiClient : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString serverUrl READ serverUrl WRITE setServerUrl NOTIFY serverUrlChanged)
    Q_PROPERTY(bool authenticated READ isAuthenticated NOTIFY authenticatedChanged)
    Q_PROPERTY(bool serverReachable READ isServerReachable NOTIFY serverReachabilityChanged)

public:
    explicit ApiClient(QObject *parent = nullptr);

    using Callback = std::function<void(bool success, const QJsonObject &data, int statusCode)>;
    using ArrayCallback = std::function<void(bool success, const QJsonArray &data, int statusCode)>;

    // Configuration
    QString serverUrl() const { return m_serverUrl; }
    void setServerUrl(const QString &url);
    void setCredentials(const QString &user, const QString &password);
    bool isAuthenticated() const { return !m_user.isEmpty() && !m_password.isEmpty(); }
    QString user() const { return m_user; }

    // ── The canonical uid, for building WebDAV paths ──────────────────────
    // `m_user` is the LOGIN NAME -- whatever the person typed, straight out of
    // Login Flow v2's `loginName`. WebDAV addresses a home by the canonical
    // uid instead (`/remote.php/dav/files/<uid>/...`), and the two are only
    // the same string on a plain local-account server. On any LDAP or
    // email-login deployment they differ, and every DAV URL built from the
    // login name 404s for every user and every file.
    //
    // AuthManager already learns the real uid from OCS `cloud/user` (`id`) on
    // both the fresh-login and session-restore paths; this is where it lands.
    // davUser() falls back to the login name so a DAV call made before
    // fetchUserInfo() returns behaves exactly as it did before, rather than
    // building a URL with an empty user segment.
    void setDavUserId(const QString &uid);
    QString davUser() const { return m_davUserId.isEmpty() ? m_user : m_davUserId; }

    // True once the canonical uid has actually been set (setDavUserId), i.e.
    // davUser() is the uid and not the login-name fallback above. Code that
    // must never address the wrong home (folder sync) checks this first.
    bool davUserKnown() const { return !m_davUserId.isEmpty(); }

    // Percent-encodes a DAV-relative path for use in a URL, leaving '/'
    // intact as the separator. The one encoding rule for every DAV URL this
    // client builds -- see listNextcloudFolder, which established it.
    static QString encodeDavPath(const QString &path);

    // "/remote.php/dav/files/<uid>/<relPath>", both parts through
    // encodeDavPath. EMPTY while the uid is not known (davUserKnown()), never
    // a path built from the login-name fallback. Append to the server URL as
    // every other DAV path is (davRequest / getAbsoluteUrl do that).
    QString davFilePath(const QString &relPath) const;

    // The entity tag of a WebDAV reply: the `OC-ETag` header if present, else
    // `ETag`, byte for byte -- quotes and a weak `W/` prefix are kept, nothing
    // is normalised, so the value can go straight back into an `If-Match`.
    // Empty when the reply carries neither (or `r` is null).
    static QByteArray davEtag(const QNetworkReply *r);

    // ── Server reachability ───────────────────────────────────────────────
    // Whether the Nextcloud server is answering REST requests at all. This is
    // the authoritative "is the server connection working" signal: it is
    // derived from every finished reply — an HTTP response (any status, even
    // 401/500) proves the server is reachable; a transport failure with no
    // HTTP status (DNS fail, connection refused/timeout, no route) is a
    // "miss", and after a couple of consecutive misses we declare the server
    // offline. Optimistic at startup (true until proven otherwise). The two
    // realtime WebSockets (SignalingClient/PushClient) are secondary — they
    // are absent on servers without an HPB and so can't stand in for this.
    bool isServerReachable() const { return m_serverReachable; }

    // Reachable AND not visibly broken. A run of 5xx means the box is up but
    // the application behind it is not, which looks identical to a blocked
    // network from the client unless it is counted separately.
    bool isServerHealthy() const
    { return m_serverReachable && m_serverErrorStreak < kServerErrorStreak; }
    // Active lightweight health check — an unauthenticated GET of the
    // server's /status.php (Nextcloud's canonical health endpoint). Feeds the
    // same reachability tracker, so it can both confirm an outage fast and
    // detect recovery. Safe to call any time (window-activation, manual). A
    // no-op while the server URL is unset or a probe is already in flight.
    // With doors (below) and offline, EntryController checks every entry instead.
    Q_INVOKABLE void probeReachability();

    // ── Ways in to the server (#185) ──────────────────────────────────────
    // The server URL above stays CANONICAL: the identity of every key, cache and
    // credential, the HPB hello and every link for people. The entries are ways in
    // to that same Nextcloud: [0] is home (the server URL itself), then the doors
    // the organisation's signed brand file lists and the user accepted
    // (EntryController builds the list). The active entry is transport only: the
    // one hook in m_nam (core/EntryTransport.h) sends every request aimed at the
    // server's origin to the active entry's origin. Fewer than two entries = home
    // alone, and then nothing here changes anything. Spec:
    // docs/superpowers/specs/2026-12-07-server-entry-failover-design.md.
    void setEntries(const QStringList &entries);
    const QList<QUrl> &entries() const { return m_route.entries; }
    bool hasDoors() const { return m_route.hasDoors(); }
    int activeEntry() const { return m_route.active; }
    // The server URL on the active entry's origin (its path kept), for what is not
    // an HTTP request through m_nam: notify_push's socket. The server URL on home.
    QString activeServerUrl() const;
    // Change the way in. Closes the pooled connections, so nothing new queues onto
    // the entry being left (requests already sent stay where they were sent), and
    // keeps the cookie jar: the Nextcloud session goes on through the new entry.
    // Emits activeEntryChanged, NEVER serverUrlChanged: the account did not change.
    void setActiveEntry(int index);
    // U3: an address on a door's origin as the server's; anything else unchanged.
    // For every reader of reply->url() / reply->request().url(), which carry the
    // entry the request really went to.
    QUrl canonicalUrl(const QUrl &url) const;
    // D10: while a door's 401 is unconfirmed no authenticated request leaves but the
    // probe (sendAuthProbe), and the app shows "Connecting…" (offline).
    void setDoorAuthHold(bool on);
    bool doorAuthHold() const { return m_route.authHold; }
    // EntryController's own requests, each to one entry whatever the active one is,
    // and read by EntryController only. GET <entry>/status.php without credentials
    // or cookies (5.3); the caller ends it at kHealthCheckTimeoutMs.
    QNetworkReply *sendHealthCheck(int entry);
    // GET cloud/user with the app password: the one probe per hold-down of D10, ended
    // after 5 s like a health check (spec 5.15 rule 12).
    QNetworkReply *sendAuthProbe(int entry);
    // GET cloud/user for AuthManager, as get("cloud/user") but marked: only its 2xx (and
    // the probe's) proves that the password gets through an entry (spec 5.15 rule 9).
    void fetchCurrentUser(Callback callback);
    // The HTTP status a reply's owner acts on: 0 (no answer) for a 401 that came
    // through a door while a door's 401 is being confirmed (spec 5.15 rule 8), else the
    // real status. Every reader of a Nextcloud reply that acts on a 401 uses this.
    static int httpStatusOf(const QNetworkReply *reply) { return talq::entry::ownerStatusOf(reply); }
    // beforeOffline: the reachability count is about to say "offline"; true = an
    //   entry choice started and ends with entryChoiceDone (spec 5.4: offline only
    //   when no entry is healthy). offlineRecheck: the offline re-probe is due; true
    //   = EntryController checks every entry instead (5.5). Both only with doors.
    struct EntryHooks {
        std::function<bool()> beforeOffline;
        std::function<bool()> offlineRecheck;
    };
    void setEntryHooks(EntryHooks hooks) { m_entryHooks = std::move(hooks); }
    // The entry choice has ended: found = an entry is healthy and active (online);
    // else offline, as today.
    void entryChoiceDone(bool found);

    // OCS API calls — return data from ocs.data
    void get(const QString &path, const QUrlQuery &params, Callback callback);
    void get(const QString &path, Callback callback);
    void getArray(const QString &path, const QUrlQuery &params, ArrayCallback callback);
    void getArray(const QString &path, ArrayCallback callback);
    void post(const QString &path, const QJsonObject &body, Callback callback);
    void post(const QString &path, Callback callback);
    void put(const QString &path, const QJsonObject &body, Callback callback);
    void del(const QString &path, Callback callback);
    void del(const QString &path, const QUrlQuery &params, Callback callback);
    void del(const QString &path, const QJsonObject &body, Callback callback);
    // "Must-complete" DELETE: bounded backoff retry on confirmed
    // non-delivery (statusCode 0 / 5xx) so a lost request on a high-latency
    // /flaky link still lands (leaveCall, status revert). onDone(ok,status)
    // fires once, on success or after giving up. Never blocks the UI.
    void delMustComplete(const QString &path, const QJsonObject &body,
                         QObject *context,
                         std::function<void(bool ok, int statusCode)> onDone,
                         int attempt = 0);
    void setNotificationLevel(const QString &token, int level, Callback callback = nullptr);

    // Raw GET — caller handles the reply (for reading headers)
    QNetworkReply *getRaw(const QString &path, const QUrlQuery &params = QUrlQuery());

    // Raw POST via OCS path
    QNetworkReply *postRaw(const QString &path, const QByteArray &body = QByteArray());

    // POST with absolute path (no OCS prefix) — for non-OCS endpoints like notify_push
    QNetworkReply *postAbsoluteUrl(const QString &path, const QByteArray &body = QByteArray());

    // PUT with absolute path — for WebDAV file uploads
    // Bytes first..last (inclusive) of a file on the server, for playing it while it is fetched.
    QNetworkReply *getFilePart(const QString &path, qint64 first, qint64 last);
    QNetworkReply *putAbsoluteUrl(const QString &path, const QByteArray &body);

    // Generic WebDAV verb (MKCOL / MOVE / PUT) with an absolute path, used by the
    // chunked large-file upload. `body` may be empty (MKCOL/MOVE); `headers`
    // carries Destination / OC-Total-Length etc.
    // A non-zero `transferTimeoutMs` is Qt's inactivity timeout, as for
    // getAbsoluteUrl; 0 = none (every existing caller).
    // `followRedirects` true (the default, every existing caller) leaves the
    // request's redirect policy unset, so Qt's default applies as before. false
    // sets ManualRedirectPolicy: the caller gets the 3xx itself. Folder sync
    // passes false: a followed PUT redirect reads as a successful upload of a
    // file the server never stored at this path.
    QNetworkReply *davRequest(const QByteArray &verb, const QString &path,
                              const QByteArray &body = QByteArray(),
                              const QMap<QByteArray, QByteArray> &headers = {},
                              int transferTimeoutMs = 0,
                              bool followRedirects = true);

    // GET with absolute path (no OCS prefix, no OCS headers). A non-zero
    // `transferTimeoutMs` is Qt's inactivity timeout (see makeRequest): a
    // stalled transfer errors out instead of hanging, a progressing one never
    // trips it. 0 keeps the old behaviour -- no timeout -- for existing callers.
    // `followRedirects` true (the default: avatars, previews, every existing
    // caller) leaves the redirect policy unset, so Qt's default applies as
    // before. false sets ManualRedirectPolicy: Qt never follows (nor queues a
    // follow-up request carrying the Basic credentials) and the caller gets the
    // 3xx itself. Folder sync's GET of the shared file passes false.
    QNetworkReply *getAbsoluteUrl(const QString &path, int transferTimeoutMs = 0,
                                  bool followRedirects = true);

    // Lifetime wiring shared by every context-taking endpoint -- and by any
    // caller outside this class that binds a raw reply's handlers to its own
    // context (MessageListModel::fetchFileBytes).
    //
    // The per-endpoint `finished` handler is deliberately bound to the
    // CALLER's context so it cannot touch a destroyed dialog. But that
    // gating also means Qt severs it when the context dies — and the only
    // reply->deleteLater() lived inside it. The reply, parented to the
    // long-lived m_nam and absent from m_pendingReplies, then completed,
    // buffered its whole body, and survived to app exit. Closing a dialog
    // over a slow link was enough.
    static void bindReplyLifetime(QNetworkReply *reply, QObject *context);

    // Fetch a rendering from Nextcloud's preview endpoint. `maxDim` caps the
    // larger edge in pixels (aspect ratio is preserved). `context` is the
    // QObject that owns the callback — if it dies before the reply arrives,
    // the callback is auto-disconnected (prevents use-after-free).
    // `transferTimeoutMs` as for getAbsoluteUrl; 0 = none.
    void fetchFileImage(int fileId, int maxDim, QObject *context,
                        std::function<void(const QImage &, const QString &error)> callback,
                        int transferTimeoutMs = 0);

    // Fetch mention candidates for a room (Nextcloud Talk v4 API). Same
    // context-safety contract as fetchFileImage.
    void fetchMentions(const QString &token, const QString &search, QObject *context,
                       std::function<void(const QVector<MentionCandidate> &)> callback);

    // NC Talk bot framework. fetchEnabledBots returns bots configured for
    // the given conversation (available to room participants). fetchAllBots
    // returns every bot installed on the server (admin-only — non-admins
    // get an empty list with ok=true). setBotEnabled flips the state
    // (POST to enable, DELETE to disable; moderator+ required).
    void fetchEnabledBots(const QString &token, QObject *context,
                          std::function<void(bool ok, const QVector<BotInfo> &)> callback);
    void fetchAllBots(QObject *context,
                      std::function<void(bool ok, const QVector<BotInfo> &)> callback);
    void setBotEnabled(const QString &token, int botId, bool enabled, QObject *context,
                       std::function<void(bool ok, int httpStatus)> callback);

    // Full-text search within a conversation via Nextcloud unified-search.
    void searchInConversation(const QString &token, const QString &query,
                              QObject *context,
                              std::function<void(bool ok, const QVector<SearchHit> &)> callback);

    // Full-text search across EVERY conversation (`unified-search`, provider
    // `talk-message`). TalQ only ever searched the room you already had open,
    // so a message you remembered but could not place was unfindable. Each hit
    // carries its own conversation token, because that is the point.
    void searchAllConversations(const QString &query, QObject *context,
                                std::function<void(bool ok, const QVector<SearchHit> &)> callback);

    // WebDAV PROPFIND on /remote.php/dav/files/<uid>/<path>. Lists immediate
    // children. `path` is the user-root-relative path, empty for root.
    // Callback gets the HTTP status and an error string on failure so the UI
    // can distinguish offline / auth-expired / server-error.
    void listNextcloudFolder(const QString &path, QObject *context,
                             std::function<void(bool ok,
                                                const QVector<NcFileEntry> &entries,
                                                int httpStatus,
                                                const QString &error)> callback);

    // Share an existing Nextcloud file/folder into the given Talk room.
    // `context` owns the callback — if it dies before the reply arrives,
    // the callback is auto-disconnected (prevents use-after-free). The
    // callback's `message` is the server-provided human-readable reason on
    // failure (from OCS meta.message or the network error string).
    void shareNextcloudFileToChat(const QString &token, const QString &path,
                                  QObject *context,
                                  std::function<void(bool ok,
                                                     int httpStatus,
                                                     const QString &message)> callback);

    // Schedule a reminder for a chat message. NC Talk server persists this
    // and sends a notification when the time comes. On a refusal the callback
    // gets the HTTP status (0 = never reached the server) and Talk's machine
    // code from ocs.data.error ("" when none): a code to map, never to show.
    void setMessageReminder(const QString &token, int messageId,
                            const QDateTime &when,
                            QObject *context,
                            std::function<void(bool ok, int httpStatus,
                                               const QString &errorCode)> callback);
    void cancelMessageReminder(const QString &token, int messageId,
                               QObject *context,
                               std::function<void(bool ok, const QString &error)> callback);
    void fetchUpcomingReminders(QObject *context,
                                std::function<void(bool ok,
                                                   const QVector<Reminder> &)> callback);

    // User autocomplete for starting new chats (`itemType=call` scopes to
    // users the caller is allowed to start a conversation with).
    void searchNcUsers(const QString &query, QObject *context,
                       std::function<void(bool ok, const QVector<NcUser> &)> callback);

    // Create a new Talk room. For a one-to-one, pass roomType=1 + invite=<userId>.
    // For a group, pass roomType=2 + roomName; invite participants afterwards
    // via addRoomParticipant. Callback receives the new room's token.
    // `extraParams` is merged into the create body and exists for Talk 24
    // conversation presets: a preset is applied by sending its `parameters`
    // map (listable, messageExpiration, …) alongside `preset: <identifier>`.
    // It is a trailing default argument specifically so the two pre-existing
    // callers (NewChatDialog's 1:1 + group paths, and CallManager's
    // 1:1-to-group promotion) keep compiling untouched.
    void createRoom(int roomType, const QString &roomName, const QString &invite,
                    QObject *context,
                    std::function<void(bool ok,
                                       const QString &token,
                                       const QString &error)> callback,
                    const QJsonObject &extraParams = QJsonObject());

    // ── Talk 24: conversation tags ────────────────────────────────────────
    // Capability: `conversation-tags`. Tags are PER-USER, not per-room: two
    // participants in the same conversation see different tags. Gate every one
    // of these on AuthManager::supportsConversationTags() — an older server
    // 404s the route, which is indistinguishable from a network failure.
    // NOTE the API version: tags are v4, but presets below are v1.
    void fetchConversationTags(ArrayCallback callback);
    void createConversationTag(const QString &name, Callback callback);
    void renameConversationTag(const QString &tagId, const QString &name, Callback callback);
    void deleteConversationTag(const QString &tagId, Callback callback);
    // REPLACES the conversation's whole tag set — [] unassigns all. To add one
    // tag you must send every tag it already had plus the new one; build the
    // list with talq::toggledTagSet() rather than by hand.
    void assignConversationTags(const QString &token, const QStringList &tagIds,
                                Callback callback);

    // ── Talk 24: conversation presets ─────────────────────────────────────
    // Capability: `conversation-presets`. Returns
    // [{identifier, name, description, parameters:{...}}] — the server's
    // create-time templates, including "voiceroom". Version is v1, NOT v4.
    void fetchRoomPresets(ArrayCallback callback);
    // #78 (add-to-call) -- fetch a room's participants; callback receives the raw
    // participant objects (used to resolve a userId -> attendeeId before ringing).
    // Adding a user reuses the existing addRoomParticipant below (group rooms
    // only; NC rejects it for one-to-one rooms).
    void fetchParticipants(const QString &token, QObject *context,
                           std::function<void(bool ok, const QJsonArray &participants,
                                              const QString &error)> callback);
    // #78 -- ring an existing room attendee into the ongoing call (spreed
    // POST /call/{token}/ring/{attendeeId} -> sendCallNotificationForAttendee).
    void ringAttendee(const QString &token, int attendeeId,
                      QObject *context,
                      std::function<void(bool ok, const QString &error)> callback);

    // Add a participant to an existing room.
    //
    // `source` is Talk's share-type discriminator and MUST match where the id
    // came from: "users" for an account, "groups" for a Nextcloud group,
    // "circles" for a Team. Until 0.65.3 this was hard-coded to "users", so
    // picking a group in the invite UI sent the GROUP's id as if it were an
    // account — the server found no such user and refused, which surfaced as
    // "Room created, some invites failed" in the create dialog and as nothing
    // at all in the existing-room panel. The picker had been advertising
    // groups and Teams with their own glyph the whole time.
    //
    // Defaulted so the many existing user-only call sites are unaffected;
    // anything that offers groups must pass NcUser::source through verbatim.
    void addRoomParticipant(const QString &token, const QString &userId,
                            QObject *context,
                            std::function<void(bool ok, const QString &error)> callback,
                            const QString &source = QStringLiteral("users"));

    // --- 0.65.3 ----------------------------------------------------------
    // ⚠ Room endpoints are v4; chat and thread endpoints are v1. Not
    // interchangeable — sending a chat path at v4 404s silently.

    // Pin/unpin a conversation to the top of the list (`favorites`).
    // POST to set, DELETE to clear; no body either way.
    void setFavorite(const QString &token, bool favorite, Callback callback = {});

    // Per-room "ring me when a call starts here" (`notification-calls`).
    // Independent of the chat notification level.
    void setNotificationCalls(const QString &token, bool notify, Callback callback);

    // The user's Note to self room (`note-to-self`). GET, and it CREATES the
    // room on first call — which is why a TalQ-only user has never had one.
    void fetchNoteToSelf(Callback callback);

    // Remove a pin (`pinned-messages`). Moderator-only server-side, same as
    // pinning.
    void unpinMessage(const QString &token, int messageId, Callback callback = {});

    // Messages either side of one id, in a single request (`chat-get-context`).
    // Replaces walking history backwards a page at a time to reach a search hit.
    // Returns a LIST of TalkChatMessage -> ArrayCallback.
    void fetchMessageContext(const QString &token, int messageId, int limit,
                             ArrayCallback callback);

    // The server's list of recently-active threads (`threads`), instead of
    // inferring the topic list from a window of recent chat messages.
    // Returns a LIST of TalkThreadInfo, so ArrayCallback: the OCS envelope is
    // already unwrapped by the time the callback runs, and `ocs.data` here is
    // an array, not an object.
    void fetchRecentThreads(const QString &token, int limit, ArrayCallback callback);

    // Call recording (`recording-v1`). Both routes are v1 and BOTH are
    // #[RequireLoggedInModeratorParticipant] server-side, so callers must gate
    // on moderator status rather than let a 403 surface as a generic failure.
    // `status` on start is Talk's recording mode: 1 = video, 2 = audio-only
    // (Room::RECORDING_VIDEO / RECORDING_AUDIO).
    void startRecording(const QString &token, int status, Callback callback);
    void stopRecording(const QString &token, Callback callback);

    // Per-TOPIC notification level (`threads`), independent of the room's.
    // Levels are Talk's usual 0 default / 1 always / 2 mention-only / 3 never.
    // v1, and keyed by the topic's ROOT message id.
    void setThreadNotificationLevel(const QString &token, int threadId, int level,
                                    Callback callback);

    // One topic's state (`threads`): { thread, attendee, first, last }. The
    // user's own level for it is attendee.notificationLevel. The popup gate asks
    // this for a message in a chat that is NOT open, where no topic list is
    // loaded, before deciding whether to show it. v1; a 404 means no such topic.
    void fetchThread(const QString &token, int threadId, Callback callback);
    // Gives a topic a new title, for everyone (`threads`). 403 = not yours and you are no moderator.
    void renameThread(const QString &token, int threadId, const QString &title, Callback callback);

    // The newest `limit` messages of a chat, WITHOUT touching its read state: the
    // popup gate reads a room it is not showing, to see a mention or a topic that
    // the room list's single last message hides. setReadMarker=0 and
    // markNotificationsAsRead=0 are the whole point -- without them the server
    // marks the room read and clears its notifications, i.e. swallows the very
    // unread state being judged. The page is in no particular order.
    void fetchLatestMessages(const QString &token, int limit, ArrayCallback callback);
    // The `limit` messages before message `beforeId` (lookIntoFuture=0 with lastKnownMessageId),
    // newest first, again without touching the read state: the next page back after
    // fetchLatestMessages, to reach a read marker more than one page away. limit <= 200 (Talk's cap).
    // At the start of the room the server answers 304 with no body, which reaches the callback as
    // ok=false.
    void fetchMessagesBefore(const QString &token, int beforeId, int limit, ArrayCallback callback);

    // Per-topic seen positions kept by the server app `talq_thread_read` (only when the capability
    // says it is there: ServerCapabilities::supportsThreadReadSync). The answers are the OCS data
    // as it stands: { token, seen: { "<bucket>": id } } per room, { rooms: { token: {...} } } for all.
    // postTopicSeen sends `seen` (bucket -> message id); the server keeps the max per bucket and
    // answers with the merged map.
    void fetchTopicSeen(const QString &token, Callback callback);
    void fetchAllTopicSeen(Callback callback);
    void postTopicSeen(const QString &token, const QJsonObject &seen, Callback callback);

    // Archive a conversation out of the default list without leaving it
    // (`archived-conversations-v2`), and mark one important so it still
    // notifies while archived (`important-conversations`). POST sets, DELETE
    // clears; no body either way. Both v4.
    void setArchived(const QString &token, bool archived, Callback callback = {});
    void setImportant(const QString &token, bool important, Callback callback = {});

    // --- Polls (`talk-polls`), all v1 -----------------------------------
    // fetchPoll returns the poll incl. `options`, `votes`, `votedSelf` and
    // `status` (0 open / 1 closed / 2 draft). votePoll sends the chosen option
    // indices; an empty list retracts. closePoll ends it (author/moderator).
    //
    // WARNING for createPoll: the server REFUSES a poll in a one-to-one room
    // with 400 {"error":"room"} (PollController.php:96) -- only group and
    // public conversations may have polls. Callers must hide the action there
    // rather than surface that error.
    void fetchPoll(const QString &token, int pollId, Callback callback);
    void votePoll(const QString &token, int pollId, const QList<int> &optionIds,
                  Callback callback);
    void closePoll(const QString &token, int pollId, Callback callback);
    // `draft` saves it as a reusable template instead of posting it. Drafts
    // are moderator-only server-side and gated on `talk-polls-drafts`.
    void createPoll(const QString &token, const QString &question,
                    const QStringList &options, int resultMode, int maxVotes,
                    int threadId, Callback callback, bool draft = false);

    // Every topic this user follows, across ALL conversations (`threads`).
    // Each entry carries its own `thread.roomToken`, so this is the only view
    // in TalQ that crosses conversation boundaries by design.
    void fetchSubscribedThreads(int limit, ArrayCallback callback);

    // Poll drafts (`talk-polls-drafts`): list the room's saved drafts, and
    // post a new poll from one (the saved template stays available).
    void fetchPollDrafts(const QString &token, ArrayCallback callback);
    void publishPollDraft(const QString &token, const QJsonObject &draft,
                          int threadId, Callback callback);

    // AI chat summary (`chat-summary-api`). Needs a TaskProcessing text
    // provider installed on the server; without one the capability is absent
    // and this must never be offered.
    void summarizeChat(const QString &token, int fromMessageId, Callback callback);

    // Nextcloud's TaskProcessing API. The chat summary is scheduled, not
    // computed inline: summarizeChat returns 201 {taskId}, and the text
    // arrives here once the task reaches status STATUS_SUCCESSFUL.
    void fetchTaskResult(int taskId, Callback callback);
    // Speech-to-text for voice messages (VoiceTranscriptService). The schedule POST is
    // never replayed after a transport error (a second POST is a second task), and
    // its 401, "this user cannot open that file", is kept out of the entry layer.
    // `language` empty = not sent (the provider detects it).
    void fetchTaskTypes(Callback callback);
    void findTasksByCustomId(const QString &appId, const QString &customId, Callback callback);
    void scheduleSpeechToText(qint64 fileId, const QString &appId, const QString &customId,
                              const QString &language, Callback callback);
    void cancelTask(int taskId, Callback callback);

    // --- Breakout rooms (`breakout-rooms-v1`), all v1 -------------------
    // Moderator-only. `mode`: 1 automatic (server splits people), 2 manual
    // (attendeeMap decides), 3 free (participants pick). `amount` is how many
    // rooms. configure CREATES them; start/stop open and close them; remove
    // deletes them entirely.
    void configureBreakoutRooms(const QString &token, int mode, int amount,
                                const QString &attendeeMapJson, Callback callback);
    void removeBreakoutRooms(const QString &token, Callback callback);
    void startBreakoutRooms(const QString &token, Callback callback);
    void stopBreakoutRooms(const QString &token, Callback callback);
    // A message sent into every breakout room at once.
    void broadcastToBreakoutRooms(const QString &token, const QString &message,
                                  Callback callback);

    // Room management — rename, description, delete, leave.
    void setRoomName(const QString &token, const QString &name,
                     QObject *context,
                     std::function<void(bool ok, const QString &error)> callback);
    void setRoomDescription(const QString &token, const QString &description,
                            QObject *context,
                            std::function<void(bool ok, const QString &error)> callback);
    // #25 — set a conversation's (group's) avatar from an image file. Multipart
    // POST to the Talk room-avatar API. Moderator-only server-side. On success the
    // caller should invalidate any cached "room/<token>" avatar + reload.
    void setRoomAvatar(const QString &token, const QString &imagePath,
                       QObject *context,
                       std::function<void(bool ok, const QString &error)> callback);
    // Back to the picture the server draws itself.
    void deleteRoomAvatar(const QString &token, QObject *context,
                          std::function<void(bool ok, const QString &error)> callback);
    void deleteRoom(const QString &token, QObject *context,
                    std::function<void(bool ok, const QString &error)> callback);
    void leaveRoom(const QString &token, QObject *context,
                   std::function<void(bool ok, const QString &error)> callback);
    // Clear the ENTIRE chat history (moderator-only; capability "clear-history").
    // Server-side, so it clears for everyone and every device; the server emits
    // a "history_cleared" system message that clients purge their cache on.
    void clearChatHistory(const QString &token, QObject *context,
                          std::function<void(bool ok, const QString &error)> callback);
    // Talk 25 (capability `preserve-conversation`): POST / DELETE
    // /room/{token}/preserve. OWNER only; anyone else is refused with
    // {"error":"permissions"}. While preserved the room cannot be deleted, its
    // history cannot be cleared, and its guest/listable settings cannot change.
    // On success `attributes` is the room's new bitmask (the reply is the whole
    // formatted room); on failure `errorCode` is Talk's machine word (never user
    // text: map it, fall back to a generic line). `context` guards the callback.
    void setRoomPreserved(const QString &token, bool preserved, QObject *context,
                          std::function<void(bool ok, int attributes, const QString &errorCode)> callback);
    // Talk 25 (capability `unbind-conversation`): DELETE /room/{token}/object,
    // moderator only. On a classified room this is "keep this conversation": it
    // turns the object type into "classified_persist", which the nightly sweep
    // never deletes and a later call never re-queues. Refused with
    // {"error":"object-type"} for a room that has nothing to unbind.
    void keepClassifiedRoom(const QString &token, QObject *context,
                            std::function<void(bool ok, const QString &errorCode)> callback);

    // Participants.
    void fetchRoomParticipants(const QString &token, QObject *context,
                               std::function<void(bool ok,
                                                  const QVector<RoomParticipant> &)> callback);
    void removeRoomParticipant(const QString &token, qint64 attendeeId,
                               QObject *context,
                               std::function<void(bool ok, const QString &error)> callback);

    // Promote a user-type participant to moderator (or demote back).
    void promoteModerator(const QString &token, qint64 attendeeId,
                          QObject *context,
                          std::function<void(bool ok, const QString &error)> callback);
    void demoteModerator(const QString &token, qint64 attendeeId,
                         QObject *context,
                         std::function<void(bool ok, const QString &error)> callback);

    // Send a chat message and get its new server-side id back — used to
    // seed a topic/thread root when the user hasn't typed anything yet.
    // When `threadTitle` is non-empty AND the server supports the `threads`
    // capability, Talk creates a new named topic rooted at this message in
    // the SAME call (no follow-up endpoint needed). The earlier two-step
    // approach — send plain message then PUT/POST a "/thread" endpoint —
    // matches no URL Talk actually exposes (v23.0.4 verified) and always
    // 998'd, so what looked like a created topic was just a chat line.
    void sendChatMessage(const QString &token, const QString &text,
                         QObject *context,
                         std::function<void(bool ok, int messageId,
                                            const QString &error)> callback,
                         const QString &threadTitle = QString(),
                         const QString &referenceId = QString());

    // Long-poll with a custom timeout.
    QNetworkReply *getLongPoll(const QString &path, const QUrlQuery &params, int timeoutSecs);

    // Drop any server-issued session (cookie jar + cached connections and
    // auth/credential cache). MUST be called when the authenticated user
    // changes: Nextcloud validates a live session cookie BEFORE the
    // Authorization: Basic header, so a cookie left over from the previous
    // account makes every request authenticate as that old user even after
    // credentials change. setCredentials() invokes this automatically on a
    // user change; exposed for callers that need an explicit reset.
    void resetSession();

    // Close the pooled connections so the next request opens a fresh one. For a
    // caller that is about to try again after a transport failure: the failure
    // usually means the pooled HTTP/2 connection died (field log 2026-10-03
    // 11:20:08, every in-flight stream reset at once), and the next request
    // would otherwise be queued onto the same corpse. Requests already in
    // flight are not affected (Qt docs: clearConnectionCache).
    void dropPooledConnections();

    // Cancel all pending requests
    void cancelAll();

    // Debug: number of pending network replies
    int pendingCount() const { return m_pendingReplies.size(); }

    // Expose the shared NAM so co-located components can reuse it
    QNetworkAccessManager *networkAccessManager() { return &m_nam; }

signals:
    void serverUrlChanged();
    void authenticatedChanged();
    // The way in changed (setActiveEntry). The account and serverUrl() did not.
    void activeEntryChanged();
    // Every finished reply the hook sent to an entry, only while doors exist, read as
    // spec 5.4: reading is a talq::entry::Reading; userCheck = it is a GET cloud/user
    // that carried the app password (fetchCurrentUser), the one request whose 2xx
    // proves the password gets through (spec 5.15 rule 9). Emitted before the
    // request's own handlers run.
    void entryReplyRead(int entry, int reading, int httpStatus, bool userCheck);
    // Emitted only on an actual online↔offline transition (debounced), never
    // per request. `online == false` means REST calls are not reaching the
    // server — the UI should surface an "offline / reconnecting" state.
    void serverReachabilityChanged(bool online);

private:
    QNetworkRequest makeRequest(const QString &path, const QUrlQuery &params = QUrlQuery()) const;
    void applyBasicAuth(QNetworkRequest &req) const;
    // True when the request demonstrably never reached the server (stale
    // pooled HTTP/2 connection → server GOAWAY after idle, etc.), so it is
    // safe to replay once without risking a double-submit.
    bool isRetryableTransportError(QNetworkReply *reply) const;
    // `resend` re-issues the identical request on a fresh connection; on a
    // retryable transport error the reply is replayed once before failure
    // is surfaced to `callback`.
    void handleReply(QNetworkReply *reply, Callback callback,
                     std::function<QNetworkReply*()> resend = {}, int attempt = 0);
    void handleArrayReply(QNetworkReply *reply, ArrayCallback callback,
                          std::function<QNetworkReply*()> resend = {}, int attempt = 0);
    void trackReply(QNetworkReply *reply);

    // Update reachability from a finished reply (called once per reply).
    // Ignores deliberately-cancelled requests so logout/teardown can't be
    // mistaken for an outage. `fromProbe` marks the /status.php probe, whose
    // transfer timeout is a real miss (an ordinary request's is only a reason
    // to probe -- core/RestReachabilityPolicy.h).
    void noteNetworkOutcome(QNetworkReply *reply, bool fromProbe = false);
    // The decision half of noteNetworkOutcome. sentTo: the entry the reply came
    // through (-1 = unknown).
    void noteReachability(talq::ReplyKind kind, int httpStatus, bool fromProbe, int sentTo);
    void setReachable(bool online);
    void onEntryReply(QNetworkReply *reply, int entry);
    // A GET sent to a door came back 3xx (spec 5.15 rule 23): the one hop to home or a
    // listed door, sent on through the active entry; nullptr when it is not followed.
    QNetworkReply *followDoorRedirect(QNetworkReply *reply);

    // Declared before m_nam, which (with its cookie jar) reads it: it outlives both.
    talq::entry::Route m_route;
    EntryHooks m_entryHooks;
    // Every Nextcloud request goes through this manager; its createRequest hook is
    // the one place a request is sent to the active entry (EntryTransport.h).
    talq::entry::NetworkAccessManager m_nam;
    QString m_serverUrl;
    QString m_user;
    QString m_davUserId;   // canonical uid from OCS cloud/user; see davUser()
    QString m_password;
    QList<QNetworkReply*> m_pendingReplies;

    // Reachability state. Misses are consecutive transport failures (no HTTP
    // status); kOfflineMisses of them flips us offline. While offline a slow
    // timer actively re-probes /status.php so recovery is noticed promptly
    // rather than only on the next 30 s conversation-list poll.
    bool   m_serverReachable = true;
    int    m_reachMisses = 0;
    bool   m_probeInFlight = false;
    QTimer m_reachProbeTimer;
    static constexpr int kOfflineMisses = 2;
    // Consecutive 5xx before we stop calling the server healthy. More than one
    // so a single unlucky request cannot mute the real fault reporting.
    int    m_serverErrorStreak = 0;
    static constexpr int kServerErrorStreak = 3;
};
