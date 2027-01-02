#pragma once

#include <QAbstractListModel>
#include <QVector>
#include <QHash>
#include <QSet>
#include <QList>
#include <QJsonArray>
#include <QTimer>
#include <QPointer>
#include <memory>
#include "models/Message.h"
#include "core/ApiClient.h"
#include "core/ChatSyncLogic.h"
#include "core/MessagePoller.h"
#include "core/ScheduleFailurePolicy.h"
#include "core/UpdateInstallGatePolicy.h"

class MessageCache;
class ConversationListModel;
class ThreadListModel;
struct ChunkUploadState;   // chunked large-file upload state (defined in the .cpp)

// What a file's share message carries besides the file (the share's talkMetaData), fixed when Send
// was pressed and carried with the upload: the user may be in another room or topic by the time the
// bytes are on the server. One struct, so the two ids cannot be swapped at a call site.
struct FileShareMeta {
    QString caption;      // capability media-caption; only the batch's first file carries it
    int threadId = 0;     // the topic open when Send was pressed (0 = none)
    int replyToId = 0;    // the message the share replies to (0 = none)
    bool silent = false;  // no chat notifications, not even for mentions (media-caption)
};

/**
 * QAbstractListModel for chat messages in a conversation.
 * Handles initial history load + live polling for new messages.
 */
class MessageListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(bool loading READ isLoading NOTIFY loadingChanged)
    Q_PROPERTY(QString conversationToken READ conversationToken WRITE setConversationToken NOTIFY conversationTokenChanged)
    Q_PROPERTY(bool connected READ isConnected NOTIFY connectedChanged)
    Q_PROPERTY(int threadId READ threadId WRITE setThreadId NOTIFY threadIdChanged)
    Q_PROPERTY(bool hideThreadMessages READ hideThreadMessages WRITE setHideThreadMessages NOTIFY hideThreadMessagesChanged)
    Q_PROPERTY(bool hasMoreHistory READ hasMoreHistory NOTIFY hasMoreHistoryChanged)

public:
    enum Roles {
        IdRole = Qt::UserRole + 1,
        ActorNameRole,
        ActorIdRole,
        MessageTextRole,
        TimestampRole,
        IsSystemRole,
        MessageTypeRole,
        IsGroupedRole,      // true if same author & close in time to previous
        ReplyToTextRole,
        ReplyToAuthorRole,
        ReactionsRole,
        ReactionsSelfRole,
        PollIdRole,
        PollQuestionRole,
        TimeStringRole,
        ShowDateSeparatorRole,  // true if this message starts a new day
        DateStringRole,         // "Today", "Yesterday", "18 Mar 2026"
        IsReadRole,             // true if all participants have read this message
        SendStatusRole,         // "sent", "sending", "failed"
        ThreadIdRole,
        FileNameRole,
        FilePathRole,
        FilePermissionsRole,
        FileMimeRole,
        FileSizeRole,
        FileLinkRole,
        FilePreviewRole,
        HasFileRole,
        FileIdRole,
        FileHideDownloadRole,   // sharer asked that this not be offered for download
        LastEditTimestampRole,
        SilentRole,             // sender suppressed notifications for this message
        ReferenceIdRole,        // #80 -- client referenceId (machine marker, e.g. "talq/busy")
        ReplyToIdRole,          // parent message id, so a click on the quote can jump to it
        LinkPreviewUrlsRole,    // QStringList: addresses that may get a preview card (<= 2)
        ActorTypeRole,          // "users", "guests", "bots"...: an album is one actor's (core/AlbumLogic.h)
        AlbumMediaRole,         // int talq::album::Media: a single picture/video, with or without a caption
        FileEtagRole,           // the attachment's etag ("" when the server sent none): a file's version
        ReplyToReferenceRole,   // the parent's referenceId: a quoted sticker shows its picture
    };

    explicit MessageListModel(ApiClient *api, MessageCache *cache, QObject *parent = nullptr);

    /// Public accessor so ChatPainter can make authenticated requests
    ApiClient *api() const { return m_api; }
    ~MessageListModel() override;

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    bool isLoading() const { return m_loading; }
    bool isConnected() const { return m_connected; }
    bool hasMoreHistory() const { return m_hasMoreHistory; }
    QString conversationToken() const { return m_token; }
    // The open room's newest message as the room list knows it; 0 when not known.
    int roomLastMessageId() const;
    void setConversationToken(const QString &token);

    // #26 - in a one_to_one room that has exactly one bot enabled, the
    // user's messages should reach the bot without requiring an
    // @-mention prefix (nobody else to confuse them with). The composer
    // / model sets this slug on entry to such a room; sendMessage
    // prepends "@<slug> " if the user's text doesn't already contain @.
    // Empty = no auto-prepend.
    void setAutoMentionBot(const QString &mentionSlug);
    QString autoMentionBot() const { return m_autoMentionBot; }
    // What sendMessage() and scheduleMessage() will really POST for `text` (bot @-mention in front
    // where it applies). Not applied to a file's caption or to an edit.
    QString outgoingText(const QString &text, int replyToId) const;

    int threadId() const { return m_threadId; }
    void setThreadId(int id);

    bool hideThreadMessages() const { return m_hideThreadMessages; }
    void setHideThreadMessages(bool hide);

    int unreadBoundary() const { return m_unreadBoundary; }
    // Also listens to the list's refreshes: a refresh can be the first news of a
    // reaction that a one-to-one room counts as unread (see markHiddenRowsRead).
    void setConversationListModel(ConversationListModel *c);
    // The topic list of the open room: it keeps, per topic and for General, the newest message
    // seen here, which caps the room's read marker in a topic or General view (syncReadMarker).
    // Without it those views keep the plain path.
    void setThreadListModel(ThreadListModel *t);

    Q_INVOKABLE void sendMessage(const QString &text, int replyToId = 0, bool silent = false);
    // Schedule a message for future delivery via POST /chat/{token}/schedule.
    // sendAt is the absolute unix timestamp (seconds) when the server should
    // deliver. silent==true suppresses notifications for the recipient.
    Q_INVOKABLE void scheduleMessage(const QString &text, qint64 sendAt,
                                      int replyToId = 0, bool silent = false);
    Q_INVOKABLE void markAsRead();
    // Mark this message and everything newer as unread. Implemented as a
    // POST /read with lastReadMessage = messageId - 1 (the docs accept any
    // integer; server clamps to existing IDs). The conversation's unread
    // count and the "New messages" divider both update on the next
    // conversation refresh.
    Q_INVOKABLE void markAsUnread(int messageId);
    Q_INVOKABLE void sendFile(const QString &filePath);
    // The user pressed Retry on a message that did not send. It does NOT blindly
    // re-POST: it asks the server whether the message is already there first
    // (see the send outbox below), because "failed" can mean "delivered".
    Q_INVOKABLE void retryMessage(int tempId);
    // The user gave up on an unsent message. Drops it from the room and from the
    // outbox. If its POST was somehow still live and lands, it simply arrives as
    // a normal message through the poller.
    Q_INVOKABLE void discardFailed(int tempId);
    // A hint that sending may work now: the server answered after an outage, the
    // window regained focus, a room was opened. Pulls the next retry forward;
    // it never bypasses the check-then-resend gate and never fires faster than
    // SendRetryPolicy::kMinSpacingMs after an entry's last activity.
    void kickOutbox();
    // Drop every unsent message and its row, and delete the outbox file on disk. For logout /
    // account change: unsent text belongs to the SESSION, exactly like the composer drafts (see
    // the loggedInChanged handler in MainWindow) -- it must not be re-sent as, or shown to, the
    // next account that signs in on this machine.
    void clearOutbox();
    // The account leaves the screen but stays signed in: its unsent messages are written down and dropped
    // from memory, and restoreOutbox() takes them up when it is back. False, with nothing dropped, when they
    // could not be written.
    bool parkOutbox();
    // Where the unsent messages of the account on screen are kept (core/Accounts.h).
    void setOutboxDir(const QString &dir);
    // Take up what an earlier run left unsent (core/OutboxStore.h): every kept message of the
    // account signed in now goes back into its room's outbox. Its first attempt is UNKNOWN (the
    // process may have ended with the POST on its way), so it is only ever sent again through the
    // check-then-resend path, never re-POSTed blind; a given-up one stays a failed bubble with
    // Retry / Discard. Once per account and session: the owner calls it when the conversation list
    // has loaded, and the first send of a session calls it too, so a write can never replace a
    // file that has not been read yet. Another account's file is deleted unread.
    void restoreOutbox();
    // Every message in the outbox, given-up ones included, for the automatic-update gate
    // (UpdateInstallGatePolicy.h outboxHoldsInstall). They are kept on disk, but a restart in the
    // middle of an attempt turns its outcome into "unknown". Never the text. roomListed is left
    // true: this model does not know the conversation list.
    QVector<talq::OutboxMessage> outboxForInstallGate() const;
    // False while the message's last attempt is still in flight (its answer is on
    // its way, Retry has nothing to do yet) or when it is no longer tracked.
    bool canRetry(int tempId) const;
    // The row of the message that newMessagesAtEnd() just announced. Row 0 is the
    // newest message only when no unsent message is pinned in front of it, so a
    // listener must not assume index(0).
    int latestArrivedRow() const;
    // The rows the LAST announced batch added, newest first (ascending row index).
    // A poll can bring several messages at once, and the popup gate must judge all
    // of them: a mention that is not the newest used to be lost. Empty when the
    // last announcement was not a received batch (our own send); a row is dropped
    // if the message has been trimmed away since.
    QVector<int> latestBatchRows() const;
    // What the popup gate (core/ToastGatePolicy.h) needs to know about the message
    // at `row`; all empty for a row that does not exist.
    struct ToastFacts {
        QJsonObject messageParameters;   // who it mentions
        QString replyToActorId;          // who wrote the message it replies to
        int replyToId = 0;               // ...and that message's id (0 = no reply)
    };
    ToastFacts toastFactsAt(int row) const;
    Q_INVOKABLE void addReaction(int messageId, const QString &emoji);
    Q_INVOKABLE void loadHistory();
    Q_INVOKABLE void loadHistoryUntil(int messageId);
    // 0.65.3 — licenses the single-request context fetch used by
    // loadHistoryUntil(). False keeps the historic backwards page walk.
    void setContextCapable(bool capable) { m_contextCapable = capable; }
    Q_INVOKABLE void deleteMessage(int messageId);
    Q_INVOKABLE void editMessage(int messageId, const QString &newText);
    Q_INVOKABLE void pinMessage(int messageId);
    Q_INVOKABLE QString messageLink(int messageId) const;
    // `deleteWhenShared`: the file is a temp file TalQ itself made (a pasted image, a recorded
    // voice note), so it is removed once its share to the conversation has succeeded. Never set
    // it for a file the user chose. On any failure it is left for the startup sweep
    // (TempFileLogic.h), which also covers a crash or a quit mid-upload.
    Q_INVOKABLE void sendFileWithCaption(const QString &filePath, const QString &caption,
                                         bool deleteWhenShared = false);
    // Several files in one go (the composer's paste, drop and file dialog). The caption goes with
    // the FIRST file; `firstDeleteWhenShared` is that file's flag (only a pasted image is a temp
    // file TalQ made, and that is always a batch of one). Files are uploaded ONE AFTER ANOTHER,
    // never together: the engine keeps a single progress state and per-upload bookkeeping, and a
    // queue is what keeps two uploads from clobbering each other (the upload bar showed whichever
    // finished first). The room and the topic are taken NOW, when the user pressed Send, so a long
    // batch lands where it was sent even if they move on meanwhile. Names that clash within the
    // batch are made distinct (MultiFileLogic.h) -- the same name would overwrite the earlier file.
    // `silent` and `replyToId` go on EVERY file of the batch, as the web client does: one silent
    // file among notifying ones is not a silent send, and each file is its own message.
    Q_INVOKABLE void sendFilesWithCaption(const QStringList &filePaths, const QString &caption,
                                          bool firstDeleteWhenShared = false,
                                          bool silent = false, int replyToId = 0);
    // A file the app sends by itself (the debug log, DebugLogSender): the same upload and share as
    // any attachment, into `token`, with no caption. Nothing on screen shows it (no upload bar, no
    // error box) and the room is not taken out of the archive (no userSentTo). Returns the send's
    // id; its outcome comes back once as quietFileSendFinished. The file is never removed here.
    QString sendFileQuietly(const QString &filePath, const QString &token, const QString &caption = QString());
    // The upload in flight is such a send: the upload bar stays hidden.
    bool uploadIsQuiet() const { return m_fileQueueRunning && m_uploadQuiet; }
    // Where the upload in flight stands within its batch (1-based; both 0 when nothing is queued).
    int uploadBatchIndex() const { return m_uploadBatchIndex; }
    int uploadBatchTotal() const { return m_uploadBatchTotal; }
    // Something is uploading OR waiting to. For the automatic-update gate: between two files of a
    // batch the progress is back at -1 for an instant, which must not read as "idle".
    //
    // One upload at a time, so the single m_uploadProgress / m_uploadFileName pair cannot read
    // "idle" while another upload is in flight: every file send (one file, a batch, a voice note)
    // starts only from pumpFileQueue, and the next one only after the previous one's end edge
    // (m_fileQueueRunning). startFileSend, uploadFileChunked and shareUploadedFile have no other
    // caller. The one overlap is a transfer the stall watchdog gave up on: its share POST cannot be
    // aborted and may still land while the next file uploads, but every callback of it is fenced by
    // m_uploadGen and never writes the progress, so it neither ends nor holds the next file's state.
    // (Such a late share is not counted by this gate: the file is on the server by then.)
    bool hasQueuedUploads() const { return m_fileQueueRunning || !m_fileQueue.isEmpty(); }
    // A file being saved from the server (download, Save as, the voice-note cache).
    // Like an upload, it holds a planned return to the server's own address (#185).
    bool hasDownloadsInFlight() const { return m_downloadsInFlight > 0; }
    // The room the file in flight goes to (for the update gate's log line); empty when none.
    QString uploadRoom() const { return m_uploadRoom; }
    // The file in flight's id for the update gate (its "upload:<id>" hold key); empty when none.
    QString uploadHoldId() const { return m_uploadHoldId; }
    // Every file send that holds the automatic install -- the one in flight and each queued one --
    // with its room and when it was queued (its two-hour ceiling counts from then,
    // UpdateInstallGatePolicy.h). Never a file name.
    struct UploadGateItem { QString id, room; qint64 sinceMs = 0; };
    QVector<UploadGateItem> uploadsForInstallGate() const;
    // Files waiting behind the one in flight (for the update gate's log line).
    int queuedUploadCount() const { return int(m_fileQueue.size()); }
    // Drop the files still waiting (the session ended); the one in flight finishes. A temp file
    // TalQ made for a dropped entry is removed.
    void clearFileQueue();
    // openWhenDone splits the two gestures that reach this. Clicking the file
    // bubble means "show me this", so it opens; the context-menu Download
    // means "put a copy on my disk", so it saves and says where. Same bytes,
    // different intent.
    Q_INVOKABLE void downloadFile(int fileId, const QString &fileName,
                                  bool openWhenDone = true);
    // Upload and share a recording as a VOICE MESSAGE rather than a plain
    // audio attachment. See shareUploadedFile for what the flag buys. `token` and
    // `threadId` are where the recording was STARTED (VoiceRoomPolicy.h), never
    // read from what is open now.
    Q_INVOKABLE void sendVoiceMessage(const QString &filePath, const QString &token, int threadId);
    // Write the ORIGINAL bytes of an attachment to a caller-chosen path. The
    // image viewer's "Save as..." used to re-encode its on-screen QImage --
    // which is a server-side preview render capped to the screen, so a 4000px
    // photo saved as a screen-sized JPEG and a .gif/.webp/.heic saved through
    // a png/jpg/bmp filter. Same fetch as downloadFile, different destination.
    Q_INVOKABLE void saveFileAs(int fileId, const QString &fileName,
                                const QString &destPath);
    // An attachment's ORIGINAL bytes, in memory -- for a caller that needs the
    // content rather than a file on disk (ImageClipboard). Same path lookup as
    // downloadFile. Failure is reported ONLY through `done`, never through
    // errorOccurred: that raises a modal box, and this caller has a fallback,
    // so the box would announce a failure the user never actually meets. More
    // than `maxBytes` aborts the transfer and fails, and so does a transfer
    // that stalls for 30 s. `done` is not called at all once `context` is
    // gone; deleting `context` also aborts the transfer.
    void fetchFileBytes(int fileId, qint64 maxBytes, QObject *context,
                        std::function<void(const QByteArray &bytes, const QString &error)> done);

    // Where an attachment's bytes are on the server (a path for ApiClient::getFilePart), empty
    // when it is not found there. Same lookup as downloadFile; `done` may be called at once.
    void findFile(int fileId, QObject *context, std::function<void(const QString &urlPath)> done);
    // An attachment's size as its message says it, 0 when not known.
    qint64 fileSizeOf(int fileId) const;

    // Upload progress (0.0 to 1.0, -1 = no upload)
    Q_PROPERTY(double uploadProgress READ uploadProgress NOTIFY uploadProgressChanged)
    Q_PROPERTY(QString uploadFileName READ uploadFileName NOTIFY uploadProgressChanged)
    double uploadProgress() const { return m_uploadProgress; }
    QString uploadFileName() const { return m_uploadFileName; }
    Q_INVOKABLE void refresh();  // trigger immediate poll for read status, new messages
    // Forward text to any room, through that room's send outbox (see sendMessage).
    Q_INVOKABLE void sendMessageToToken(const QString &targetToken, const QString &text);
    // A sticker (core/StickerStore.h) in the open room (and its open topic), or forwarded to another one.
    void sendSticker(const QString &key, int replyToId);
    void forwardSticker(const QString &targetToken, const QString &key);
    // 0.65.3 — forward an attachment by re-sharing its path into another
    // conversation. Talk 24 has no forward endpoint, so this is what
    // forwarding a file actually is; before this, a forwarded image arrived
    // as the literal text "[File: name]".
    Q_INVOKABLE void shareExistingFile(const QString &path, const QString &targetToken);
    // `ownCopy`: `path` is already the user's own copy (see forwardAttachment), so a
    // refused share is reported instead of making one.
    void forwardAttachment(int fileId, const QString &path, const QString &fileName,
                           const QString &caption, int permissions, const QString &targetToken,
                           bool ownCopy = false);
    QString fileCaptionFor(int messageId) const;
    // The server moved the read marker to a post we made in room `token`, in topic `bucket`
    // (0 = General); `before` is where it was when the post was sent, and `postId` the post's
    // id (0 when the answer does not give it). The room list's marker replaces `before` when it
    // cannot be the post's own move. Puts the marker back below anything unseen in another view
    // (core/ChatSyncLogic.h H10), in any room read per topic: the open one in a topic or General
    // view, and any other while the server has topics (a forward, an upload that finished after a
    // room switch, a message the outbox delivered later). The put-back stays pending for that
    // room until a run has carried it out: a failed one is tried again (a retry timer, the next
    // room list, opening the room). For the posts that do not go through the outbox (a new topic,
    // a poll) too.
    void holdBackAfterOwnPost(const QString &token, int bucket, int before, int postId = 0);
    // Where room `token`'s read marker is taken to stand for a post about to leave (the `before`
    // of holdBackAfterOwnPost), and for seeding and capping seen points (ThreadListModel): the
    // room list's marker, lowered to a put-back still due and to where the marker stood for any
    // own post still out. The list may already show the server's move to such a post, which is
    // about to be put back. 0 = not known.
    int readFloorFor(const QString &token) const;
    // An own post to room `token` that does not go through the outbox (a share, a forward, a
    // poll, a new topic, an automatic reply) is leaving. `*before` gets readFloorFor(token), for
    // holdBackAfterOwnPost. Until ownPostDone(token, ticket), whatever the post's outcome, it
    // counts as still out: readFloorFor stays at or below it, and a marker past an earlier post
    // is not taken for a read on another device (it may be this post's own move).
    quint64 beginOwnPost(const QString &token, int *before);
    void ownPostDone(const QString &token, quint64 ticket);
    // The Subscribed-topics dialog opens room `token` on its way to one of its topics: until
    // resumeReads(token) or a topic opens, its General view is on screen only for that moment and
    // reads nothing (no seen point, no read marker).
    void suspendReadsForTopicOpen(const QString &token);
    void resumeReads(const QString &token);
    // The exact body to POST when forwarding `messageId`, or empty when this
    // message is not forwardable as text (not in the model yet, or it carries a
    // rich object that must be re-shared rather than described). Reads the
    // server's own markup out of rawJson -- see ForwardLogic.h for why the
    // rendered text is not an acceptable source.
    // The message's ORIGINAL markup, with {mention-*} restored to the @"id"
    // syntax the server re-parses (which is also exactly what the composer
    // itself inserts). Empty when there is no server copy yet or the message
    // carries a rich object that is not prose. This is what anything needing
    // the source text must use -- forwarding, and editing.
    Q_INVOKABLE QString rawBodyFor(int messageId) const;
    // The body to send to tick or untick task box `box` (the renderer's
    // number, TaskListLogic.h) of `selfUserId`'s own markdown comment, mentions
    // as @"<mention-id>", or empty when that cannot be done exactly: not
    // theirs, not markdown, a rich object, no server copy, a mention that
    // cannot be restored, or the box is not where the click saw it.
    QString taskToggledBodyFor(int messageId, int box, bool wasChecked,
                               const QString &selfUserId) const;
    Q_INVOKABLE QString forwardBodyFor(int messageId) const;
    // The user's server-side attachment folder (config.attachments.folder).
    // Empty restores the historic "Talk".
    void setAttachmentFolder(const QString &folder) { m_attachmentFolder = folder; }
    QString attachmentFolder() const;

signals:
    void historyUntilSettled(int messageId, bool found);
    void loadingChanged();
    void conversationTokenChanged();
    // Somebody voted in a poll of this room, or it ended (the room's own notice says so).
    void pollTouched(const QString &token, int pollId);
    void messageSent();
    void errorOccurred(const QString &error);
    // An editMessage() call has ended, either way (after the row was updated on
    // success). Emitted on every path, a room switched meanwhile included.
    void editFinished(int messageId, bool ok);
    void newMessagesAtEnd();
    // A topic was made (its `thread_created` notice came in). The topic strip
    // asks the server again; a view that shows no notice would not trigger that.
    void topicsCreated();
    void connectedChanged();
    void threadIdChanged();
    void hideThreadMessagesChanged();
    void uploadProgressChanged();
    // A download started or ended (hasDownloadsInFlight). A switch back to the
    // server's own address waits for downloads too (#185).
    void downloadsInFlightChanged();
    void hasMoreHistoryChanged();
    // An attachment finished writing to disk. `opened` says whether the file
    // was also handed to the OS, so a listener can tell the user where it went
    // WITHOUT announcing a file that is already open in front of them.
    void fileDownloaded(const QString &savePath, bool opened);
    // A saveFileAs() destination finished writing. Distinct from
    // fileDownloaded so the "Saved to Downloads" toast never fires for a file
    // the user explicitly placed somewhere else.
    void fileSavedAs(const QString &savePath);
    // A saveFileAs() fetch for `destPath` ended WITHOUT the file: not found on the server, the
    // destination could not be opened, the transfer failed or was empty, or Windows blocked or
    // removed it. Sent once per such fetch, BEFORE the errorOccurred box (a modal one), so a
    // caller waiting for fileSavedAs on that path can stop waiting. Not sent for a Downloads
    // fetch (no destination), nor for a transfer that never ends (it has no timeout).
    void fileSaveFailed(const QString &destPath);
    void unreadBoundaryChanged();
    // Emitted after POST /chat/{token}/schedule succeeds — UI uses this to
    // confirm the schedule (toast / banner) without polling the queue.
    // The user is sending (or scheduling) something to this room: a text, a file or batch, a voice
    // note, a forward. The chat list takes an archived room back out of the archive when it hears
    // this (ConversationListModel::unarchiveIfArchived), so a chat the user is talking in is never
    // hidden from them.
    void userSentTo(const QString &token);
    // How a sendFileQuietly send ended; `reason` is the failure, translated; `noConnection` when
    // the engine found the server unreached (status 0).
    void quietFileSendFinished(const QString &id, bool ok, const QString &reason, bool noConnection);
    void messageScheduled(qint64 sendAt);
    // A scheduled message that did not go: the server refused it, or it never left because the
    // send time had already passed. The composer cleared its box the moment it asked, so `text`
    // is the only copy and the owner must put it back -- in the room it was written for (`token`),
    // not whichever room is open by now. `reason` is user-facing and already translated.
    // `replyToId` is the message it replied to (0 for none) and `why` the refusal, so the owner can
    // arm the reply again with the text (talq::rearmReplyAfterRefusal).
    void scheduleFailed(const QString &token, const QString &text, const QString &reason,
                        int replyToId, talq::ScheduleRefusal why);
    // A forward the outbox gave up on whose bubble is not on screen (another room, or the open
    // room while a topic is shown).
    // The owner says so quietly, naming the room.
    void forwardFailedInOtherRoom(const QString &token);
    // Something sent in the background failed and nothing on screen says so (a reaction). Quiet:
    // never a sound. `message` is user-facing and already translated.
    void quietFailure(const QString &message);

private slots:
    void onMessagesReceived(const QJsonArray &messages);
    void onLastCommonReadChanged(int messageId);

    void updateReactions(int messageId, const QJsonObject &data);
    // The reactions the CURRENT user has left on a loaded message (`reactionsSelf`), kept in step
    // with what we send so the next click knows whether it adds or retracts.
    QStringList selfReactionsOf(int messageId) const;
    // `repaint` also announces the change (the tint depends on it) and saves the row; the paths
    // that go on to call updateReactions() leave it false because that does both.
    void setSelfReactions(int messageId, const QStringList &emojis, bool repaint = false);
    // bug 8 — a reaction/reaction_revoked system message (from the long-poll or
    // a refresh) carries the target comment + its updated reactions map in
    // `parent`. Apply that delta to the target message instead of dropping the
    // event, so reactions added by OTHER clients appear (and survive cache
    // reload). Never shown as a visible message.
    void applyReactionSystemMessage(const QJsonObject &systemMessageJson);
    // A peer's edit arrives as a system message whose `parent` carries the new
    // body. Apply it in place and re-cache, the same shape as the reaction
    // path -- the long-poll only ever returns messages newer than the last
    // known id, so nothing else will ever correct a stale body.
    void applyEditSystemMessage(const QJsonObject &systemMessageJson);
    // One funnel for reaction / edit / delete / call-join rows, shared by every
    // path that ingests server data. Returns true when the row was an event
    // rather than content and must not be admitted to the list.
    bool absorbControlMessage(const QJsonObject &obj, const Message &m);
    // Remove a single message row by id (local only — no server call). Used to
    // hide deletion tombstones live when a "message_deleted" event arrives.
    void removeMessageById(int id);

    // Purge the whole conversation locally (model + cache). Driven by the
    // server's "history_cleared" system message (DELETE /chat/{token}), so it
    // fires on every device — the actor's and the peer's — not just the caller.
    void clearLocalHistory();

private:
    void startPoller();

    // A topic's first post can be read before the server has made the topic, so
    // it is stored as in no topic (isThread false) and nothing later replaced
    // that copy: it showed in General until the room was opened again. Two ways
    // to learn better, both ending in the same re-filing of the row held:
    //  - the topic's `thread_created` notice, which sits inside the topic and
    //    names the root by threadId (topicsCreatedIn reads them off a page; the
    //    notice's `parent` is the server's own copy of the root when it says so),
    //    and the topic list, rebuilt from the server (refileTopicRoots);
    //  - a page read from the server that carries the root already in its topic
    //    (adoptTopicRoot), which the thread filter used to drop unseen.
    // The row is replaced, or taken out of a view that no longer shows it, and the
    // new copy is cached over the old one.
    struct TopicMade {
        QString title;
        QJsonObject root;   // the server's copy of the root, when the notice carries it; else empty
    };
    static QHash<int, TopicMade> topicsCreatedIn(const QJsonArray &page);
    static void fileAsTopicRoot(Message &m, const TopicMade &made);
    int refileTopicRoots(const QHash<int, TopicMade> &topics);
    bool adoptTopicRoot(const Message &fresh);
    // Puts `now` (a topic's root) in place of the held row `row`, or takes the row out when the
    // view no longer shows it, and caches `now`. Returns true when the row was taken out.
    bool putTopicRoot(int row, const Message &now);
    // markAsRead() with `onlyHiddenRows`: the marker may then only cross rows the
    // view does not show, never a visible message still unread on the server
    // (core/ChatSyncLogic.h hiddenRowsReadAllowed), so a "Mark as unread" stands.
    // `keepDivider`: the "New messages" divider stays where it is (a view that has just
    // opened shows it above what it has not shown before).
    void markAsReadImpl(bool onlyHiddenRows, bool keepDivider = false);
    // For the triggers that bring nothing new to the screen: a poll batch of only
    // reactions/edits/system rows, and a refresh of the room list. Either can be
    // the moment a one-to-one room's reaction (counted as unread by the server)
    // becomes readable past.
    void markHiddenRowsRead() { markAsReadImpl(true); }
    // The read marker of room `token` (core/ChatSyncLogic.h H9/H10). Asks the server for the
    // messages after the marker and moves it only up to just below the oldest message not seen
    // in ANY view, or puts it back after our own post (holdBackAfterOwnPost). Only the open room
    // in a topic or General view reads forward; any room carries out a pending put-back. One run
    // per room at a time: the server stores whatever is posted, so two answers out of order
    // could move it back. A call while one runs is remembered and run after it.
    void syncReadMarker(const QString &token);
    // What one run of syncReadMarker was asked for.
    struct ReadRun {
        QString token;
        quint64 seq = 0;
        int floorId = 0;
        bool hold = false;
        quint64 holdSeq = 0;
        int viewBucket = -1;     // the open view's bucket (topic id, 0 General); -1 = not the open view
        int viewThreadId = 0;    // the open view when the run started (it must still be open)
        bool viewHide = false;
        int viewRows = 0;
        int viewNewest = 0;
        bool seenView = false;   // raise the view's seen point over what it has loaded
        bool moveDivider = false;
        // What its pages held so far (readNeedsNextPage), and the titles of the topics in them.
        std::vector<talq::ReadEntry> entries;
        QHash<int, QString> titles;
        int pages = 0;
    };
    void requestReadPage(const ReadRun &run, int from);
    void onReadWindow(QNetworkReply *reply, ReadRun run);
    // Before a POST: the server's marker now (the room list's can be 30 s old), then the POST.
    void confirmAndPostRead(const ReadRun &run, int target, bool more,
                            const std::vector<talq::ReadEntry> &after, int windowEnd);
    // A run of syncReadMarker for `token` ended; `more` = the window was full and was read to its end.
    void finishReadSync(const QString &token, bool more);
    // A run failed: a pending put-back is tried again later.
    void readRunFailed(const ReadRun &run);
    // The put-back of room `token` is done, unless another post was added to it since
    // (`holdSeq`): then it runs again. Returns whether it was cleared.
    bool clearReadHold(const QString &token, quint64 holdSeq);
    void scheduleHoldRetry(const QString &token);
    // Every room with a put-back still due (after a list refresh).
    void retryPendingReadHolds();
    // The room's own unread figures from a window (ConversationListModel::setLocalUnread).
    void noteUnreadHere(const QString &token, const std::vector<talq::ReadEntry> &after,
                        int floorId, int marker, int windowEnd);
    // The open view still is the one `run` was started for.
    bool runViewStillOpen(const ReadRun &run) const;
    // The notifications of the messages the open view shows go, on all of the user's devices;
    // those of the room's other topics stay. Never Talk's own way (markNotificationsAsRead=1), which
    // clears the whole room's. `readUpTo`: everything in the room up to this message is read too.
    void dismissSeenNotifications(const QString &token, int readUpTo = 0);
    bool isTopicView() const { return m_threadId > 0 || m_hideThreadMessages; }
    // A topic or General view is about to load: the divider goes above what that view has not
    // shown yet (the room marker, or the view's own seen point when it is newer).
    void placeDividerForView();
    void trimOldMessages();
    void refreshLatest();
    // Download helpers. resolveDavPathById recovers a live DAV path for a
    // fileId when the message's cached `path` is missing or degraded;
    // fetchDavFile streams the bytes to disk (to Downloads, never over an
    // existing file, when no destination is given: LocalFileName.h) and gives
    // the file its Mark-of-the-Web before announcing or opening it
    // (DownloadMark.h). Every received file TalQ writes to disk comes here.
    void resolveDavPathById(int fileId, std::function<void(const QString &)> done);
    void fetchDavFile(const QString &davPath, int fileId, const QString &fileName,
                      bool openWhenDone, const QString &destPath = QString());
    // Shared entry: resolve a path for `fileId` and hand it to fetchDavFile.
    void startFileFetch(int fileId, const QString &fileName, bool openWhenDone,
                        const QString &destPath);
    // fileSaveFailed(destPath) when the fetch had an explicit destination; nothing for Downloads.
    // Every branch that ends a fetch without fileSavedAs calls it, before any errorOccurred.
    void reportSaveFailed(const QString &destPath);
    // The DAV path for `fileId`: the loaded message's own, else recovered over
    // DAV SEARCH. `done` gets an empty string when neither finds it. The one
    // lookup behind both startFileFetch and fetchFileBytes.
    void withDavPath(int fileId, std::function<void(const QString &)> done);
    // The words for a refused /schedule (ScheduleFailurePolicy.h picks the reason).
    static QString scheduleRefusalText(talq::ScheduleRefusal why, int status);
    // File-upload helpers (used by sendFileWithCaption). shareUploadedFile posts
    // the Talk share once the bytes are on the server (shared by the single-PUT
    // and chunked paths); uploadFileChunked streams a large file via Nextcloud
    // chunked-upload v2 so we never readAll() the whole file into memory.
    // One file waiting to be uploaded, with everything that must not be read at upload time (the
    // user may have left the room or the topic by then).
    struct FileSend {
        QString path, name, token;            // name = the upload name; empty = derive from the path
        QString holdId;                       // this send, for the update gate (uploadsForInstallGate)
        qint64 holdSinceMs = 0;               // when it was queued: its hold ceiling counts from here
        bool owned = false;                   // a temp file TalQ made: removed after its share
        bool voice = false;                   // a voice message (sendVoiceMessage)
        bool quiet = false;                   // sendFileQuietly: no bar, no box, no userSentTo
        bool nameChecked = false;             // the server-side name is settled (startFileSend)
        int nameNumber = 1;                   // the "name (n).ext" being checked
        FileShareMeta share;                  // caption, topic, reply, silent
        int batchIndex = 1, batchTotal = 1;
    };
    QVector<FileSend> m_fileQueue;
    bool m_fileQueueRunning = false;
    int m_downloadsInFlight = 0;   // fetchDavFile replies not yet deleted (hasDownloadsInFlight)
    QString m_uploadRoom;          // the room of the file in flight (uploadRoom())
    QString m_uploadHoldId;        // the file in flight's holdId: stable across name checks and the share
    bool m_uploadQuiet = false;    // the file in flight is a sendFileQuietly send
    qint64 m_uploadHoldSinceMs = 0;
    int m_uploadBatchIndex = 0, m_uploadBatchTotal = 0;
    // An upload that makes no progress for this long is given up on, so one hung transfer cannot
    // hold the queue (and so every later file send) forever: the small-file PUT has no transfer
    // timeout of its own.
    QTimer m_fileQueueWatchdog;
    // Which upload is "the one in flight". Bumped when one starts and when the watchdog gives up on
    // one; every callback of an upload captures the number it started with and does NOTHING to the
    // shared progress state once it is stale -- a transfer that is given up on and finishes (or is
    // aborted) later must not be read as the end of the file that is uploading by then.
    quint64 m_uploadGen = 0;
    // The request that can hang (the small-file PUT, a chunk PUT, the MOVE): aborted on give-up.
    QPointer<QNetworkReply> m_currentUploadReply;
    // Failures of the files of a BATCH, said once when the batch is over (a single file says its own
    // at once). Without this a refusal that hits every file stacked one modal box per file.
    struct UploadFailure { QString name, reason; };
    QVector<UploadFailure> m_batchFailures;
    // noConnection: the step never reached the server (status 0); only a quiet send uses it.
    void reportUploadFailure(const QString &name, const QString &reason,
                             const QString &singleText = QString(), bool noConnection = false);
    void flushBatchFailures();
    void enqueueFileSends(const QVector<FileSend> &items);
    void pumpFileQueue();
    void startFileSend(const FileSend &fs);
    // Voice flags keyed by the upload id, consumed by shareUploadedFile.
    QSet<quint64> m_voiceMessageFiles;
    // Upload id -> the local temp file TalQ made for it, removed once the share succeeds.
    QHash<quint64, QString> m_tempUploadSources;
    // An upload that ended before its share step: forget the bookkeeping for it. The temp file,
    // if any, is deliberately left on disk for the startup sweep.
    void forgetPendingUpload(quint64 uploadId);
    // fileId: the uploaded file's id (OC-FileId of the PUT or the MOVE), 0 when not known.
    void shareUploadedFile(const QString &fileName, const QString &token,
                           const FileShareMeta &share, quint64 gen, qint64 fileId = 0);
    void postUploadShare(const QJsonObject &body, const QString &token, const QString &referenceId,
                         qint64 fileId, const QString &path, int knownNewestId, quint64 gen,
                         const std::function<void(bool ok, int status)> &finish);
    // After a failed share POST: the history check, and the one re-share it allows. Waits while a
    // door's 401 is being confirmed (#185, spec 5.15 rule 8). stopped: that check stopped the
    // failed POST, so it was no attempt.
    void checkUploadShare(const QJsonObject &body, const QString &token, const QString &referenceId,
                          qint64 fileId, const QString &path, int knownNewestId, quint64 gen,
                          const std::function<void(bool ok, int status)> &finish, int status,
                          bool slow, bool stopped, int waitMs);
    void uploadFileChunked(const QString &readPath, const QString &fileName,
                           const QString &token, const FileShareMeta &share,
                           const QString &tempCopy, quint64 gen);
    // Uploads the next chunk (or MOVE-assembles + shares when done). Re-invoked
    // from each chunk's finished() callback — no self-referential std::function,
    // so the state is released cleanly when the last reply completes.
    void uploadNextChunk(std::shared_ptr<ChunkUploadState> st);
    void failChunkedUpload(const std::shared_ptr<ChunkUploadState> &st, const QString &reason,
                           bool noConnection = false);
    // A chunked upload that was given up on (stale generation): release what it holds, touch nothing shared.
    void dropStaleChunkedUpload(const std::shared_ptr<ChunkUploadState> &st);
    // Lightweight pull just to refresh X-Chat-Last-Common-Read.
    // Used by m_readMarkerTimer because this server's HPB doesn't relay
    // read-marker events (only new-message events), so the long-poll never
    // breaks early on a pure-read advance.
    void refreshReadMarker();

    // ---- send outbox -------------------------------------------------------
    // Every composer message the server has not yet confirmed. It lives OUTSIDE
    // m_messages on purpose: m_messages is wiped by a room switch, a topic-tab
    // switch and a history clear, which used to take the user's unsent text with
    // it (field log 2026-10-03 11:19:58). The row in m_messages is only the
    // outbox entry's picture; setConversationToken() redraws it on return.
    //
    // The rules (all in core/SendRetryPolicy.h so they are unit-tested):
    //  * an attempt is in flight until its reply callback fires, however the row
    //    looks -- the 20 s "failed" flip is display only and cannot abort the POST;
    //  * never re-POST on a guess: probe the room's recent history for our
    //    referenceId first, because Talk 24 saves a comment BEFORE its HPB notify
    //    and does not deduplicate on referenceId;
    //  * strictly oldest-first per room, so a retry never overtakes an older
    //    message that is still waiting.
    struct OutboxEntry {
        QString     token;
        QString     owner;               // account (user + server) that wrote it
        int         tempId = 0;          // negative, unique for the session
        QString     text;                // exactly as POSTed (auto-@bot prefix included)
        QString     referenceId;
        int         replyToId = 0;       // goes in the body
        QJsonObject replyTo;             // the parent as drawn in the quote; empty if not loaded
        int         threadId = 0;
        bool        silent = false;
        bool        forward = false;    // a forward to another room gets a quiet failure notice
        qint64      sentAtSecs = 0;      // CLIENT clock; shown as the bubble's time only
        qint64      sentAtMs = 0;
        // The newest SERVER id this room had in the model when the message was
        // sent. A message the server saved afterwards has a larger id, which is
        // what lets a history window PROVE it covers the send (X-Chat-Last-Given).
        // 0 when the room had none loaded: coverage then cannot be proven.
        int         knownNewestId = 0;
        // The room's read marker as this device knew it when the FIRST attempt left
        // (holdBackAfterOwnPost). Not taken again on a retry: an earlier attempt may already
        // have moved it. At delivery the room list's marker is preferred while it is still
        // below the post: it is newer (another device read further, or a put-back from here
        // moved it).
        int         readMarkerAtSend = 0;

        int         postAttempts = 0;
        bool        everPosted = false;  // a POST has actually been started (not just queued)
        quint64     attemptSeq = 0;      // names the CURRENT attempt for its callback and timer
        bool        inFlight = false;
        qint64      inFlightSinceMs = 0;
        bool        slow = false;        // 20 s without an answer -- display only
        bool        permanent = false;   // given up; only a manual Retry continues
        bool        manual = false;      // the user pressed Retry on this message
        bool        needFreshConnection = false;   // last failure was a transport one
        qint64      nextTryMs = 0;
        qint64      lastActivityMs = 0;
        int         probeFailures = 0;
        int         lastStatus = 0;
        // Restored from disk (restoreOutbox): no check before this, whatever pulls it forward.
        qint64      settleUntilMs = 0;
    };

    OutboxEntry *findEntry(int tempId);
    QString statusFor(const OutboxEntry &e) const;
    Message tempMessageFor(const OutboxEntry &e) const;
    QJsonObject postBodyFor(const OutboxEntry &e) const;
    bool entryVisibleInView(const OutboxEntry &e) const;
    void refreshRowStatus(int tempId);
    void startAttempt(int tempId);
    // The outbox's way in, for a composer send (the open room) and a forward (any room).
    void queueTextForRoom(const QString &token, const QString &text, int replyToId,
                          bool silent, int threadId, bool forward, const QString &reference = QString());
    void noteForwardGivenUp(const OutboxEntry &e);
    void onAttemptSlow(int tempId, quint64 seq);
    void onAttemptFinished(int tempId, quint64 seq, const QString &token, bool ok,
                           const QJsonObject &data, int status);
    // Who is signed in right now: user + server. An entry is only ever probed,
    // sent or redrawn for the account that wrote it.
    QString outboxOwner() const;
    void deliverReal(const QString &token, int tempId, const Message &real);
    bool dropOutboxEntry(int tempId);
    void removeTempRow(int tempId);     // the row only; the outbox entry is the caller's business
    void outboxTick();
    void probeToken(const QString &token);
    void sendNextQueued(const QString &token);
    void syncOutboxTimer();
    void reinsertOutboxTemps();
    // Writes the outbox of the account signed in to disk (core/OutboxStore.h), or removes the file
    // when it is empty. Called after every change of an entry and before every POST. Does nothing
    // until restoreOutbox() has read that account's file.
    void persistOutbox();
    void dropOutboxFromMemory();
    // The newest / oldest SERVER id in the list, or 0 when only pending temps
    // (negative ids) are there. The poll cursor and the scroll-back cursor must
    // never be seeded from a temp.
    int  newestRealId() const;
    int  oldestRealId() const;
    bool hasRealMessages() const { return newestRealId() > 0; }

    QVector<OutboxEntry> m_outbox;            // send order, oldest first
    QHash<QString, QList<int>> m_sendQueue;   // per room: tempIds cleared to POST, in order
    QSet<QString> m_probing;                  // rooms with a history probe in flight
    QString m_outboxDir;                      // empty: TalQ's own data folder
    QString outboxPath() const;
    QTimer m_outboxTimer;                     // 2 s tick while any entry is still active
    quint64 m_attemptCounter = 0;
    QString m_outboxLoadedFor;                // the owner whose outbox file has been read (restoreOutbox)
    QByteArray m_outboxSavedBytes;            // what the last write put on disk: an equal one is skipped
    int m_latestArrivedRow = 0;               // see latestArrivedRow()
    QVector<int> m_latestBatchIds;            // see latestBatchRows()

    ApiClient *m_api;
    MessageCache *m_cache;
    MessagePoller *m_poller;
    QVector<Message> m_messages;
    QSet<int> m_messageIds;  // persistent set for O(1) dedup — updated incrementally
    QString m_token;
    // #26 — auto-mention slug for the current room (see header comment
    // above setAutoMentionBot). Lower-cased actorId without the "bots/"
    // prefix; rebuilt on every setConversationToken via the bot list.
    QString m_autoMentionBot;
    bool m_loading = false;
    bool m_hasMoreHistory = true;
    int m_oldestMessageId = 0;
    // 0.41.2-beta — gap-fill state. When refreshLatest or the poller
    // reveals new messages whose IDs are not contiguous with the
    // cached set (e.g. the user's other device sent 200 messages
    // since this client last polled, and refreshLatest only returns
    // the latest 50), m_gapFillCursor is set to the OLDEST of the
    // newly-fetched batch and m_gapFillTargetId to the cached
    // newest-pre-refresh. The fetcher pages older until the gap
    // closes or m_gapFillPagesRemaining is exhausted.
    int m_gapFillCursor          = 0;
    int m_gapFillTargetId        = 0;
    int m_gapFillPagesRemaining  = 0;
    class QNetworkReply *m_gapFillReply = nullptr;
    void runGapFillStep();
    // 0.41.3-beta — when a real message arrives whose referenceId
    // matches a still-pending optimistic temp, remove the temp from
    // the model. Returns true if a temp was removed (caller should
    // skip the temp's id from m_messageIds and add the real msg
    // fresh). Mirrors upstream `getTemporaryReferences` matching.
    bool replaceTempByReferenceId(const Message &real);
    // 0.41.3-beta — client-side thread filter. Replaces the previous
    // server-side `threadId=` query param which the upstream Talk web
    // client does NOT use on the long-poll (it pulls everything and
    // filters in the chat store). When m_threadId>0, only messages
    // where threadId==m_threadId OR id==m_threadId (the seed) pass.
    // When m_threadId==0 AND m_hideThreadMessages is true, only
    // non-thread messages pass.
    bool passesThreadFilter(const Message &m) const;

    // bug 1 — the SINGLE reconciliation authority for the model's core
    // invariant: m_messages strictly newest-first by id (index 0 = newest)
    // and m_messageIds an exact mirror. Every ingest path calls this so the
    // ordering guarantee can never drift between paths. Returns true if a
    // corrective re-sort was performed (cheap O(n) check when already ordered).
    bool enforceNewestFirstInvariant();
    // 0.65.3 - the pre-context page walk, kept as the fallback for servers
    // without `chat-get-context` and for a refused context request.
    void beginPagedHistoryUntil(int messageId);
    // Whether this server supports `chat-get-context`. Set by the owner;
    // false means page-walk only, i.e. exactly the 0.65.2 behaviour.
    bool m_contextCapable = false;
    // Server-side attachment folder; empty = the historic "Talk".
    QString m_attachmentFolder;

    int m_lastCommonRead = 0;
    int m_unreadBoundary = 0;
    ConversationListModel *m_conversations = nullptr;
    QPointer<ThreadListModel> m_threadsModel;   // see setThreadListModel()
    // syncReadMarker state, per room. A room switch keeps it: a run still out, and a put-back
    // still due, belong to their own room.
    struct ReadSync {
        bool busy = false;
        bool again = false;
        quint64 seq = 0;          // names the current run; a stale answer does nothing
        int holdFloor = 0;        // > 0: a put-back after our own post is due, from here
        int holdBucket = -1;      // the post's topic to leave out of the check; -1 = none (see holdBackAfterOwnPost)
        int holdPostId = 0;       // the newest of those posts whose id is known (0 = none)
        quint64 holdSeq = 0;      // bumped by every holdBackAfterOwnPost
        int failures = 0;         // failed put-back runs in a row (retry back-off)
        bool retryQueued = false;
        qint64 lastAttemptMs = 0; // when the last put-back run started
        // Own posts to the room that do not go through the outbox and are still waiting for their
        // answer (beginOwnPost): ticket -> where the marker stood for the post, and when it left.
        struct PostOut {
            int before = 0;
            qint64 sinceMs = 0;
        };
        QHash<quint64, PostOut> postsOut;
        // The last forward window that posted nothing: a run that could only find the same
        // is not sent again (syncReadMarker).
        bool lastValid = false;
        int lastFloor = 0;
        int lastCap = 0;
        int lastEnd = 0;          // the newest id it covered
        bool lastFull = false;
        int lastBlockedBucket = -1;   // where the cap stopped; -1 = it did not stop
        int lastViewBucket = -1;
        int lastViewRows = 0;
        int lastViewNewest = 0;
        talq::SeenFloors lastSeen;
    };
    QHash<QString, ReadSync> m_readSyncs;
    quint64 m_ownPostTickets = 0;   // see beginOwnPost()
    // An own post to room `token` may still move its read marker: an outbox message that has been
    // POSTed and is neither delivered nor given up, or a post of beginOwnPost not yet done.
    bool ownPostOut(const QString &token) const;
    // The open room only. A visible read happened since the last run: the next run raises the
    // view's seen point over what the view has loaded (m_readSyncSeenView), moves the divider
    // below it (m_readSyncMoveDivider), and its request also dismisses the room's chat
    // notifications (m_readSyncDismiss).
    bool m_readSyncSeenView = false;
    bool m_readSyncMoveDivider = false;
    bool m_readSyncDismiss = false;
    QSet<QString> m_dismissInFlight;
    QString m_readsSuspendedFor;   // see suspendReadsForTopicOpen()
    int m_threadId = 0;
    bool m_hideThreadMessages = false;
    bool m_connected = true;  // assume connected until proven otherwise
    double m_uploadProgress = -1;
    QString m_uploadFileName;
    QNetworkReply *m_historyReply = nullptr;   // cancel on chat switch
    QNetworkReply *m_refreshReply = nullptr;   // cancel on chat switch
    QNetworkReply *m_readMarkerReply = nullptr;   // light read-marker probe
    QTimer m_readMarkerTimer;  // 5s tick while a chat is open
    int m_generation = 0;  // incremented on conversation switch; stale callbacks bail out
    int m_historyUntilTargetId = 0;
    int m_historyUntilRemainingPages = 0;
};
