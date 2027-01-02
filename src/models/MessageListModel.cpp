#include "core/AlbumLogic.h"
#include "core/ClientRef.h"
#include "core/StickerStore.h"
#include "core/DownloadMark.h"
#include "core/ForwardLogic.h"
#include "core/LocalFileName.h"
#include "core/MultiFileLogic.h"
#include "core/OutboxStore.h"
#include "models/MessageListModel.h"
#include <QPointer>
#include "core/MessageCache.h"
#include "core/ChatSyncLogic.h"
#include "core/ScheduleFailurePolicy.h"
#include "core/SendRetryPolicy.h"
#include "core/TalkRefusalPolicy.h"
#include "core/TaskListLogic.h"
#include "core/TalqLog.h"
#include "core/TempFileLogic.h"
#include "core/ToastGatePolicy.h"
#include "core/UploadPathLogic.h"
#include "painter/BodyHtml.h"
#include "models/ConversationListModel.h"
#include "models/ThreadListModel.h"
#include <QCryptographicHash>
#include <QSet>
#include <climits>
#include <QUrlQuery>
#include <QJsonObject>
#include <QJsonDocument>
#include <QJsonArray>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryFile>
#include <QFileInfo>
#include <QUrl>
#include <QTimer>
#include <QNetworkReply>
#include <QUuid>
#include <functional>
#include <memory>
#include <QGuiApplication>
#include <QClipboard>
#include <QMimeData>
#include <QImage>
#include <QDir>
#include <QStandardPaths>
#include <QDesktopServices>
#include <QMimeDatabase>

namespace {
// No progress for this long and the upload queue gives up on the file in flight (see the
// constructor). The server-side assembly of a chunked upload (the MOVE) reports no progress at
// all and can take much longer on a large file, so it gets its own, longer allowance.
constexpr int kUploadStallMs = 120 * 1000;
constexpr int kUploadAssembleMs = 20 * 60 * 1000;
// An own post outside the outbox whose answer never came stops counting as still out after this
// long (beginOwnPost). Its answer comes well within it: a 30 s transfer timeout, one retry.
constexpr qint64 kOwnPostOutMaxMs = 120 * 1000;
// How often an upload's share step looks whether a door's 401 check has ended (#185, spec 5.15
// rule 8; checkUploadShare). Only a flag is read, no request: often enough that the upload goes
// on at once when the server answers again.
constexpr int kShareHoldPollMs = 1000;
} // namespace

// ============================================================================
// STORAGE: m_messages is stored NEWEST-FIRST (reverse chronological order).
//   m_messages[0] = newest message
//   m_messages[last] = oldest message
//
// ListView uses BottomToTop — index 0 at the bottom (newest visible first).
// No positionViewAtEnd needed — the view naturally starts at the bottom.
// New messages from poller are prepended at index 0 (appear at bottom).
// History loads append at the end (appear at top on scroll-up).
// ============================================================================

// Chat history page size. NC Talk's /chat endpoint caps `limit` at 200
// (default 100); requesting the max means the initial open and scroll-back
// need ~4x fewer round-trips than the old 50. The server cost is negligible
// (the chat table is tiny and fully cached); the win is one fat request over
// a warm HTTP/2 connection instead of many serial ones over WAN latency.
static constexpr int kChatPageLimit = 200;

MessageListModel::MessageListModel(ApiClient *api, MessageCache *cache, QObject *parent)
    : QAbstractListModel(parent)
    , m_api(api)
    , m_cache(cache)
    , m_poller(new MessagePoller(api, this))
{
    // 5s pull while a chat is open. This is the only way to learn that the
    // other party read our messages on servers whose HPB doesn't broadcast
    // read-marker events (only new-message events). The cost is one tiny
    // HTTP call every 5s carrying just the latest message + headers.
    m_readMarkerTimer.setInterval(5000);
    connect(&m_readMarkerTimer, &QTimer::timeout, this, &MessageListModel::refreshReadMarker);

    // The upload queue (sendFilesWithCaption). EVERY way an upload ends -- the share done or
    // refused, the upload failed, a chunk failed -- sets the progress to -1 and clears the name
    // before emitting uploadProgressChanged, so that edge is "the file in flight is over, start
    // the next". Any other emission is progress: it proves the transfer is alive.
    m_fileQueueWatchdog.setSingleShot(true);
    m_fileQueueWatchdog.setInterval(kUploadStallMs);
    connect(this, &MessageListModel::uploadProgressChanged, this, [this]() {
        if (!m_fileQueueRunning) return;
        if (m_uploadProgress < 0 && m_uploadFileName.isEmpty()) {
            m_fileQueueRunning = false;
            m_fileQueueWatchdog.stop();
            // Not from inside the emission: the engine is still unwinding its callback.
            QTimer::singleShot(0, this, &MessageListModel::pumpFileQueue);
        } else {
            m_fileQueueWatchdog.start(kUploadStallMs);   // still moving
        }
    });
    connect(&m_fileQueueWatchdog, &QTimer::timeout, this, [this]() {
        if (!m_fileQueueRunning) return;
        const QString stuck = m_uploadFileName;
        qWarning() << "Upload queue: no progress for"
                   << m_fileQueueWatchdog.interval() / 1000 << "s -- giving up on" << stuck;
        // Give up on it FOR REAL: a new generation makes everything the old transfer still does
        // ignored (its late end must not be read as the end of the next file), and its request is
        // aborted -- the small-file PUT and the chunked PUT/MOVE have no transfer timeout of their own.
        ++m_uploadGen;
        if (m_currentUploadReply)
            m_currentUploadReply->abort();
        m_fileQueueRunning = false;
        m_uploadProgress = -1;
        m_uploadFileName.clear();
        emit uploadProgressChanged();
        // Move on BEFORE saying so: reporting can open a modal box, and the queue must not wait for
        // someone to click it (the next file then starts inside the box's event loop, as it does
        // after any failure).
        QTimer::singleShot(0, this, &MessageListModel::pumpFileQueue);
        reportUploadFailure(stuck, tr("the upload stopped responding"));
    });

    connect(m_poller, &MessagePoller::messagesReceived,
            this, &MessageListModel::onMessagesReceived);
    connect(m_poller, &MessagePoller::lastCommonReadChanged,
            this, &MessageListModel::onLastCommonReadChanged);

    connect(m_poller, &MessagePoller::pollSuccess, this, [this]() {
        if (!m_connected) { m_connected = true; emit connectedChanged(); }
    });
    connect(m_poller, &MessagePoller::pollError, this, [this](const QString &) {
        if (m_connected) { m_connected = false; emit connectedChanged(); }
    });

    // Async cache results
    connect(m_cache, &MessageCache::lastCommonReadLoaded, this, [this](const QString &token, int messageId) {
        if (m_token != token) return;  // stale result
        if (messageId > m_lastCommonRead) {
            m_lastCommonRead = messageId;
            // Keep poller's request-side hint in sync — important if cache
            // load races behind startPoller(), so the very next request
            // already carries the right header.
            m_poller->setLastKnownCommonRead(messageId);
            // Refresh read indicators for all messages
            if (!m_messages.isEmpty())
                emit dataChanged(index(0), index(m_messages.size() - 1), {IsReadRole});
        }
    });

    connect(m_cache, &MessageCache::messagesLoaded, this, [this](const QString &token, const QVector<Message> &messages) {
        if (m_token != token) return;  // stale result (different conversation)

        // Display cached messages instantly (even if empty — still trigger API fetch)
        // Cache returns oldest-first; reverse to newest-first for BottomToTop display.
        // "Nothing loaded yet" means no SERVER message: a pending send redrawn by
        // reinsertOutboxTemps() sits in front and must not keep the cached
        // history from showing.
        if (!messages.isEmpty() && !hasRealMessages()) {
            QVector<Message> filtered;
            for (const auto &m : messages) {
                if (m.isReactionMessage() || m.isCallJoinLeave()
                    || m.isEditMessage() || m.isDeletedMessage())
                    continue;
                if (!passesThreadFilter(m))
                    continue;
                filtered.append(m);
            }
            if (!filtered.isEmpty()) {
                // bug 12 — enforce the model invariant explicitly: newest-first
                // by id (index 0 = newest), matching every live path
                // (onMessagesReceived prepend, refreshLatest a.id>b.id). Don't
                // merely reverse the cache's row order: if the cache ever orders
                // by anything but id, a reply (newest id, lower/tied timestamp)
                // would land back near its parent on reopen. Sorting by id here
                // makes the reload order identical to the live order.
                std::sort(filtered.begin(), filtered.end(),
                          [](const Message &a, const Message &b) { return talq::messageSortsBefore(a.id, b.id); });
                // Behind any pending temps already at the front (usually none).
                const int firstNew = m_messages.size();
                beginInsertRows({}, firstNew, firstNew + filtered.size() - 1);
                m_messages.append(filtered);
                for (const auto &m : filtered)
                    m_messageIds.insert(m.id);
                endInsertRows();
                m_oldestMessageId = oldestRealId();  // oldest is now at the end
                // Don't emit newMessagesAtEnd — BottomToTop naturally positions at bottom
            }
        }

        qDebug() << "Cache loaded" << m_messages.size() << "messages for" << m_token;
        refreshLatest();
    });

    // Read-on-focus catch-up: when TalQ becomes the FOREGROUND/active app, mark
    // the open room read (messages received while unfocused were deliberately
    // left unread). Driven by the app foreground state (robust) rather than a
    // cached per-window flag, which on Windows could stick "inactive" after a
    // tray-restore / notification focus-steal / restart and stop marking read.
    // markAsRead live-checks the state and self-dedupes, so it is a no-op if no
    // room is open or the marker is already current.
    connect(qGuiApp, &QGuiApplication::applicationStateChanged, this,
            [this](Qt::ApplicationState s) {
        if (s == Qt::ApplicationActive) {
            markAsRead();
            // Coming back to the window (or waking the laptop) is the commonest
            // moment the link has just been fixed: let an unsent message try soon.
            kickOutbox();
        }
    });

    // Send outbox: one cheap pass every 2 s while any unsent message is still
    // active; stopped when there is none (syncOutboxTimer).
    m_outboxTimer.setInterval(2000);
    connect(&m_outboxTimer, &QTimer::timeout, this, &MessageListModel::outboxTick);
}

MessageListModel::~MessageListModel()
{
    m_poller->stop();
}

int MessageListModel::rowCount(const QModelIndex &) const
{
    return m_messages.size();
}

QVariant MessageListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_messages.size())
        return {};

    const auto &m = m_messages[index.row()];

    switch (role) {
        case IdRole:            return m.id;
        case ActorNameRole:     return m.actorDisplayName;
        case ActorIdRole:       return m.actorId;
        case MessageTextRole:   return m.message;
        case TimestampRole:     return m.timestamp;
        case IsSystemRole:      return m.isSystem;
        case MessageTypeRole:   return m.messageType;
        case IsGroupedRole: {
            // Newest-first: chronologically previous message is at index+1
            int next = index.row() + 1;
            if (next >= m_messages.size()) return false;
            return m.isGroupedWith(m_messages[next]);
        }
        case ReplyToTextRole:
            // In a thread view, Talk sets every in-thread message's replyTo to
            // the thread ROOT — so the painter would prefix EVERY message with a
            // quote of the topic. Suppress the quote for messages replying
            // DIRECTLY to the root; genuine replies to OTHER in-thread messages
            // (parent != root) still show their quote.
            if (m_threadId > 0 && !m.replyTo.isEmpty()
                && m.replyTo.value("id").toInt() == m_threadId)
                return QString();
            // The parent's RAW text with its placeholders and fences resolved
            // for a one-line quote (Message::quoteText). Plain text, not HTML.
            return m.replyTo.isEmpty() ? QString() : Message::quoteText(m.replyTo);
        case ReplyToAuthorRole:
            return m.replyTo.isEmpty() ? QString() : m.replyTo["actorDisplayName"].toString();
        case ReplyToIdRole:
            // Mirrors ReplyToTextRole's suppression exactly: inside a thread the
            // root is not quoted on every reply, so it must not be a jump target
            // either -- the id and the quote the user can actually see have to
            // agree, or the clickable region says one thing and the pixels say
            // another.
            if (m.replyTo.isEmpty()) return 0;
            if (m_threadId > 0 && m.replyTo.value("id").toInt() == m_threadId)
                return 0;
            return m.replyTo.value("id").toInt();
        case ReplyToReferenceRole: return m.replyTo.value(QStringLiteral("referenceId")).toString();
        case ReactionsSelfRole: return m.reactionsSelf;
        case PollIdRole:        return m.pollId;
        case PollQuestionRole:  return m.pollQuestion;
        case ReactionsRole: {
            QStringList parts;
            for (auto it = m.reactions.begin(); it != m.reactions.end(); ++it) {
                int count = it.value().isArray() ? it.value().toArray().size() : it.value().toInt();
                parts << QString("%1 %2").arg(it.key()).arg(count);
            }
            return parts.join("  ");
        }
        case TimeStringRole:
            return m.dateTime().toString("HH:mm");
        case ShowDateSeparatorRole: {
            // Newest-first: show separator when date differs from the next (older) message
            int next = index.row() + 1;
            if (next >= m_messages.size()) return true;  // oldest message always shows date
            auto nextDate = m_messages[next].dateTime().date();
            return m.dateTime().date() != nextDate;
        }
        case DateStringRole: {
            auto date = m.dateTime().date();
            auto today = QDate::currentDate();
            if (date == today)
                return QString("Today");
            if (date == today.addDays(-1))
                return QString("Yesterday");
            if (date.year() == today.year())
                return date.toString("dd MMM");
            return date.toString("dd MMM yyyy");
        }
        case IsReadRole:
            return m.id > 0 && m.id <= m_lastCommonRead;
        case SendStatusRole:
            return m.sendStatus;
        case ThreadIdRole:
            return m.threadId;
        case FileNameRole:
            return m.fileName;
        case FilePathRole:
            return m.filePath;
        case FilePermissionsRole:
            return m.filePermissions;
        case FileMimeRole:
            return m.fileMimetype;
        case FileSizeRole:
            return m.fileSize;
        case FileLinkRole:
            return m.fileLink;
        case FilePreviewRole:
            return m.filePreviewUrl;
        case HasFileRole:
            return m.hasFile();
        case FileIdRole:
            return m.fileId;
        case FileHideDownloadRole:
            return m.fileHideDownload;
        case LastEditTimestampRole:
            return m.lastEditTimestamp;
        case SilentRole:
            return m.silent;
        case ReferenceIdRole:
            return m.referenceId;
        case LinkPreviewUrlsRole:
            return m.previewUrls;
        case ActorTypeRole:
            return m.actorType;
        case AlbumMediaRole:
            // From the RAW text: Message::message is rendered, and a video's {file} is its name there.
            return int(talq::album::mediaOf(m.rawJson.value(QStringLiteral("message")).toString(),
                                            m.messageParameters));
        case FileEtagRole:
            // From the file rich object as sent; only the voice card's waveform
            // cache reads it (a file edited in place keeps its id, not its etag).
            for (auto it = m.messageParameters.constBegin(); it != m.messageParameters.constEnd(); ++it) {
                const QJsonObject param = it.value().toObject();
                if (param.value(QStringLiteral("type")).toString() == QLatin1String("file"))
                    return param.value(QStringLiteral("etag")).toString();
            }
            return QString();
        default:
            return {};
    }
}

QHash<int, QByteArray> MessageListModel::roleNames() const
{
    return {
        {IdRole,            "messageId"},
        {ActorNameRole,     "actorName"},
        {ActorIdRole,       "actorId"},
        {MessageTextRole,   "messageText"},
        {TimestampRole,     "timestamp"},
        {IsSystemRole,      "isSystem"},
        {MessageTypeRole,   "messageType"},
        {IsGroupedRole,     "isGrouped"},
        {ReplyToTextRole,   "replyToText"},
        {ReplyToAuthorRole, "replyToAuthor"},
        {ReplyToIdRole,     "replyToId"},
        {ReactionsRole,     "reactions"},
        {ReactionsSelfRole, "reactionsSelf"},
        {PollIdRole,        "pollId"},
        {PollQuestionRole,  "pollQuestion"},
        {TimeStringRole,    "timeString"},
        {ShowDateSeparatorRole, "showDateSeparator"},
        {DateStringRole,    "dateString"},
        {IsReadRole,        "isRead"},
        {SendStatusRole,    "sendStatus"},
        {ThreadIdRole,      "msgThreadId"},
        {FileNameRole,      "fileName"},
        {FilePathRole,      "filePath"},
        {FilePermissionsRole, "filePermissions"},
        {FileMimeRole,      "fileMime"},
        {FileSizeRole,      "fileSize"},
        {FileLinkRole,      "fileLink"},
        {FilePreviewRole,   "filePreview"},
        {HasFileRole,       "hasFile"},
        {FileIdRole,            "fileId"},
        {FileHideDownloadRole,  "fileHideDownload"},
        {LastEditTimestampRole, "lastEditTimestamp"},
        {SilentRole,            "silent"},
        {LinkPreviewUrlsRole,   "linkPreviewUrls"},
        {ActorTypeRole,         "actorType"},
        {AlbumMediaRole,        "albumMedia"},
        {FileEtagRole,          "fileEtag"},
    };
}

void MessageListModel::setConversationToken(const QString &token)
{
    if (m_token == token) {
        // bug 1 — re-selecting the already-open conversation must not be a
        // dead no-op. If the live poll loop died (an unexpected socket abort,
        // or a room the server isn't pushing chat-refresh events for) this is
        // the user's instinctive recovery action. Re-sync against the server
        // and restart the poller (refreshLatest ends in startPoller), WITHOUT
        // a full model reset that would wipe scroll position.
        if (!token.isEmpty())
            refreshLatest();
        return;
    }

    int newBoundary = (m_conversations && !token.isEmpty())
        ? m_conversations->lastReadMessageForToken(token)
        : 0;
    // The room opens in General. Its marker can stop below General messages already seen here
    // (an unseen message in a topic holds it, core/ChatSyncLogic.h H9), so the divider starts
    // after what General has shown.
    if (m_threadsModel && !token.isEmpty())
        newBoundary = qMax(newBoundary, talq::seenIn(m_threadsModel->seenFloors(token), 0));
    if (newBoundary != m_unreadBoundary) {
        m_unreadBoundary = newBoundary;
        emit unreadBoundaryChanged();
    }

    m_poller->stop();
    m_readMarkerTimer.stop();

    // Cancel any in-flight requests (disconnect first to prevent re-entry)
    if (m_historyReply) {
        auto *oldReply = m_historyReply;
        m_historyReply = nullptr;
        oldReply->disconnect(this);
        oldReply->abort();
        oldReply->deleteLater();
    }

    // A search jump that is still paging when the user switches rooms must
    // not follow them. Aborting m_historyReply means the settle never fires,
    // which (a) stranded the heap QMetaObject::Connection MainWindow created
    // for it and (b) left these two members set, so the NEXT room's first
    // loadHistory chased the OLD room's message id for up to five more pages
    // and then showed a spurious "Message not found in recent history".
    if (m_historyUntilTargetId > 0) {
        const auto abandoned = m_historyUntilTargetId;
        m_historyUntilTargetId = 0;
        m_historyUntilRemainingPages = 0;
        emit historyUntilSettled(abandoned, false);   // lets MainWindow clean up
    }

    if (m_refreshReply) {
        auto *oldReply = m_refreshReply;
        m_refreshReply = nullptr;
        oldReply->disconnect(this);
        oldReply->abort();
        oldReply->deleteLater();
    }
    if (m_readMarkerReply) {
        auto *oldReply = m_readMarkerReply;
        m_readMarkerReply = nullptr;
        oldReply->disconnect(this);
        oldReply->abort();
        oldReply->deleteLater();
    }

    m_token = token;
    m_generation++;  // invalidate all in-flight async callbacks
    m_oldestMessageId = 0;
    m_threadId = 0;
    // What was read in the previous room's view is done with. A read-marker run still out for
    // that room goes on (it works on that room's own marker and seen points), and so does a
    // put-back still due there (holdBackAfterOwnPost).
    m_readSyncSeenView = false;
    m_readSyncMoveDivider = false;
    m_readSyncDismiss = false;

    // #26 — figure out whether to enable bot auto-mention for this
    // room. Conditions: room type == 1 (one_to_one), AND exactly one
    // bot enabled (a state=1 entry in /apps/spreed/api/v1/bot/<token>).
    // Default empty (no auto-prepend) until the API answers.
    m_autoMentionBot.clear();
    if (m_conversations && !token.isEmpty()
        && m_conversations->conversationTypeForToken(token) == 1) {
        const int gen = m_generation;
        m_api->getArray("apps/spreed/api/v1/bot/" + token,
            [this, token, gen](bool ok, const QJsonArray &data, int) {
            // Generation guard so a stale reply for a previous token
            // doesn't pollute the current m_autoMentionBot.
            if (!ok || gen != m_generation || token != m_token) return;
            QString chosen;
            int enabledCount = 0;
            for (const QJsonValue &v : data) {
                const QJsonObject b = v.toObject();
                // The bot list response shape (NC Talk Bot API v1):
                // { "id": <int>, "state": 0|1|2, "name": "Aelita",
                //   "description": "...", "features": ["webhook",...] }
                // state == 1 means enabled in this conversation.
                if (b.value(QStringLiteral("state")).toInt() != 1) continue;
                ++enabledCount;
                // Slug: prefer the lowercased display name; fall back
                // to the numeric id ("@bot-7") if name is empty.
                const QString name = b.value(QStringLiteral("name"))
                                          .toString().trimmed().toLower();
                chosen = !name.isEmpty() ? name
                       : QStringLiteral("bot-%1").arg(
                             b.value(QStringLiteral("id")).toInt());
            }
            if (enabledCount == 1) {
                m_autoMentionBot = chosen;
                qDebug() << "MessageListModel: auto-mention bot set to @"
                         << m_autoMentionBot << "for 1:1 room";
            }
        });
    }

    m_lastCommonRead = 0;  // async load below; will update via lastCommonReadLoaded signal
    if (m_cache) m_cache->loadLastCommonRead(token);
    m_loading = false;
    m_hasMoreHistory = true;
    emit hasMoreHistoryChanged();

    // Clear messages
    if (!m_messages.isEmpty()) {
        beginRemoveRows({}, 0, m_messages.size() - 1);
        m_messages.clear();
        m_messageIds.clear();
        endRemoveRows();
    }

    // Anything this room still owes the server comes back on screen. Without it
    // a message that failed while the user was elsewhere simply vanished.
    reinsertOutboxTemps();

    emit conversationTokenChanged();

    if (token.isEmpty())
        return;

    // Opening a room is a good moment to try an unsent message in it.
    kickOutbox();
    // ...and a put-back of its read marker that is still due (it failed, or never ran).
    {
        const auto hs = m_readSyncs.constFind(token);
        if (hs != m_readSyncs.cend() && hs->holdFloor > 0 && !hs->busy)
            syncReadMarker(token);
    }

    // Show the most recent page from the local cache instantly, then fetch
    // fresh from the API in the background (triggered after the cache loads).
    m_cache->loadMessages(token, kChatPageLimit);

    // No read on open here. A /read without an id sets the marker to the room's last message,
    // which read every topic on every device. The first refresh marks read through markAsRead
    // instead: only while TalQ is in front, and in a topic or General view only as far as
    // everything is seen (syncReadMarker).

    // Begin the periodic read-marker pull while this chat is open.
    m_readMarkerTimer.start();
}

void MessageListModel::setThreadId(int id)
{
    if (m_threadId == id)
        return;

    m_poller->stop();

    beginResetModel();
    m_messages.clear();
    m_messageIds.clear();
    endResetModel();

    m_threadId = id;
    m_oldestMessageId = 0;
    // A read noted in the previous view must not count for this one before it has loaded.
    m_readSyncSeenView = false;
    m_readSyncMoveDivider = false;
    if (id > 0)
        m_readsSuspendedFor.clear();   // the topic it was opened for is open now
    reinsertOutboxTemps();   // the reset above dropped unsent messages of this view
    emit threadIdChanged();
    placeDividerForView();

    m_poller->setThreadId(id);

    if (!m_token.isEmpty())
        loadHistory();
}

void MessageListModel::setHideThreadMessages(bool hide)
{
    if (m_hideThreadMessages == hide)
        return;
    m_hideThreadMessages = hide;
    m_readSyncSeenView = false;   // as in setThreadId
    m_readSyncMoveDivider = false;
    emit hideThreadMessagesChanged();
    placeDividerForView();

    // Reload to apply the filter
    if (!m_token.isEmpty()) {
        m_poller->stop();
        beginResetModel();
        m_messages.clear();
        m_messageIds.clear();
        endResetModel();
        m_oldestMessageId = 0;
        reinsertOutboxTemps();
        loadHistory();
    }
}

void MessageListModel::loadHistory()
{
    if (m_token.isEmpty() || m_loading) return;
    if (!m_hasMoreHistory && m_oldestMessageId > 0) return;  // no more pages

    m_loading = true;
    emit loadingChanged();

    QUrlQuery params;
    params.addQueryItem("lookIntoFuture", "0");
    // Do not let a BACKGROUND read dismiss the user's Talk
    // notifications. The chat GET defaults to markNotificationsAsRead=1,
    // so merely paging history, refreshing the read marker or filling a
    // gap silently cleared notifications the user had not looked at --
    // and it defeated the deliberate "opening a room while TalQ is in the
    // background must not mark it read" guard in setConversationToken,
    // because the follow-up GET dismissed them anyway.
    // Dismissal still happens, via the explicit POST .../read, which
    // calls markMentionNotificationsRead server-side
    // (ChatController.php:1902). Capability: chat-keep-notifications.
    params.addQueryItem("markNotificationsAsRead", "0");
    params.addQueryItem("limit", QString::number(kChatPageLimit));
    // Read marker must NOT advance as a side-effect of fetching history — the
    // NC server marks read by DEFAULT when setReadMarker is absent. Reads are
    // driven only by the focus-gated markAsRead(). (Upstream Talk forces 0 too.)
    params.addQueryItem("setReadMarker", "0");
    if (m_oldestMessageId > 0)
        params.addQueryItem("lastKnownMessageId", QString::number(m_oldestMessageId));

    if (m_threadId > 0)
        params.addQueryItem("threadId", QString::number(m_threadId));

    // The first page of a view (room, topic or General just opened), not a scroll-back page.
    const bool firstPage = m_oldestMessageId <= 0;
    QString currentToken = m_token;
    auto *reply = m_api->getRaw("apps/spreed/api/v1/chat/" + m_token, params);
    m_historyReply = reply;

    connect(reply, &QNetworkReply::finished, this, [this, reply, currentToken, firstPage]() {
        if (m_historyReply == reply) m_historyReply = nullptr;
        reply->deleteLater();

        if (m_token != currentToken) return;

        m_loading = false;
        emit loadingChanged();

        QByteArray lastCommonRead = reply->rawHeader("X-Chat-Last-Common-Read");
        if (!lastCommonRead.isEmpty())
            onLastCommonReadChanged(lastCommonRead.toInt());

        if (reply->error() != QNetworkReply::NoError) {
            startPoller();
            return;
        }

        QByteArray body = reply->readAll();
        QJsonDocument doc = QJsonDocument::fromJson(body);
        QJsonObject ocs = doc.object()["ocs"].toObject();
        QJsonArray data = ocs["data"].toArray();

        if (data.isEmpty()) {
            m_hasMoreHistory = false;
            emit hasMoreHistoryChanged();
            startPoller();
            return;
        }

        // Less than requested = no more pages
        if (data.size() < kChatPageLimit) {
            m_hasMoreHistory = false;
            emit hasMoreHistoryChanged();
        }

        // API returns newest-first; keep as-is (our storage is newest-first)
        QVector<Message> olderMsgs;
        for (const auto &val : data) {
            const QJsonObject obj = val.toObject();
            Message m = Message::fromJson(obj);
            // Control rows are absorbed even on a history page: a reaction or a
            // deletion that only ever appeared here used to be thrown away.
            if (absorbControlMessage(obj, m))
                continue;
            // An unsent message that DID land is redrawn by reinsertOutboxTemps()
            // right before this page loads (topic switch, hide-topics toggle); join
            // it to its real copy here, as refreshLatest and the poller do, or both
            // would be drawn until the next refresh.
            replaceTempByReferenceId(m);
            adoptTopicRoot(m);
            if (m_messageIds.contains(m.id))
                continue;
            if (!passesThreadFilter(m))
                continue;
            olderMsgs.append(m);
        }

        if (!olderMsgs.isEmpty()) {
            m_cache->saveMessages(m_token, olderMsgs);

            for (const auto &m : olderMsgs)
                m_messageIds.insert(m.id);

            // Append older messages at the END (newest-first: old = end)
            int first = m_messages.size();
            beginInsertRows({}, first, first + olderMsgs.size() - 1);
            m_messages.append(olderMsgs);
            endInsertRows();

            // bug 1 — defensive: the append assumes every fetched id is older
            // than the current tail. lookIntoFuture=0 guarantees that today, but
            // keep the same single ordering authority here so a future API/race
            // change can't silently bury a row at the append seam.
            enforceNewestFirstInvariant();
        }

        if (!m_messages.isEmpty())
            m_oldestMessageId = oldestRealId();  // oldest is at the end

        // A topic or General view has just opened: what it shows is seen now, and only that
        // lets the read marker pass it (H9). Nothing else marks read on a view switch. The
        // divider stays above what this view had not shown (placeDividerForView) until the
        // next read.
        if (firstPage && (m_threadId > 0 || m_hideThreadMessages))
            markAsReadImpl(false, true);

        // Don't emit newMessagesAtEnd() — these are OLDER messages appended
        // at the end (top of BottomToTop view). No scroll needed.
        // would jump the user away from what they were reading.

        if (m_historyUntilTargetId > 0) {
            bool found = false;
            for (const auto &m : m_messages) {
                if (m.id == m_historyUntilTargetId) { found = true; break; }
            }
            if (found || --m_historyUntilRemainingPages <= 0) {
                int id = m_historyUntilTargetId;
                m_historyUntilTargetId = 0;
                m_historyUntilRemainingPages = 0;
                emit historyUntilSettled(id, found);
                if (!found)
                    emit errorOccurred(tr("Message not found in recent history"));
            } else {
                loadHistory();
                return;
            }
        }

        startPoller();
    });
}

void MessageListModel::loadHistoryUntil(int messageId)
{
    for (const auto &m : m_messages) {
        if (m.id == messageId) {
            emit historyUntilSettled(messageId, true);
            return;
        }
    }
    // Preferred path: ask the server for the messages AROUND the target in one
    // request.
    //
    // The fallback below walks history backwards a page at a time and gives up
    // after kMaxPages, so a search hit — or a clicked notification — older than
    // roughly 5 x kChatPageLimit messages simply never scrolled into view, and
    // the user got "Message not found in recent history" for a message that is
    // plainly still there. In a busy room that is days of history, not months.
    if (m_contextCapable && m_api && !m_token.isEmpty()) {
        const QString currentToken = m_token;
        QPointer<MessageListModel> guard(this);
        // Centred on the target, so half the window lands either side of it.
        m_api->fetchMessageContext(m_token, messageId, kChatPageLimit,
            [this, guard, currentToken, messageId](bool ok, const QJsonArray &data, int) {
                if (!guard || m_token != currentToken) return;   // destroyed or stale
                if (!ok) {
                    // Endpoint refused: fall back to the page walk rather than
                    // failing the jump outright.
                    qWarning() << "chat context fetch failed for" << messageId
                               << "- falling back to paging history backwards";
                    beginPagedHistoryUntil(messageId);
                    return;
                }

                // Same admission rules as the history merge, so a context
                // fetch cannot smuggle in rows the normal path filters out.
                QVector<Message> fetched;
                for (const auto &val : data) {
                    const QJsonObject obj = val.toObject();
                    Message m = Message::fromJson(obj);
                    if (absorbControlMessage(obj, m))
                        continue;
                    adoptTopicRoot(m);
                    if (m_messageIds.contains(m.id))
                        continue;
                    if (!passesThreadFilter(m))
                        continue;
                    fetched.append(m);
                }

                if (!fetched.isEmpty()) {
                    m_cache->saveMessages(m_token, fetched);
                    for (const auto &m : fetched)
                        m_messageIds.insert(m.id);
                    const int first = m_messages.size();
                    beginInsertRows({}, first, first + fetched.size() - 1);
                    m_messages.append(fetched);
                    endInsertRows();
                    // ⚠ Load-bearing here in a way it is not for loadHistory().
                    // A context window is centred on the target, so it can
                    // contain messages NEWER than our current newest — the
                    // append-is-always-older assumption does not hold. This is
                    // the single ordering authority and it rebuilds the dedup
                    // mirror and the oldest cursor from the corrected list.
                    enforceNewestFirstInvariant();
                }
                if (!m_messages.isEmpty())
                    m_oldestMessageId = oldestRealId();

                bool found = false;
                for (const auto &m : m_messages)
                    if (m.id == messageId) { found = true; break; }
                emit historyUntilSettled(messageId, found);
                if (!found)
                    emit errorOccurred(tr("Message not found in recent history"));
                startPoller();
            });
        return;
    }

    beginPagedHistoryUntil(messageId);
}

// The pre-0.65.3 behaviour: page backwards until the target shows up or the
// budget runs out. Still the whole implementation on a server without
// `chat-get-context`, and the fallback when the context endpoint refuses.
void MessageListModel::beginPagedHistoryUntil(int messageId)
{
    static constexpr int kMaxPages = 5;
    m_historyUntilTargetId = messageId;
    m_historyUntilRemainingPages = kMaxPages;
    loadHistory();
}

void MessageListModel::startPoller()
{
    // Newest SERVER id. Index 0 is a pending temp (negative id) while a send is
    // unconfirmed -- seeding from it refused to start the poller at all, and
    // refreshLatest() had just stopped it (RCA 2026-10-03: "Poller: NOT
    // starting" twice, then silence until the resend's POST happened to work).
    int lastId = newestRealId();
    if (lastId <= 0) {
        qDebug() << "Poller: NOT starting — no messages loaded yet for" << m_token;
        return;  // never poll with lastKnown=0, it downloads entire history
    }
    // bug 1 — never seed the poll cursor BACKWARD. The open sequence fires
    // several competing startPoller() calls (cache→refreshLatest, topic-mode
    // reload, push/activation refresh); one of them can run while m_messages
    // index-0 is momentarily the older cached id, which reverted the live
    // cursor (e.g. 18055→18054) and triggered a redundant re-fetch + model
    // reset — the churn behind the intermittent "message not in the room".
    // Clamp to the value the poller already reached for this same room.
    if (m_poller->currentToken() == m_token)
        lastId = qMax(lastId, m_poller->lastKnownMessageId());
    m_poller->setThreadId(m_threadId);
    m_poller->setLastKnownCommonRead(m_lastCommonRead);
    m_poller->start(m_token, lastId);
}

void MessageListModel::trimOldMessages()
{
    // Memory cap for the live model. Holds several full pages so a live
    // message arriving (which triggers this trim) doesn't discard history the
    // user just scrolled back to load. Trimmed rows are re-fetchable on scroll.
    static constexpr int MAX_MESSAGES = 600;
    if (m_messages.size() <= MAX_MESSAGES) return;

    int trimCount = m_messages.size() - MAX_MESSAGES;
    int first = m_messages.size() - trimCount;
    for (int i = first; i < m_messages.size(); ++i)
        m_messageIds.remove(m_messages[i].id);
    beginRemoveRows({}, first, m_messages.size() - 1);
    m_messages.remove(first, trimCount);
    endRemoveRows();

    if (!m_messages.isEmpty())
        m_oldestMessageId = oldestRealId();
    m_hasMoreHistory = true;  // can re-fetch trimmed messages on scroll-up
    emit hasMoreHistoryChanged();
}

void MessageListModel::refresh()
{
    refreshLatest();
}

void MessageListModel::refreshReadMarker()
{
    if (m_token.isEmpty()) return;
    if (m_readMarkerReply) return;  // a probe is already in flight

    // Cheapest possible chat request: 1 message back, no read-marker side
    // effects. We only care about the X-Chat-Last-Common-Read header.
    QUrlQuery params;
    params.addQueryItem("lookIntoFuture", "0");
    params.addQueryItem("markNotificationsAsRead", "0");
    params.addQueryItem("limit", "1");
    params.addQueryItem("setReadMarker", "0");

    QString currentToken = m_token;
    int capturedGen = m_generation;
    auto *reply = m_api->getRaw("apps/spreed/api/v1/chat/" + m_token, params);
    m_readMarkerReply = reply;

    connect(reply, &QNetworkReply::finished, this, [this, reply, currentToken, capturedGen]() {
        if (m_readMarkerReply == reply) m_readMarkerReply = nullptr;
        reply->deleteLater();
        if (m_generation != capturedGen) return;  // conversation switched
        if (m_token != currentToken) return;
        if (reply->error() != QNetworkReply::NoError) return;

        QByteArray lastCommonRead = reply->rawHeader("X-Chat-Last-Common-Read");
        if (!lastCommonRead.isEmpty())
            onLastCommonReadChanged(lastCommonRead.toInt());
    });
}

void MessageListModel::refreshLatest()
{
    if (m_token.isEmpty()) return;

    // Fetch the latest page from the server (lookIntoFuture=0, no lastKnownMessageId).
    // This gets the absolute newest messages, regardless of what the cache had.
    QUrlQuery params;
    params.addQueryItem("lookIntoFuture", "0");
    params.addQueryItem("markNotificationsAsRead", "0");
    params.addQueryItem("limit", QString::number(kChatPageLimit));
    // Do NOT mark read here — the server marks read by default when
    // setReadMarker is absent, which would defeat the focus gate on open
    // (refreshLatest runs on every open, focused or not). The focus-gated
    // markAsRead() below is the only authority that advances the marker.
    params.addQueryItem("setReadMarker", "0");

    if (m_threadId > 0)
        params.addQueryItem("threadId", QString::number(m_threadId));

    QString currentToken = m_token;
    int capturedGen = m_generation;
    auto *reply = m_api->getRaw("apps/spreed/api/v1/chat/" + m_token, params);
    m_refreshReply = reply;

    connect(reply, &QNetworkReply::finished, this, [this, reply, currentToken, capturedGen]() {
        if (m_refreshReply == reply) m_refreshReply = nullptr;
        reply->deleteLater();
        // 0.41.6-beta — diagnostics for the "new messages visible in
        // conversation list but not in chat history" field report.
        // Suspect: a fast tab-switch on chat-open bumped m_generation
        // before refreshLatest's reply landed and the result was
        // silently discarded. The two logs below pinpoint which path
        // ate the reply.
        if (m_generation != capturedGen) {
            qInfo().nospace() << "MessageListModel: refreshLatest DROPPED "
                              << "(generation race: capturedGen=" << capturedGen
                              << " current=" << m_generation
                              << " token=" << currentToken << ")";
            return;
        }
        if (m_token != currentToken) {
            qInfo().nospace() << "MessageListModel: refreshLatest DROPPED "
                              << "(token switched: was=" << currentToken
                              << " now=" << m_token << ")";
            return;
        }

        // Read receipt header — must be read before error check
        QByteArray lastCommonRead = reply->rawHeader("X-Chat-Last-Common-Read");
        if (!lastCommonRead.isEmpty())
            onLastCommonReadChanged(lastCommonRead.toInt());

        if (reply->error() != QNetworkReply::NoError) {
            startPoller();
            return;
        }

        QByteArray body = reply->readAll();
        QJsonDocument doc = QJsonDocument::fromJson(body);
        QJsonArray data = doc.object()["ocs"].toObject()["data"].toArray();
        if (data.isEmpty()) {
            startPoller();
            return;
        }

        // Clear-history reconciliation: if the fetch carries a "history_cleared"
        // event, purge our (possibly stale, cached) view BEFORE merging. Covers
        // a device that wasn't viewing the room when another device cleared it —
        // it opens, loads the stale cache, then this fetch wipes it.
        for (const QJsonValue &val : data) {
            if (val.toObject().value(QStringLiteral("systemMessage")).toString()
                    == QLatin1String("history_cleared")) {
                clearLocalHistory();
                break;
            }
        }

        // bug 1 (FIX) — rebuild the dedup index from the AUTHORITATIVE message
        // list before missing-detection. A concurrent open-time reset can
        // leave m_messageIds holding ids no longer in m_messages; the
        // `!m_messageIds.contains(m.id)` test below would then skip a
        // genuinely-new server message as "already known", so it is never
        // merged and the room is missing it until a full re-open. This is the
        // SECOND ingest path with the same desync hazard as onMessagesReceived.
        m_messageIds.clear();
        for (const auto &existing : m_messages)
            m_messageIds.insert(existing.id);

        // A root held (from the cache, or a poll that read it too early) as in no topic,
        // whose topic's notice is in this page: filed before the page is merged.
        const QHash<int, TopicMade> madeTopics = topicsCreatedIn(data);
        if (!madeTopics.isEmpty()) {
            refileTopicRoots(madeTopics);
            emit topicsCreated();
        }

        // [BUG1] trace (verbose only): data is newest-first, so data[0].id is
        // the server's newest. If fetchedNewest carries the missing message
        // but the final model newest (logged at DONE) does not, it was lost in
        // the merge; if fetchedNewest itself lacks it, the server fetch didn't
        // return it.
        if (TalqLog::g_verbose)
            qDebug().nospace() << "[BUG1] refreshLatest token=" << currentToken
                          << " threadId=" << m_threadId
                          << " fetched=" << data.size()
                          << " fetchedNewest=" << (data.isEmpty() ? 0 : data.first().toObject().value(QStringLiteral("id")).toInt())
                          << " modelBefore=" << m_messages.size()
                          << " newestBefore=" << (m_messages.isEmpty() ? 0 : m_messages.first().id);

        // 0.41.2-beta — capture the pre-refresh newest cached ID so we
        // can detect the "multi-device gap": cache has IDs 1-100, the
        // server's latest 50 are 251-300 because another device sent
        // 200 messages while this one was offline. Without this we'd
        // silently leave a gap from 101-250 unreachable (scroll-up's
        // lastKnownMessageId points to the cache's oldest = 1, so
        // pagination returns empty and the gap is invisible).
        int newestPreRefreshId = 0;
        for (int id : m_messageIds)
            newestPreRefreshId = qMax(newestPreRefreshId, id);

        // Build index for existing messages (for edit detection)
        QHash<int, int> idToIndex;
        for (int i = 0; i < m_messages.size(); i++)
            idToIndex[m_messages[i].id] = i;

        // API returns newest-first; process to find missing and edited messages
        QVector<Message> missing;
        for (const auto &val : data) {
            const QJsonObject obj = val.toObject();
            Message m = Message::fromJson(obj);
            if (m.systemMessage == QLatin1String("history_cleared"))
                continue;   // purge already handled by the pre-scan above
            if (absorbControlMessage(obj, m))
                continue;
            // 0.41.3-beta — own-message echo dedup (see onMessagesReceived).
            replaceTempByReferenceId(m);
            adoptTopicRoot(m);   // a root held from before its topic existed (before the filter)
            if (!passesThreadFilter(m)) continue;

            if (!m_messageIds.contains(m.id)) {
                missing.append(m);
            } else {
                // Existing message — check if edited (message text changed).
                // H2 (ChatSyncLogic.h): replaceTempByReferenceId() above can
                // remove a row earlier in THIS loop, shifting/invalidating the
                // idToIndex map built once before the loop. Indexing
                // m_messages[idx] with a stale idx was an out-of-bounds
                // read+write that crashed the app on a just-sent/concurrent
                // message (bug 7). Validate the cached index still maps to this
                // id; if not, fall back to a fresh lookup so edit detection
                // still works and we never index out of bounds.
                int idx = idToIndex.value(m.id, -1);
                const int idAtIdx = (idx >= 0 && idx < m_messages.size())
                                        ? m_messages[idx].id : -1;
                if (!talq::reconcileIndexValid(idx, m_messages.size(), idAtIdx, m.id)) {
                    idx = -1;
                    for (int j = 0; j < m_messages.size(); ++j)
                        if (m_messages[j].id == m.id) { idx = j; break; }
                }
                if (idx >= 0 && m_messages[idx].message != m.message) {
                    m_messages[idx] = m;
                    QModelIndex mi = index(idx);
                    emit dataChanged(mi, mi);
                }
            }
        }

        if (!missing.isEmpty()) {
            // Simple approach: merge missing messages into existing list,
            // sort newest-first, and reset the model. This handles all cases:
            // gaps, interleaved messages, edits, etc.
            for (const auto &m : missing) {
                m_messageIds.insert(m.id);
                m_messages.append(m);
            }

            // Remove duplicates (by ID) and sort newest-first
            QHash<int, int> seen;
            QVector<Message> deduped;
            deduped.reserve(m_messages.size());
            for (const auto &m : m_messages) {
                if (!seen.contains(m.id)) {
                    seen[m.id] = 1;
                    deduped.append(m);
                }
            }
            std::sort(deduped.begin(), deduped.end(), [](const Message &a, const Message &b) {
                return talq::messageSortsBefore(a.id, b.id);
            });

            beginResetModel();
            m_messages = std::move(deduped);
            endResetModel();

            // Oldest cursor must be a REAL id, never a pending temp's negative
            // id (which would poison scroll-up pagination). Temps sort to the
            // front, so the last positive id is the oldest real message.
            for (int i = m_messages.size() - 1; i >= 0; --i)
                if (m_messages[i].id > 0) { m_oldestMessageId = m_messages[i].id; break; }

            // Save updated cache
            m_cache->saveMessages(m_token, m_messages);

            qDebug() << "MessageListModel: refreshLatest merged" << missing.size()
                     << "missing, total=" << m_messages.size();

            // Advance the read marker for messages that arrived via THIS path.
            // The poller's onMessagesReceived marks read on new messages, but
            // when the "chat refresh" signaling hint makes refreshLatest merge a
            // new message FIRST, the poller then dedups it out and returns at its
            // `newMsgs.isEmpty()` guard BEFORE reaching its own markAsRead() — so
            // a message you're looking at in the open room is shown but never
            // marked read on the server (the intermittent "I see it but it's not
            // tagged as read" field bug, 2026-06-03). markAsRead is forward-only
            // and self-dedupes, so it's a safe no-op on a pure gap-fill/re-merge.
            markAsRead();

            // 0.41.2-beta — diagnostic. Count how many fetched messages
            // had a threadId vs were thread-less. Helps tell apart the
            // two field-bug shapes: (a) server has the messages but
            // tagged with a different/no threadId, or (b) server has
            // nothing at all under this token.
            int withThread = 0, withoutThread = 0;
            for (const auto &m : missing)
                (m.threadId > 0 ? withThread : withoutThread) += 1;
            qInfo().nospace() << "MessageListModel: refreshLatest thread-stats "
                              << "token=" << m_token
                              << " filter=" << m_threadId
                              << " missing-with-thread=" << withThread
                              << " missing-without-thread=" << withoutThread;

            // 0.41.2-beta — multi-device gap detection. If the oldest
            // missing message ID is more than one above the newest
            // pre-refresh cached ID, there is a HOLE between them that
            // no scroll-up will ever reach. Kick off the gap-fill loop:
            // page lookIntoFuture=0 from oldestFetched backward until
            // we cross newestPreRefreshId (or hit the page budget).
            int oldestFetchedId = std::numeric_limits<int>::max();
            for (const auto &m : missing)
                oldestFetchedId = qMin(oldestFetchedId, m.id);
            if (newestPreRefreshId > 0
                && oldestFetchedId != std::numeric_limits<int>::max()
                && oldestFetchedId > newestPreRefreshId + 1) {
                static constexpr int kMaxGapFillPages = 20;   // 20 × 100 = up to 2000 missed messages
                m_gapFillCursor         = oldestFetchedId;    // pages older than this
                m_gapFillTargetId       = newestPreRefreshId;
                m_gapFillPagesRemaining = kMaxGapFillPages;
                qInfo().nospace() << "MessageListModel: gap-fill triggered for "
                                  << m_token
                                  << " thread=" << m_threadId
                                  << " — bridging " << newestPreRefreshId
                                  << "+1 → " << oldestFetchedId << "-1";
                runGapFillStep();
            }
        }

        // bug 1 (REAL FIX) — enforce the newest-first invariant. The in-place
        // (no-missing) merge path above does not re-sort, so a model that had
        // drifted out of order would keep the newest messages buried below the
        // fold. Shared single authority (see enforceNewestFirstInvariant()).
        enforceNewestFirstInvariant();

        // Read-receipt guarantee: mark read on ANY latest-id advance while the
        // open room is visible+active — not only on the missing-merge path that
        // already calls markAsRead() above. This covers the in-place merge (no
        // `missing`) and the cache-load→refreshLatest reopen where the server
        // fetch returns nothing new, both of which previously left the newest
        // message unread on the server. markAsRead() is forward-only,
        // focus-gated (ApplicationActive) and self-dedupes via
        // shouldPostReadMarker(lastId > knownServerRead), so it's a cheap no-op
        // when nothing advanced — never spams /read, never clears unread for a
        // backgrounded room.
        markAsRead();

        // [BUG1] trace (verbose only): final model state after the merge.
        if (TalqLog::g_verbose)
            qDebug().nospace() << "[BUG1] refreshLatest DONE token=" << currentToken
                               << " model=" << m_messages.size()
                               << " newest=" << (m_messages.isEmpty() ? 0 : m_messages.first().id);

        // Restart poller from the true latest message
        m_poller->stop();
        startPoller();
    });
}

bool MessageListModel::enforceNewestFirstInvariant()
{
    // Cheap O(n) ordered-check first: pay the reset+sort cost only on real drift.
    // messagePairOrdered shares the exact ordering the sort below uses, so a
    // pending optimistic temp (negative id) at the FRONT counts as correctly
    // newest-first and does NOT trigger a spurious re-sort.
    bool ordered = true;
    for (int i = 1; i < m_messages.size(); ++i)
        if (!talq::messagePairOrdered(m_messages[i - 1].id, m_messages[i].id)) {
            ordered = false; break;
        }
    if (ordered)
        return false;

    // The view renders newest-at-bottom from index 0, so an older id at the
    // front buries the genuinely-newest messages and they stay invisible until
    // a room switch forces a full reload — the "message missing from the open
    // room until I switch away and back" field bug. Re-sort to newest-first and
    // rebuild the dedup mirror + oldest cursor from the corrected list.
    if (TalqLog::g_verbose)
        qDebug().nospace() << "[BUG1] enforceNewestFirstInvariant RE-SORT (front was "
                           << (m_messages.isEmpty() ? 0 : m_messages.first().id) << ")";
    beginResetModel();
    std::sort(m_messages.begin(), m_messages.end(),
              [](const Message &a, const Message &b) {
                  return talq::messageSortsBefore(a.id, b.id);
              });
    endResetModel();
    m_messageIds.clear();
    for (const auto &mm : m_messages)
        m_messageIds.insert(mm.id);
    // Oldest cursor must be a REAL (server) id — never a pending temp's
    // negative id, which would poison scroll-up pagination. After the sort
    // temps are at the front and reals descend, so the last positive id is the
    // oldest real message.
    for (int i = m_messages.size() - 1; i >= 0; --i)
        if (m_messages[i].id > 0) { m_oldestMessageId = m_messages[i].id; break; }
    return true;
}

bool MessageListModel::passesThreadFilter(const Message &m) const
{
    // System messages and own optimistic-still-pending always pass —
    // upstream Talk does the same so the user's just-sent text doesn't
    // disappear the moment they switch tabs.
    if (m.id < 0) return true;
    if (m_threadId > 0) {
        // 0.41.6-beta — reply-chain fallback. If a peer's client (older
        // TalQ or an out-of-band web client) posted INTO this thread but
        // forgot to attach `threadId` to its POST body, the message
        // still has `replyTo` pointing at the seed (because Talk's
        // composer wires replyTo from the active thread context). Admit
        // those by checking the replyTo.id chain. Without this, the
        // strict m.threadId equality blackholed untagged-style
        // thread replies — the "topic shows zero messages" field bug.
        if (m.threadId == m_threadId || m.id == m_threadId)
            return true;
        // replyTo is a JSON object — id is the parent message's numeric id.
        if (m.replyTo.contains(QStringLiteral("id"))
            && m.replyTo.value(QStringLiteral("id")).toInt() == m_threadId)
            return true;
        return false;
    }
    return !(m_hideThreadMessages && m.threadId > 0);
}

bool MessageListModel::replaceTempByReferenceId(const Message &real)
{
    if (real.referenceId.isEmpty()) return false;
    for (int i = 0; i < m_messages.size(); ++i) {
        const auto &t = m_messages[i];
        if (t.id < 0 && t.referenceId == real.referenceId) {
            // REPLACE IN PLACE (do not remove + rely on the caller to re-add).
            // The old remove-only form lost the message whenever a later
            // `continue` in the ingest loop (thread filter) skipped the re-add,
            // and it left a negative-id temp in the list across a sort — which
            // reordered/duplicated the user's just-sent message and corrupted
            // m_oldestMessageId. Swapping the row in place keeps the message
            // present unconditionally, updates the dedup mirror, and — because
            // no row is removed — leaves all other cached indices valid (this
            // also removes the H2 mid-loop index-invalidation hazard).
            // Bug: "send two messages, the first one disappears", 2026-06-04.
            const int tempId = t.id;
            // Read before the entry is dropped below (holdBackAfterOwnPost).
            QString heldToken;
            int heldBucket = 0, heldBefore = 0;
            if (const OutboxEntry *sent = findEntry(tempId)) {
                heldToken = sent->token;
                heldBucket = sent->threadId;
                heldBefore = sent->readMarkerAtSend;
            }
            m_messageIds.remove(tempId);
            m_messageIds.insert(real.id);
            m_messages[i] = real;
            const QModelIndex mi = index(i);
            emit dataChanged(mi, mi);
            // The server has it: the outbox is no longer responsible for it, and
            // its reply callback (if still outstanding) must not touch it.
            if (dropOutboxEntry(tempId)) {
                qInfo().nospace() << "SendOutbox: delivered via echo token=" << m_token
                                  << " temp=" << tempId << " id=" << real.id;
                // The server moved the read marker to this message.
                holdBackAfterOwnPost(heldToken, heldBucket, heldBefore, real.id);
            }
            return true;
        }
    }
    return false;
}

void MessageListModel::runGapFillStep()
{
    if (m_token.isEmpty()
        || m_gapFillCursor <= 0
        || m_gapFillPagesRemaining <= 0) {
        m_gapFillCursor         = 0;
        m_gapFillTargetId       = 0;
        m_gapFillPagesRemaining = 0;
        return;
    }
    QUrlQuery params;
    params.addQueryItem("lookIntoFuture",     "0");
    params.addQueryItem("markNotificationsAsRead", "0");
    params.addQueryItem("limit",              "100");
    params.addQueryItem("setReadMarker",      "0");  // never mark read on backfill (server default is 1)
    params.addQueryItem("lastKnownMessageId", QString::number(m_gapFillCursor));
    if (m_threadId > 0)
        params.addQueryItem("threadId", QString::number(m_threadId));

    const QString  token    = m_token;
    const int      gen      = m_generation;
    const int      targetId = m_gapFillTargetId;
    QNetworkReply *reply    = m_api->getRaw("apps/spreed/api/v1/chat/" + m_token, params);
    m_gapFillReply = reply;

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, token, gen, targetId]() {
        if (m_gapFillReply == reply) m_gapFillReply = nullptr;
        reply->deleteLater();
        if (m_generation != gen || m_token != token) {
            m_gapFillCursor = 0; m_gapFillTargetId = 0; m_gapFillPagesRemaining = 0;
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qWarning() << "MessageListModel: gap-fill page errored — abandoning";
            m_gapFillCursor = 0; m_gapFillTargetId = 0; m_gapFillPagesRemaining = 0;
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        const QJsonArray    data = doc.object()["ocs"].toObject()["data"].toArray();
        if (data.isEmpty()) {
            m_gapFillCursor = 0; m_gapFillTargetId = 0; m_gapFillPagesRemaining = 0;
            return;
        }
        QVector<Message> filled;
        int               oldestInPage = std::numeric_limits<int>::max();
        if (refileTopicRoots(topicsCreatedIn(data)) > 0)
            emit topicsCreated();
        for (const auto &val : data) {
            const QJsonObject obj = val.toObject();
            Message m = Message::fromJson(obj);
            if (absorbControlMessage(obj, m))
                continue;
            adoptTopicRoot(m);
            // 0.41.3-beta — same client-side filter as the receive paths.
            if (!passesThreadFilter(m)) continue;
            oldestInPage = qMin(oldestInPage, m.id);
            if (m_messageIds.contains(m.id))
                continue;
            filled.append(m);
        }
        if (!filled.isEmpty()) {
            for (const auto &m : filled) {
                m_messageIds.insert(m.id);
                m_messages.append(m);
            }
            QHash<int, int> seen;
            QVector<Message> deduped;
            deduped.reserve(m_messages.size());
            for (const auto &m : m_messages) {
                if (!seen.contains(m.id)) {
                    seen[m.id] = 1;
                    deduped.append(m);
                }
            }
            std::sort(deduped.begin(), deduped.end(),
                      [](const Message &a, const Message &b) { return talq::messageSortsBefore(a.id, b.id); });
            beginResetModel();
            m_messages = std::move(deduped);
            endResetModel();
            if (!m_messages.isEmpty())
                m_oldestMessageId = oldestRealId();
            m_cache->saveMessages(m_token, m_messages);
            qDebug() << "MessageListModel: gap-fill page added"
                     << filled.size() << "msgs, total=" << m_messages.size();
        }
        // Continue paging if the oldest message in this page is still
        // newer than the target (gap not yet closed).
        if (oldestInPage != std::numeric_limits<int>::max()
            && oldestInPage > targetId + 1) {
            m_gapFillCursor          = oldestInPage;
            m_gapFillPagesRemaining -= 1;
            runGapFillStep();
        } else {
            qInfo() << "MessageListModel: gap-fill complete for" << m_token
                    << "thread=" << m_threadId;
            m_gapFillCursor = 0; m_gapFillTargetId = 0; m_gapFillPagesRemaining = 0;
        }
    });
}

void MessageListModel::onMessagesReceived(const QJsonArray &messages)
{
    if (messages.isEmpty()) return;

    // bug 1 (TRUE root cause) — the open-time load race can leave m_messageIds
    // (the dedup index) out of sync with m_messages: an id is present in the
    // SET but absent from the LIST. The dedup below then silently DROPS a
    // genuinely-new poll message as a "duplicate" it doesn't actually have —
    // the reproduced "message shows in the conversation list but is missing
    // from the open room" (field log: poller reported "29 new" yet msgs:62
    // never grew). Rebuild the index from the authoritative list so dedup can
    // never reject a message that isn't truly present. O(n) once per batch.
    m_messageIds.clear();
    for (const auto &existing : m_messages)
        m_messageIds.insert(existing.id);

    // A topic made since its first post was read: that post is filed in its topic
    // (the rows held now, and the copy in this batch below), not left in General.
    const QHash<int, TopicMade> madeTopics = topicsCreatedIn(messages);
    if (!madeTopics.isEmpty()) {
        refileTopicRoots(madeTopics);
        emit topicsCreated();
    }

    // [BUG1] trace (verbose only).
    if (TalqLog::g_verbose)
        qDebug().nospace() << "[BUG1] onMessagesReceived n=" << messages.size()
                      << " token=" << m_token
                      << " threadId=" << m_threadId
                      << " modelBefore=" << m_messages.size()
                      << " newestBefore=" << (m_messages.isEmpty() ? 0 : m_messages.first().id);

    QVector<Message> newMsgs;
    for (const auto &val : messages) {
        const QJsonObject obj = val.toObject();
        Message m = Message::fromJson(obj);
        if (m.threadId <= 0 && !madeTopics.isEmpty()) {
            const auto made = madeTopics.constFind(m.id);
            if (made != madeTopics.cend())
                fileAsTopicRoot(m, made.value());   // (a copy read too early; its cached JSON goes in with the batch)
        }
        if (m.isSystem && m.pollId > 0) emit pollTouched(m_token, m.pollId);
        if (m.systemMessage == QLatin1String("history_cleared")) {
            // Whole-conversation clear (DELETE /chat/{token}) — purge locally on
            // every device that receives the event (actor + peer). Upstream says
            // to drop all cached messages on this system message.
            clearLocalHistory();
            continue;
        }
        if (absorbControlMessage(obj, m))
            continue;
        // 0.41.3-beta — own-message echo dedup. If the long-poll
        // returns a message whose referenceId matches a still-pending
        // optimistic temp, replace the temp in-place so the user
        // doesn't see a duplicate (or, worse, lose the temp because
        // it was racing the POST callback).
        replaceTempByReferenceId(m);
        if (m_messageIds.contains(m.id)) {
            if (TalqLog::g_verbose)
                qDebug().nospace() << "[BUG1] skip DEDUP id=" << m.id;
            continue;
        }
        // 0.41.3-beta — client-side thread filter. We no longer ask
        // the server for a threadId-filtered poll (upstream doesn't),
        // so the poll returns ALL room messages. Filter here.
        if (!passesThreadFilter(m)) {
            if (TalqLog::g_verbose)
                qDebug().nospace() << "[BUG1] skip THREADFILTER id=" << m.id
                              << " m.threadId=" << m.threadId
                              << " filterThreadId=" << m_threadId;
            continue;
        }
        newMsgs.append(m);
    }

    // [BUG1] trace (verbose only): how many survived dedup+filter. If the
    // poller reported new messages but this is 0, they were dropped here.
    if (TalqLog::g_verbose)
        qDebug().nospace() << "[BUG1] onMessagesReceived passedDedupFilter=" << newMsgs.size()
                      << " of " << messages.size() << " incoming";
    if (newMsgs.isEmpty()) {
        // Nothing new on screen (a reaction, an edit, our own echo), but the poll
        // has moved on: when the room list already knows a reaction as the
        // room's last entry, this is the moment it may be marked read.
        markHiddenRowsRead();
        return;
    }

    // Save only the newly received messages to cache (not the full list)
    QVector<Message> toCache = newMsgs;

    // Prepend new messages (newest-first: new = front)
    // In BottomToTop view, index 0 is at the bottom — new messages appear at bottom
    //
    // "Front" means just BEHIND any unsent messages pinned there: a pending temp
    // (negative id) sorts newer than every server id. Inserting at row 0 left the
    // list out of order, so enforceNewestFirstInvariant() below paid a model reset
    // and a cold relayout of every row for EACH incoming batch, for as long as one
    // unsent message was waiting -- now the steady state during a reconnect.
    for (const auto &m : newMsgs)
        m_messageIds.insert(m.id);
    std::reverse(newMsgs.begin(), newMsgs.end());
    int lead = 0;
    while (lead < m_messages.size() && m_messages[lead].id < 0) ++lead;
    beginInsertRows({}, lead, lead + newMsgs.size() - 1);
    QVector<Message> merged;
    merged.reserve(m_messages.size() + newMsgs.size());
    for (int i = 0; i < lead; ++i)
        merged.append(std::move(m_messages[i]));
    merged.append(newMsgs);
    for (int i = lead; i < m_messages.size(); ++i)
        merged.append(std::move(m_messages[i]));
    m_messages = std::move(merged);
    endInsertRows();

    // bug 1 (REAL FIX) — the prepend above assumes the batch strictly dominates
    // the current head. Under concurrency (thread-filtered subsets, a late POST
    // echo, the poll cursor running ahead of the model head) that can leave an
    // older id at index 0, burying the newest messages with NO refreshLatest to
    // correct it while the user sits in the room. Enforce the invariant on every
    // live batch — same single authority as refreshLatest, so it can't drift.
    enforceNewestFirstInvariant();

    // [BUG1] trace (verbose only): final state after prepend.
    if (TalqLog::g_verbose)
        qDebug().nospace() << "[BUG1] onMessagesReceived added=" << toCache.size()
                      << " modelAfter=" << m_messages.size()
                      << " newestAfter=" << (m_messages.isEmpty() ? 0 : m_messages.first().id);

    m_cache->saveMessages(m_token, toCache);

    // Trim old messages to prevent unbounded memory growth
    trimOldMessages();

    // Tell listeners where the newest SERVER message is. It is row 0 only when no
    // unsent message is pinned in front; the toast and the sidebar preview used to
    // read row 0 and so showed (or dropped) the user's OWN unsent text instead of
    // the peer's message that had just arrived.
    {
        int newestReal = 0;
        while (newestReal < m_messages.size() && m_messages[newestReal].id < 0) ++newestReal;
        m_latestArrivedRow = newestReal;
    }
    // The ids of the whole batch (not only the newest) for latestBatchRows().
    m_latestBatchIds.clear();
    for (const Message &m : toCache)
        m_latestBatchIds.append(m.id);
    emit newMessagesAtEnd();

    // Auto-mark as read when new messages arrive
    markAsRead();
}

// ===========================================================================
// SEND OUTBOX  (design and rules: see the OutboxEntry comment in the header and
// core/SendRetryPolicy.h; evidence: RCA 2026-10-03, memory
// rca_message-send-retry-lost-on-reconnect)
//
// Before this, a composer message that failed was marked "failed" in RAM and
// never touched again: nothing re-sent it when the link came back, retryMessage
// had no caller since the QML UI went away, and a room switch wiped it.
// ===========================================================================

static qint64 outboxNowMs() { return QDateTime::currentMSecsSinceEpoch(); }

// The id of an unsent message's row: negative, unique for the process, newer = more negative.
// Shared by sendMessage and restoreOutbox, so a restored message can never take a live one's id.
static int nextOutboxTempId()
{
    static int counter = -1;
    return counter--;
}

int MessageListModel::newestRealId() const
{
    for (const auto &m : m_messages)
        if (m.id > 0) return m.id;       // temps (negative) sort to the front
    return 0;
}

int MessageListModel::oldestRealId() const
{
    for (int i = m_messages.size() - 1; i >= 0; --i)
        if (m_messages[i].id > 0) return m_messages[i].id;
    return 0;
}

MessageListModel::OutboxEntry *MessageListModel::findEntry(int tempId)
{
    for (auto &e : m_outbox)
        if (e.tempId == tempId) return &e;
    return nullptr;
}

QString MessageListModel::outboxOwner() const
{
    // user + server: an entry written under one account must never be probed,
    // POSTed or redrawn under another (shared machine, account switch).
    return m_api->user() + QLatin1Char('@') + m_api->serverUrl();
}

QVector<talq::OutboxMessage> MessageListModel::outboxForInstallGate() const
{
    QVector<talq::OutboxMessage> out;
    out.reserve(m_outbox.size());
    for (const auto &e : m_outbox) {
        talq::OutboxMessage m;
        m.roomToken = e.token;
        m.tempId = e.tempId;
        m.sentAtMs = e.sentAtMs;
        m.givenUp = e.permanent;
        m.inFlight = e.inFlight;
        m.lastStatus = e.lastStatus;
        out.append(m);
    }
    return out;
}

bool MessageListModel::canRetry(int tempId) const
{
    for (const auto &e : m_outbox)
        if (e.tempId == tempId) return !e.inFlight;
    return false;
}

int MessageListModel::latestArrivedRow() const
{
    return qBound(0, m_latestArrivedRow, qMax(0, int(m_messages.size()) - 1));
}

QVector<int> MessageListModel::latestBatchRows() const
{
    QVector<int> rows;
    for (int row = 0; row < m_messages.size(); ++row)
        if (m_latestBatchIds.contains(m_messages.at(row).id))
            rows.append(row);
    return rows;
}

MessageListModel::ToastFacts MessageListModel::toastFactsAt(int row) const
{
    ToastFacts f;
    if (row < 0 || row >= m_messages.size())
        return f;
    const Message &m = m_messages.at(row);
    f.messageParameters = m.messageParameters;
    f.replyToActorId = m.replyTo.value(QStringLiteral("actorId")).toString();
    f.replyToId = m.replyToId;
    return f;
}

QString MessageListModel::outboxPath() const
{
    return m_outboxDir.isEmpty() ? talq::outboxstore::defaultPath() : m_outboxDir + QStringLiteral("/unsent_messages.json");
}

void MessageListModel::setOutboxDir(const QString &dir)
{
    if (dir == m_outboxDir) return;
    m_outboxDir = dir;
    m_outboxLoadedFor.clear();
    m_outboxSavedBytes.clear();
}

bool MessageListModel::parkOutbox()
{
    if (!m_outbox.isEmpty()) {
        persistOutbox();
        if (outboxOwner() != m_outboxLoadedFor || m_outboxSavedBytes.isEmpty())
            return false;
        qInfo().nospace() << "SendOutbox: " << m_outbox.size() << " unsent message(s) kept for when the account is back";
    }
    dropOutboxFromMemory();
    return true;
}

void MessageListModel::clearOutbox()
{
    clearFileQueue();   // files still waiting to upload belong to the session that just ended
    // The file goes whatever is in memory: it may hold messages not restored yet (logout before
    // the conversation list loaded). One file of one account, so the owner, which the logout has
    // already cleared from ApiClient, is not needed to find it.
    if (!talq::outboxstore::remove(outboxPath()))
        qWarning() << "SendOutbox: could not delete the unsent messages kept on disk";
    if (!m_outbox.isEmpty())
        qInfo().nospace() << "SendOutbox: cleared (" << m_outbox.size()
                          << " unsent message(s) dropped -- session ended)";
    dropOutboxFromMemory();
}

void MessageListModel::dropOutboxFromMemory()
{
    m_outboxLoadedFor.clear();
    m_outboxSavedBytes.clear();
    if (m_outbox.isEmpty() && m_sendQueue.isEmpty()) return;
    // Their rows go too, or a dead row would stay on screen with nothing behind it.
    QVector<int> temps;
    for (const auto &e : m_outbox) temps.append(e.tempId);
    for (int id : temps) removeTempRow(id);
    m_outbox.clear();
    m_sendQueue.clear();
    // m_probing is left alone on purpose: a probe in flight clears its own entry
    // when its reply lands, and the reply finds no entries to act on.
    syncOutboxTimer();
}

void MessageListModel::persistOutbox()
{
    if (m_api->user().isEmpty() || m_api->serverUrl().isEmpty()) return;   // nobody signed in
    const QString owner = outboxOwner();
    // Never before this account's file has been read: the write would replace what an earlier run
    // left unsent before it was taken up.
    if (owner != m_outboxLoadedFor) return;
    QVector<talq::outboxstore::Record> records;
    records.reserve(m_outbox.size());
    for (const auto &e : m_outbox) {
        if (e.owner != owner) continue;    // another account's entry is dropped by outboxTick
        talq::outboxstore::Record r;
        r.token = e.token;
        r.referenceId = e.referenceId;
        r.text = e.text;
        r.replyToId = e.replyToId;
        r.replyTo = e.replyTo;
        r.threadId = e.threadId;
        r.silent = e.silent;
        r.forward = e.forward;
        r.sentAtSecs = e.sentAtSecs;
        r.sentAtMs = e.sentAtMs;
        r.knownNewestId = e.knownNewestId;
        r.readMarkerAtSend = e.readMarkerAtSend;
        r.postAttempts = e.postAttempts;
        r.everPosted = e.everPosted;
        r.permanent = e.permanent;
        r.lastStatus = e.lastStatus;
        r.lastPostMs = e.everPosted ? e.inFlightSinceMs : 0;
        records.append(r);
    }
    const QByteArray bytes = records.isEmpty() ? QByteArray()
                                               : talq::outboxstore::encode(owner, records);
    if (bytes == m_outboxSavedBytes && !m_outboxSavedBytes.isNull()) return;
    if (talq::outboxstore::save(outboxPath(), owner, records)) {
        // An empty outbox is remembered as "" (not null), so the next empty one is skipped too.
        m_outboxSavedBytes = bytes.isNull() ? QByteArray("") : bytes;
    } else {
        m_outboxSavedBytes.clear();
        // Never the text: only that the copy on disk may now be behind.
        qWarning().nospace() << "SendOutbox: could not write " << records.size()
                             << " unsent message(s) to disk -- they are still kept in memory";
    }
}

void MessageListModel::restoreOutbox()
{
    if (m_api->user().isEmpty() || m_api->serverUrl().isEmpty()) return;   // nobody signed in
    const QString owner = outboxOwner();
    if (owner == m_outboxLoadedFor) return;

    const QString path = outboxPath();
    bool otherOwner = false, unreadable = false;
    const QVector<talq::outboxstore::Record> kept =
        talq::outboxstore::load(path, owner, &otherOwner, &unreadable);
    if (unreadable) {
        // There but not readable now (locked by another program, no access): not "nothing kept".
        // Not marked as read, so nothing is written over it, and the next list refresh tries again.
        qWarning() << "SendOutbox: the unsent messages kept on disk could not be read -- will try again";
        return;
    }
    m_outboxLoadedFor = owner;
    m_outboxSavedBytes.clear();
    if (otherOwner) {
        // Normally gone already (logout deletes it); never shown to, or sent as, this account.
        qInfo() << "SendOutbox: unsent messages of another account found on disk -- deleted, not restored";
        talq::outboxstore::remove(path);
    }

    const qint64 now = outboxNowMs();
    int restored = 0, givenUp = 0;
    for (const auto &r : kept) {
        bool known = false;
        for (const auto &o : m_outbox)
            if (o.referenceId == r.referenceId) { known = true; break; }
        if (known) continue;
        // Already in the open room's loaded history: it landed before the last run ended.
        if (r.token == m_token) {
            int landedId = 0;
            for (const auto &m : m_messages)
                if (m.id > 0 && m.referenceId == r.referenceId) { landedId = m.id; break; }
            if (landedId > 0) {
                qInfo().nospace() << "SendOutbox: a message kept from the last run is already on the"
                                     " server token=" << r.token << " id=" << landedId;
                continue;
            }
        }

        OutboxEntry e;
        e.token = r.token;
        e.owner = owner;
        e.tempId = nextOutboxTempId();
        e.text = r.text;
        e.referenceId = r.referenceId;
        e.replyToId = r.replyToId;
        e.replyTo = r.replyTo;
        e.threadId = r.threadId;
        e.silent = r.silent;
        e.forward = r.forward;
        e.sentAtSecs = r.sentAtSecs;
        e.sentAtMs = r.sentAtMs;
        // Kept as it was: a newer id would let a history window "prove" absence it cannot prove.
        e.knownNewestId = r.knownNewestId;
        e.readMarkerAtSend = r.readMarkerAtSend;
        e.postAttempts = r.postAttempts;
        e.permanent = r.permanent;
        e.lastStatus = r.lastStatus;
        // Its first attempt is UNKNOWN, whatever the file says: the process may have ended between
        // the write and the POST, or with the POST on its way. everPosted makes the history check
        // the only way it is sent again (SendRetryPolicy afterProbe): found = delivered, provably
        // absent = sent again, anything else = a failed bubble with Retry, never a blind POST.
        e.everPosted = true;
        e.inFlight = false;
        e.slow = false;
        e.manual = false;
        e.inFlightSinceMs = qMin(r.lastPostMs, now);
        e.lastActivityMs = now;
        // A POST that left shortly before the process ended may still be queued on the server:
        // the first check waits as long as after a slow failure (SendRetryPolicy kSlowFailureSettleMs),
        // counted from when it left. A clock that stepped is brought back by sanitizeNextTryMs.
        e.nextTryMs = now;
        if (r.lastPostMs > 0)
            e.nextTryMs = qMax(now, r.lastPostMs + talq::sendretry::kSlowFailureSettleMs);
        e.nextTryMs = talq::sendretry::sanitizeNextTryMs(e.nextTryMs, now);
        // A floor no recovery hint and no Retry may pull the first check under (kickOutbox and
        // retryMessage would otherwise check it 3 s after the restart).
        e.settleUntilMs = e.nextTryMs;
        m_outbox.append(e);
        ++restored;
        if (e.permanent) ++givenUp;
    }

    if (restored > 0) {
        qInfo().nospace() << "SendOutbox: restored " << restored
                          << " unsent message(s) from the last run (" << givenUp
                          << " given up, waiting for Retry or Discard) -- each is checked against"
                             " the room's history before anything is sent again";
        reinsertOutboxTemps();   // the room may already be open
    }
    // Rewrites the file for this account: a message that could not be read back is dropped from it,
    // and a file that held nothing usable is removed.
    persistOutbox();
    syncOutboxTimer();
}

QString MessageListModel::statusFor(const OutboxEntry &e) const
{
    using talq::sendretry::Display;
    return talq::sendretry::displayState(e.inFlight, e.slow, e.everPosted, e.permanent)
            == Display::Failed
        ? QStringLiteral("failed") : QStringLiteral("sending");
}

Message MessageListModel::tempMessageFor(const OutboxEntry &e) const
{
    Message m;
    m.id = e.tempId;
    m.token = e.token;
    m.actorType = "users";
    m.actorId = m_api->davUser();   // as the server will write it: the uid, not the login name (#233)
    m.actorDisplayName = "";
    // #26 — auto-prepended @<bot> visible in own bubble.
    //
    // `message` is RENDERED HTML in this model (MessageTextRole feeds it straight
    // to a QTextDocument), so the raw composer text must go through the same
    // pipeline the server's echo will: this used to store e.text as is, and the
    // pending bubble drew a fence literally and lost everything inside `<...>`
    // ("if (a<b && c>d)" showed as "if (ad)") -- then visibly reshaped when the
    // echo replaced it.
    //
    // e.text itself is untouched and stays the source of truth for the wire:
    // postBodyFor() and the history probe read e.text / e.referenceId, never this
    // field, so nothing is ever POSTed (or compared) in its rendered form. That is
    // also why dedup needs no change -- replaceTempByReferenceId() matches by
    // referenceId, not by text.
    m.message = Message::renderBodyHtml(e.text);
    m.timestamp = e.sentAtSecs;
    m.messageType = "comment";
    m.sendStatus = statusFor(e);
    m.referenceId = e.referenceId;
    m.silent = e.silent;
    // bug 4 — the quote renders immediately, from the parent already in the
    // model when the message was sent; the echo later refines it.
    if (!e.replyTo.isEmpty()) {
        m.replyToId = e.replyToId;
        m.replyTo = e.replyTo;
    }
    // 0.41.3-beta — tag the temp with its thread so the client-side thread
    // filter keeps it visible until the server's echo lands.
    if (e.threadId > 0) m.threadId = e.threadId;
    return m;
}

QJsonObject MessageListModel::postBodyFor(const OutboxEntry &e) const
{
    // The WHOLE original request. The old retryMessage rebuilt it from {message}
    // alone and silently dropped the reply target, the topic and the silent flag.
    QJsonObject body;
    body["message"] = e.text;
    body["referenceId"] = e.referenceId;
    if (e.replyToId > 0)
        body["replyTo"] = e.replyToId;
    if (e.silent) body["silent"] = true;
    // 0.40.9 — Talk's send-message API takes a top-level `threadId` parameter for
    // posting INTO an existing thread; wiring it into `replyTo` rendered every
    // topic message as a reply-quote of the seed.
    if (e.threadId > 0) body["threadId"] = e.threadId;
    return body;
}

bool MessageListModel::entryVisibleInView(const OutboxEntry &e) const
{
    // Same rule as passesThreadFilter for a real message. (passesThreadFilter
    // itself waves every temp through, which is right while the user is typing
    // in a tab but would draw a message from topic A inside topic B on redraw.)
    if (m_threadId > 0) return e.threadId == m_threadId;
    return !(m_hideThreadMessages && e.threadId > 0);
}

void MessageListModel::refreshRowStatus(int tempId)
{
    const OutboxEntry *e = findEntry(tempId);
    if (!e || e->token != m_token) return;
    const QString status = statusFor(*e);
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id != tempId) continue;
        if (m_messages[i].sendStatus != status) {
            m_messages[i].sendStatus = status;
            emit dataChanged(index(i), index(i), {SendStatusRole});
        }
        return;
    }
}

// A forward to another room (or to the open room while a topic is shown) has no bubble on screen
// when it fails: say so once, when the outbox stops trying on its own (its bubble in that room
// still offers Retry and Discard).
void MessageListModel::noteForwardGivenUp(const OutboxEntry &e)
{
    if (e.forward && (e.token != m_token || !entryVisibleInView(e)))
        emit forwardFailedInOtherRoom(e.token);
}

void MessageListModel::syncOutboxTimer()
{
    bool active = false;
    for (const auto &e : m_outbox)
        if (!e.permanent) { active = true; break; }
    if (active && !m_outboxTimer.isActive())
        m_outboxTimer.start();
    else if (!active && m_outboxTimer.isActive())
        m_outboxTimer.stop();
}

bool MessageListModel::dropOutboxEntry(int tempId)
{
    for (int i = 0; i < m_outbox.size(); ++i) {
        if (m_outbox[i].tempId != tempId) continue;
        const QString token = m_outbox[i].token;
        m_outbox.removeAt(i);
        auto it = m_sendQueue.find(token);
        if (it != m_sendQueue.end()) {
            it->removeAll(tempId);
            if (it->isEmpty()) m_sendQueue.erase(it);
        }
        syncOutboxTimer();
        persistOutbox();
        return true;
    }
    return false;
}

void MessageListModel::reinsertOutboxTemps()
{
    if (m_token.isEmpty() || m_outbox.isEmpty()) return;
    QVector<Message> temps;
    const QString owner = outboxOwner();
    for (const auto &e : m_outbox) {
        if (e.token != m_token || e.owner != owner || m_messageIds.contains(e.tempId)
            || !entryVisibleInView(e))
            continue;
        temps.append(tempMessageFor(e));
    }
    if (temps.isEmpty()) return;
    std::sort(temps.begin(), temps.end(), [](const Message &a, const Message &b) {
        return talq::messageSortsBefore(a.id, b.id);
    });
    for (const auto &t : temps)
        m_messageIds.insert(t.id);
    qInfo().nospace() << "SendOutbox: redrawing " << temps.size()
                      << " unsent message(s) token=" << m_token;
    beginInsertRows({}, 0, temps.size() - 1);
    temps.append(std::move(m_messages));
    m_messages = std::move(temps);
    endInsertRows();
}

void MessageListModel::startAttempt(int tempId)
{
    OutboxEntry *e = findEntry(tempId);
    if (!e || e->inFlight) return;

    e->postAttempts++;
    // Where the read marker stands before this message can move it (holdBackAfterOwnPost).
    if (!e->everPosted && m_conversations)
        e->readMarkerAtSend = readFloorFor(e->token);
    // From here on this message may be on the server. A queued one that has not
    // reached this line cannot be, so the history window proves nothing about it
    // and cannot give it up (see afterProbe). A forced re-send (manual) is spent
    // by the POST it forces -- it must not outlive the user's click.
    e->everPosted = true;
    e->manual = false;
    e->attemptSeq = ++m_attemptCounter;
    e->inFlight = true;
    e->slow = false;
    e->inFlightSinceMs = e->lastActivityMs = outboxNowMs();
    const quint64 seq = e->attemptSeq;
    const QString token = e->token;
    qInfo().nospace() << "SendOutbox: POST token=" << token << " temp=" << tempId
                      << " attempt=" << e->postAttempts << " len=" << e->text.length();
    refreshRowStatus(tempId);
    // On disk, marked as posted, BEFORE the request leaves: from here on a quit or a crash keeps
    // it as "may be on the server", which only the history check can settle.
    persistOutbox();

    m_api->post("apps/spreed/api/v1/chat/" + token, postBodyFor(*e),
        [this, tempId, seq, token](bool ok, const QJsonObject &data, int status) {
            onAttemptFinished(tempId, seq, token, ok, data, status);
        });

    // Display only. After 20 s without an answer the bubble says "failed" so the
    // user is never left watching "Sending..." forever (bug 7) -- but this does
    // NOT end the attempt: ApiClient::post has no handle to abort and its own
    // transfer timeout is 30 s, so the request can still land. The attempt stays
    // in flight, and nothing re-sends it, until the reply callback fires.
    QTimer::singleShot(20000, this, [this, tempId, seq]() { onAttemptSlow(tempId, seq); });
}

void MessageListModel::onAttemptSlow(int tempId, quint64 seq)
{
    OutboxEntry *e = findEntry(tempId);
    if (!e || e->attemptSeq != seq || !e->inFlight) return;   // answered, or a newer attempt
    e->slow = true;
    qInfo().nospace() << "SendOutbox: no answer after 20 s token=" << e->token
                      << " temp=" << tempId << " attempt=" << e->postAttempts
                      << " -- shown as failed, request still live";
    refreshRowStatus(tempId);
}

void MessageListModel::onAttemptFinished(int tempId, quint64 seq, const QString &token,
                                         bool ok, const QJsonObject &data, int status)
{
    OutboxEntry *e = findEntry(tempId);
    if (!e) {
        // Already reconciled by the poller's echo (which dropped the entry), or
        // discarded by the user. Whatever was queued behind it has been waiting
        // for exactly this reply: let it go.
        qInfo().nospace() << "SendOutbox: reply for an untracked send temp=" << tempId
                          << " ok=" << ok << " status=" << status;
        sendNextQueued(token);
        return;
    }

    if (ok && !data.isEmpty()) {
        qInfo().nospace() << "SendOutbox: delivered token=" << token << " temp=" << tempId
                          << " attempts=" << e->postAttempts << " id="
                          << data.value(QStringLiteral("id")).toInt();
        const Message real = Message::fromJson(data);
        deliverReal(token, tempId, real);          // also drops the entry
        sendNextQueued(token);                      // the next one waiting behind it
        return;
    }
    if (seq != e->attemptSeq) {
        qInfo().nospace() << "SendOutbox: ignoring a stale failure token=" << token
                          << " temp=" << tempId << " status=" << status;
        return;
    }

    // A failure. NOT proof of non-delivery: Talk saves before it notifies the HPB,
    // so a timeout, a 5xx or a 400 can follow a message that is already stored.
    // The next step is therefore a history probe, never a blind re-POST.
    e->inFlight = false;
    e->slow = false;
    e->lastStatus = status;
    e->lastActivityMs = outboxNowMs();
    e->needFreshConnection = (status == 0);
    // A POST stopped while a 401 through one of the organisation's other ways in is
    // being confirmed never left the device, and one that such a door answered 401
    // never reached Nextcloud with the password (#185, spec 5.15 rule 8): neither
    // stored the message, so neither uses an attempt of the give-up budget. The next
    // step is still the history check, never a blind POST.
    if (status == 0 && m_api && m_api->doorAuthHold() && e->postAttempts > 0)
        --e->postAttempts;
    // How long it hung before failing: a slow failure means the server may still be
    // working on it, so the first check waits longer (SendRetryPolicy::kSlowFailureMs).
    const qint64 hungMs = qMax<qint64>(0, e->lastActivityMs - e->inFlightSinceMs);
    const auto outcome = talq::sendretry::onPostFailed(status, e->postAttempts, hungMs);
    if (outcome.giveUp) {
        e->permanent = true;
        qInfo().nospace() << "SendOutbox: giving up token=" << token << " temp=" << tempId
                          << " status=" << status << " attempts=" << e->postAttempts
                          << " (needs a manual retry)";
        noteForwardGivenUp(*e);
    } else {
        e->nextTryMs = e->lastActivityMs + outcome.nextTryDelayMs;
        qInfo().nospace() << "SendOutbox: attempt failed token=" << token << " temp=" << tempId
                          << " status=" << status << " attempts=" << e->postAttempts
                          << " next check in " << outcome.nextTryDelayMs << " ms";
    }
    m_sendQueue.remove(token);    // whatever was queued behind this waits behind it
    refreshRowStatus(tempId);
    syncOutboxTimer();
    persistOutbox();
}

void MessageListModel::deliverReal(const QString &token, int tempId, const Message &real)
{
    // Read before the entry is dropped: its topic, and where the read marker was when it was sent.
    int heldBucket = 0, heldBefore = 0;
    const OutboxEntry *sent = findEntry(tempId);
    const bool tracked = sent != nullptr;
    if (sent) {
        heldBucket = sent->threadId;
        heldBefore = sent->readMarkerAtSend;
    }
    dropOutboxEntry(tempId);
    // The server moved the read marker to this message; in a topic or General view it goes
    // back below anything unseen elsewhere. Only once per message: the echo path does it when
    // it drops the entry first.
    if (tracked)
        holdBackAfterOwnPost(token, heldBucket, heldBefore, real.id);
    // A room that is not open has nothing to redraw; opening it later reads the
    // message from the server like any other.
    if (m_token != token) return;

    int idx = -1;
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id == tempId) { idx = i; break; }
    }
    // 0.41.3-beta — the optimistic temp may already be gone: the long-poll caught
    // the same message first and replaceTempByReferenceId() swapped it. If we
    // already hold the real id, we're done — no action needed.
    if (idx < 0) {
        if (m_messageIds.contains(real.id))
            return;   // poller delivered + dedup handled it
        // Edge case: temp gone, real not in model (rare, e.g. cache cleared or the
        // room reset mid-flight). Insert fresh so the user doesn't lose their
        // just-sent message -- behind any newer pending temps, which sort first.
        if (!passesThreadFilter(real)) return;
        int at = 0;
        while (at < m_messages.size() && m_messages[at].id < 0) ++at;
        m_messageIds.insert(real.id);
        beginInsertRows({}, at, at);
        m_messages.insert(at, real);
        endInsertRows();
        m_cache->saveMessages(m_token, {real});
        return;
    }

    // Check if the poller already added this message (race condition)
    bool alreadyExists = false;
    for (int i = 0; i < m_messages.size(); ++i) {
        if (i != idx && m_messages[i].id == real.id) {
            alreadyExists = true;
            break;
        }
    }

    if (alreadyExists) {
        // Poller beat us — remove the optimistic placeholder
        beginRemoveRows({}, idx, idx);
        m_messageIds.remove(tempId);
        m_messages.removeAt(idx);
        endRemoveRows();
        return;
    }

    // Replace optimistic with real — update ID tracking
    m_messageIds.remove(tempId);
    m_messageIds.insert(real.id);
    m_messages[idx] = real;
    emit dataChanged(index(idx), index(idx));
    m_cache->saveMessages(m_token, {real});
    // Two unsent messages can be delivered newest-first; a real row must never
    // sit in front of a pending temp.
    enforceNewestFirstInvariant();
    // bug 7 — a brand-new group opened empty never started the poller (startPoller
    // bails when there is no message id to anchor the long-poll on). Now that the
    // first send has a real server id, start the live poll loop so peer replies
    // appear without the user having to re-select the room.
    if (m_poller && !m_poller->isPolling())
        startPoller();
}

void MessageListModel::sendNextQueued(const QString &token)
{
    auto it = m_sendQueue.find(token);
    if (it == m_sendQueue.end()) return;
    while (!it->isEmpty()) {
        const int id = it->takeFirst();
        const OutboxEntry *e = findEntry(id);
        if (!e || e->permanent || e->inFlight) continue;
        startAttempt(id);
        return;
    }
    m_sendQueue.erase(it);
}

void MessageListModel::outboxTick()
{
    const qint64 now = outboxNowMs();

    // Unsent text belongs to the SESSION. clearOutbox() is the prompt path (logout);
    // this is the net under it: an entry written by another account is never
    // probed, POSTed or kept.
    {
        const QString owner = outboxOwner();
        QVector<int> foreign;
        for (const auto &e : m_outbox)
            if (e.owner != owner) foreign.append(e.tempId);
        for (int id : foreign) {
            qInfo().nospace() << "SendOutbox: dropping an unsent message written by another account temp=" << id;
            dropOutboxEntry(id);
            removeTempRow(id);
        }
    }

    // The deadlines are wall-clock. A clock stepped back after a resume would leave
    // one hours away, and a stepped-back in-flight stamp a watchdog that never fires.
    for (auto &e : m_outbox) {
        e.nextTryMs = talq::sendretry::sanitizeNextTryMs(e.nextTryMs, now);
        e.settleUntilMs = qMin(e.settleUntilMs, talq::sendretry::sanitizeNextTryMs(e.settleUntilMs, now));
        if (e.inFlightSinceMs > now) e.inFlightSinceMs = now;
    }

    // Watchdog: an attempt whose callback never fires (impossible under the 30 s
    // transfer timeout, but the cost of being wrong is a message stuck forever).
    // Its attemptSeq moves on, so a callback that arrives late is stale: a
    // success is still honoured (the message exists), a failure is ignored.
    QVector<int> released;
    for (auto &e : m_outbox) {
        if (!e.inFlight || now - e.inFlightSinceMs <= talq::sendretry::kInFlightWatchdogMs)
            continue;
        qWarning().nospace() << "SendOutbox: attempt never answered, releasing token=" << e.token
                             << " temp=" << e.tempId << " attempt=" << e.postAttempts;
        e.inFlight = false;
        e.slow = false;
        e.attemptSeq = ++m_attemptCounter;
        e.lastStatus = 0;
        e.lastActivityMs = now;
        e.needFreshConnection = true;
        const auto o = talq::sendretry::onPostFailed(0, e.postAttempts,
                                                     now - e.inFlightSinceMs);
        if (o.giveUp) e.permanent = true;
        else          e.nextTryMs = now + o.nextTryDelayMs;
        m_sendQueue.remove(e.token);
        released.append(e.tempId);
    }
    for (int id : released) {
        refreshRowStatus(id);
        if (const OutboxEntry *e = findEntry(id); e && e->permanent)
            noteForwardGivenUp(*e);
    }
    if (!released.isEmpty()) persistOutbox();

    // One probe per room, started only by that room's OLDEST active entry: the
    // ones behind it share its fate, so a retry never overtakes an older message.
    QSet<QString> seen;
    QStringList toProbe;
    for (const auto &e : m_outbox) {
        if (e.permanent || seen.contains(e.token)) continue;
        seen.insert(e.token);
        if (talq::sendretry::headReady(e.inFlight, e.permanent, e.nextTryMs, now))
            toProbe.append(e.token);
    }
    for (const QString &token : toProbe)
        probeToken(token);

    syncOutboxTimer();
}

void MessageListModel::probeToken(const QString &token)
{
    if (m_probing.contains(token)) return;

    // After a transport failure the pooled HTTP/2 connection is the likeliest
    // thing that died; the probe and the POST after it would queue onto it.
    bool freshConnection = false;
    for (auto &e : m_outbox) {
        if (e.token != token || e.permanent || e.inFlight) continue;
        if (e.needFreshConnection) { freshConnection = true; e.needFreshConnection = false; }
    }
    if (freshConnection)
        m_api->dropPooledConnections();

    m_probing.insert(token);

    // The newest page of the room's history. This one request is BOTH the "is the
    // connection back" test and the "did it already land" check. Same flags as
    // refreshLatest: never advance the read marker or clear notifications.
    QUrlQuery params;
    params.addQueryItem("lookIntoFuture", "0");
    params.addQueryItem("markNotificationsAsRead", "0");
    params.addQueryItem("limit", QString::number(kChatPageLimit));
    params.addQueryItem("setReadMarker", "0");
    qInfo().nospace() << "SendOutbox: checking history token=" << token
                      << (freshConnection ? " (fresh connection)" : "");
    const qint64 probeStart = outboxNowMs();
    QNetworkReply *reply = m_api->getRaw("apps/spreed/api/v1/chat/" + token, params);

    connect(reply, &QNetworkReply::finished, this, [this, reply, token, probeStart]() {
        m_probing.remove(token);
        reply->deleteLater();
        const qint64 now = outboxNowMs();
        const int httpStatus =
            ApiClient::httpStatusOf(reply);   // 0 for a door's unconfirmed 401 (#185)

        // An empty history is HTTP 304 with no body (ChatController.php:1109) --
        // a real, conclusive answer. Anything else that is not a clean 200 with a
        // parsable envelope tells us nothing (a captive portal answers 200 with
        // HTML), so it must never be read as "the room is empty".
        QJsonArray page;
        bool answered = false;
        if (reply->error() == QNetworkReply::NoError) {
            if (httpStatus == 304) {
                answered = true;
            } else {
                const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
                const QJsonObject ocs = doc.object().value(QStringLiteral("ocs")).toObject();
                if (!doc.isNull() && ocs.value(QStringLiteral("data")).isArray()) {
                    page = ocs.value(QStringLiteral("data")).toArray();
                    answered = true;
                }
            }
        }

        if (!answered) {
            const bool giveUp = talq::sendretry::classifyProbeFailure(httpStatus)
                                == talq::sendretry::ProbeFailure::GiveUp;
            QVector<int> touched;
            for (auto &e : m_outbox) {
                if (e.token != token || e.permanent || e.inFlight) continue;
                e.lastActivityMs = now;
                if (giveUp) {
                    e.permanent = true;
                } else {
                    ++e.probeFailures;
                    e.nextTryMs = now + talq::sendretry::probeDelayMs(e.probeFailures);
                    if (httpStatus == 0) e.needFreshConnection = true;
                }
                touched.append(e.tempId);
            }
            qInfo().nospace() << "SendOutbox: history check failed token=" << token
                              << " http=" << httpStatus << " error=" << reply->errorString()
                              << (giveUp ? " -- giving up on this room's unsent messages"
                                         : " -- will try again");
            for (int id : touched) {
                refreshRowStatus(id);
                if (const OutboxEntry *failed = findEntry(id); giveUp && failed)
                    noteForwardGivenUp(*failed);
            }
            syncOutboxTimer();
            if (giveUp && !touched.isEmpty()) persistOutbox();
            return;
        }

        // The page, indexed by referenceId.
        QHash<QString, QJsonObject> byRef;
        for (const QJsonValue &v : page) {
            const QJsonObject o = v.toObject();
            const QString ref = o.value(QStringLiteral("referenceId")).toString();
            if (!ref.isEmpty()) byRef.insert(ref, o);
        }
        // How far back the window REALLY reaches. Not the number of messages on the
        // page: Talk applies `limit` to the raw comments and only then drops the ones
        // the caller may not see, so a full window can come back short. X-Chat-Last-Given
        // is the id of the oldest RAW comment in the window (ChatController.php:1212-1214).
        // No header and no messages means the room has no comments at all (the 200-with-[]
        // form of "empty"; the usual form is the 304 above).
        const qint64 lastGiven = reply->rawHeader("X-Chat-Last-Given").toLongLong();
        const bool emptyHistory = httpStatus == 304 || (page.isEmpty() && lastGiven == 0);

        // Decide for every entry of this room first, apply afterwards: delivering
        // removes entries, which must not happen while we walk the list.
        QVector<QPair<int, Message>> delivered;
        QVector<int> toSend, giveUp;
        for (auto &e : m_outbox) {
            if (e.token != token || e.permanent || e.inFlight) continue;
            // Something happened to it while this request was out (its attempt
            // finished, or it was only just queued): the page predates that, and
            // judging it against the page would be judging it against stale data.
            // The next probe takes it.
            if (e.lastActivityMs > probeStart) continue;
            e.probeFailures = 0;
            e.lastActivityMs = now;
            const bool found = byRef.contains(e.referenceId);
            const auto verdict = talq::sendretry::probeVerdict(
                found, emptyHistory, lastGiven, e.knownNewestId);
            switch (talq::sendretry::afterProbe(verdict, e.manual, e.everPosted)) {
            case talq::sendretry::AfterProbe::MarkDelivered:
                delivered.append({e.tempId, Message::fromJson(byRef.value(e.referenceId))});
                break;
            case talq::sendretry::AfterProbe::Resend:
                toSend.append(e.tempId);
                break;
            case talq::sendretry::AfterProbe::GiveUp:
                e.permanent = true;
                giveUp.append(e.tempId);
                break;
            }
        }

        qInfo().nospace() << "SendOutbox: history checked token=" << token
                          << " page=" << page.size() << " lastGiven=" << lastGiven
                          << (emptyHistory ? " (empty room)" : "")
                          << " delivered=" << delivered.size() << " resend=" << toSend.size()
                          << " unclear=" << giveUp.size();
        for (int id : giveUp) {
            qInfo().nospace() << "SendOutbox: history window does not provably cover temp=" << id
                              << " -- not re-sending automatically (could duplicate); Retry forces it";
            refreshRowStatus(id);
            if (const OutboxEntry *failed = findEntry(id))
                noteForwardGivenUp(*failed);
        }
        if (!giveUp.isEmpty()) persistOutbox();
        for (const auto &d : delivered) {
            qInfo().nospace() << "SendOutbox: already on the server token=" << token
                              << " temp=" << d.first << " id=" << d.second.id << " -- not re-sending";
            deliverReal(token, d.first, d.second);
        }
        if (!toSend.isEmpty()) {
            m_sendQueue[token] = QList<int>(toSend.begin(), toSend.end());
            sendNextQueued(token);
        }
        syncOutboxTimer();
    });
}

void MessageListModel::kickOutbox()
{
    const qint64 now = outboxNowMs();
    bool any = false;
    for (auto &e : m_outbox) {
        if (e.permanent || e.inFlight) continue;
        e.nextTryMs = qMax(talq::sendretry::kickedNextTryMs(e.nextTryMs, now, e.lastActivityMs),
                           e.settleUntilMs);
        any = true;
    }
    if (!any) return;
    qInfo() << "SendOutbox: recovery hint -- unsent messages will be checked shortly";
    syncOutboxTimer();     // the 2 s tick picks up the pulled-forward deadline
}

void MessageListModel::retryMessage(int tempId)
{
    OutboxEntry *e = findEntry(tempId);
    if (!e) return;
    if (e->inFlight) {
        qInfo().nospace() << "SendOutbox: Retry ignored, attempt still in flight temp=" << tempId;
        return;
    }
    // Retry means "check, then send if it is not there" -- the user cannot know
    // whether the failed attempt landed, and neither can we. It starts a fresh
    // attempt budget, forgives a permanent classification once, and lets an
    // inconclusive history window through (manual), since otherwise a message in
    // a very busy room could never be re-sent at all.
    e->permanent = false;
    e->manual = true;
    e->postAttempts = 0;
    e->probeFailures = 0;
    e->nextTryMs = 0;
    e->lastActivityMs = outboxNowMs();
    // "Now" is for the room's whole queue: a message behind an older one that is
    // waiting out a backoff would otherwise sit until that deadline, because only
    // the oldest active entry of a room may start a check. Never under a restored
    // message's settle time (restoreOutbox): its last POST may still be queued.
    for (auto &o : m_outbox)
        if (o.token == e->token && !o.permanent && !o.inFlight) o.nextTryMs = o.settleUntilMs;
    qInfo().nospace() << "SendOutbox: manual retry token=" << e->token << " temp=" << tempId;
    refreshRowStatus(tempId);
    syncOutboxTimer();
    persistOutbox();
    QTimer::singleShot(0, this, &MessageListModel::outboxTick);
}

void MessageListModel::discardFailed(int tempId)
{
    if (!findEntry(tempId)) return;
    qInfo().nospace() << "SendOutbox: discarded by the user temp=" << tempId;
    dropOutboxEntry(tempId);
    removeTempRow(tempId);
}

void MessageListModel::removeTempRow(int tempId)
{
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id != tempId) continue;
        beginRemoveRows({}, i, i);
        m_messageIds.remove(tempId);
        m_messages.removeAt(i);
        endRemoveRows();
        return;
    }
}

void MessageListModel::setAutoMentionBot(const QString &mentionSlug)
{
    m_autoMentionBot = mentionSlug.trimmed();
}

// The text that is actually POSTed for `text`, sent now or scheduled: the bot's @-mention goes in
// front in a one-to-one room that has exactly one bot, unless this is a reply or the text already
// addresses the bot (the gate is explained in sendMessage). Public so the composer can measure
// what will really be sent against the server's length limit instead of what is in the box.
QString MessageListModel::outgoingText(const QString &text, int replyToId) const
{
    if (!m_autoMentionBot.isEmpty() && replyToId <= 0
        && !text.contains(QStringLiteral("@") + m_autoMentionBot, Qt::CaseInsensitive))
        return QStringLiteral("@%1 %2").arg(m_autoMentionBot, text);
    return text;
}

void MessageListModel::sendMessage(const QString &text, int replyToId, bool silent)
{
    if (text.trimmed().isEmpty() || m_token.isEmpty())
        return;

    // #26 — in a one_to_one room with exactly one bot enabled, prepend
    // the bot's @-mention so the message reaches it without the user
    // having to type "@aelita" every time.
    //
    // We do NOT auto-prepend if:
    //   * the bot slug is empty (no eligible bot in this room),
    //   * we're sending as a reply (replyToId > 0; reply context already
    //     implies the addressee),
    //   * the text already mentions THIS bot anywhere (case-insensitive).
    //
    // Earlier revision used "text.contains('@')" as the gate but that
    // suppressed auto-mention on perfectly innocent inputs like email
    // addresses, code decorators (@param, @Override, @router.get),
    // Twitter handles — exactly the kind of text users paste into a bot
    // chat ABOUT code. The current gate triggers only when the message
    // truly already addresses the bot.
    const QString actualText = outgoingText(text, replyToId);
    queueTextForRoom(m_token, actualText, replyToId, silent, m_threadId, false);
}

void MessageListModel::queueTextForRoom(const QString &token, const QString &actualText,
                                         int replyToId, bool silent, int threadId, bool forward,
                                         const QString &reference)
{
    emit userSentTo(token);

    // What an earlier run left unsent is read before the first write of this session, which
    // would otherwise replace it (normally the conversation list has done this already).
    restoreOutbox();

    const int tempId = nextOutboxTempId();

    // 0.41.3-beta — referenceId for upstream-compatible dedup. SHA-256
    // hex of a unique tag (mirrors `prepareTemporaryMessage.ts:96-120`).
    // The server echoes the same referenceId back on (a) the POST
    // response with the real numeric id, AND (b) the long-poll event
    // that arrives concurrently for the same own message. Without
    // this key, back-to-back sends + late POST callbacks raced and
    // the FIRST optimistic could be erased — the field bug.
    //
    // It identifies our message; it does NOT make a second POST harmless -- Talk
    // 24 stores a duplicate (no server-side dedup). A re-send therefore goes
    // through the outbox's history check first (see the header).
    // It also says which app sent the message (core/ClientRef.h).
    const QString referenceId = reference.isEmpty() ? talq::clientref::make() : reference;

    // Everything needed to send this message again, exactly as it is sent now.
    OutboxEntry entry;
    entry.token = token;
    entry.owner = outboxOwner();
    // The newest server id this room has right now. A message the server saves
    // from this send on gets a larger one, which is what lets a later history
    // window prove it covers the send (SendRetryPolicy::probeVerdict).
    if (token == m_token)
        entry.knownNewestId = newestRealId();
    else if (m_conversations) {
        Conversation room;
        if (m_conversations->conversationForToken(token, &room))
            entry.knownNewestId = room.lastMessageId;
    }
    entry.tempId = tempId;
    entry.text = actualText;
    entry.referenceId = referenceId;
    entry.replyToId = replyToId > 0 ? replyToId : 0;
    entry.silent = silent;
    entry.forward = forward;
    entry.threadId = threadId > 0 ? threadId : 0;
    entry.sentAtSecs = QDateTime::currentSecsSinceEpoch();
    entry.sentAtMs = entry.lastActivityMs = outboxNowMs();
    const bool showHere = token == m_token && entryVisibleInView(entry);

    // bug 4 — populate the optimistic message's reply parent from the target
    // already in the model, so the quote renders IMMEDIATELY rather than only
    // after the server echo replaces the temp. The echo later refines replyTo
    // with the server's full parent object.
    if (replyToId > 0) {
        for (const auto &p : m_messages) {
            if (p.id != replyToId) continue;
            QJsonObject r;
            r[QStringLiteral("id")]               = p.id;
            r[QStringLiteral("actorId")]          = p.actorId;
            r[QStringLiteral("actorType")]        = p.actorType;
            r[QStringLiteral("actorDisplayName")] = p.actorDisplayName;
            r[QStringLiteral("referenceId")]      = p.rawJson.value(QStringLiteral("referenceId"));
            // The server's parent object carries the RAW text, and
            // ReplyToTextRole / paintReplyQuote read it as raw. p.message is the
            // rendered HTML (escaped, markdown applied), so copying it here put
            // "&lt;" in the quote until the echo replaced it. Take the raw text
            // the message arrived with; a parent with no rawJson (it always has
            // one for a server message) falls back to its plain text.
            const QString rawParent = p.rawJson.value(QStringLiteral("message")).toString();
            r[QStringLiteral("message")] = rawParent.isEmpty()
                ? talq::plainTextFromBodyHtml(p.message) : rawParent;
            // The raw text still holds "{mention-user1}" / "{file}": the
            // parameters are what Message::quoteText turns them into, so the
            // pending quote reads like the echo's.
            const QJsonValue parentParams =
                p.rawJson.value(QStringLiteral("messageParameters"));
            if (parentParams.isObject() && !rawParent.isEmpty())
                r[QStringLiteral("messageParameters")] = parentParams;
            entry.replyTo = r;
            break;
        }
    }

    // An older unsent message in this room is still waiting to be retried: sending
    // this one straight away would land it AHEAD of that one. Queue behind it
    // instead; the outbox sends both, oldest first. An older message that is
    // merely in flight (the user typing quickly) does not hold this one back.
    bool behindOlder = false;
    for (const auto &o : m_outbox) {
        if (o.token == token
            && talq::sendretry::blocksNewSend(o.inFlight, o.permanent)) {
            behindOlder = true;
            break;
        }
    }

    m_outbox.append(entry);
    persistOutbox();   // a message queued behind an older one is on disk before its POST, too
    const Message optimistic = tempMessageFor(m_outbox.last());

    // Prepend at index 0 (newest-first: new = front). A forward to a room that is not open (or to
    // a topic view it does not belong in) has no row here; opening its room draws it
    // (reinsertOutboxTemps) while it is unsent.
    if (showHere) {
        m_messageIds.insert(tempId);
        beginInsertRows({}, 0, 0);
        m_messages.prepend(optimistic);
        endInsertRows();

        emit messageSent();
        m_latestArrivedRow = 0;      // our own temp, which is the front row
        m_latestBatchIds.clear();    // not a received batch: latestBatchRows() is empty
        emit newMessagesAtEnd();
    }

    // 0.41.2-beta — diagnostic. We're chasing a "zero messages in
    // Refunds thread" field bug where one client's messages don't
    // appear under another client's topic tab. Log the threadId we're
    // actually attaching to the send so the server-side state can be
    // compared against the receiver's topic filter.
    qInfo().nospace() << "MessageListModel: sendMessage token=" << token
                      << " threadId=" << threadId
                      << " replyTo=" << replyToId
                      << " len=" << actualText.length()
                      << (behindOlder ? " (queued behind an older unsent message)" : "");

    syncOutboxTimer();
    if (behindOlder)
        kickOutbox();
    else
        startAttempt(tempId);
}

namespace {
std::vector<std::string> toStdStrings(const QStringList &list)
{
    std::vector<std::string> out;
    out.reserve(size_t(list.size()));
    for (const QString &s : list) out.push_back(s.toStdString());
    return out;
}
} // namespace

QStringList MessageListModel::selfReactionsOf(int messageId) const
{
    for (const Message &m : m_messages)
        if (m.id == messageId) return m.reactionsSelf;
    return {};
}

void MessageListModel::setSelfReactions(int messageId, const QStringList &emojis, bool repaint)
{
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id != messageId) continue;
        m_messages[i].reactionsSelf = emojis;
        // The cache persists rawJson, and Message::fromJson reads reactionsSelf back from it.
        if (!m_messages[i].rawJson.isEmpty())
            m_messages[i].rawJson["reactionsSelf"] = QJsonArray::fromStringList(emojis);
        if (repaint) {
            emit dataChanged(index(i), index(i), {ReactionsSelfRole});
            m_cache->saveMessages(m_token, {m_messages[i]});
        }
        return;
    }
}

// A click on a reaction is a toggle. Whether it retracts is decided by the user's own reactions
// on the message (`reactionsSelf`), NOT by a status code: Talk 24 answers a repeated POST of the
// same reaction with 200 "already there" (ReactionController::react; it has no 409), so the
// previous "retract on 409" branch never ran and clicking your own reaction did nothing. An
// unknown or empty set means "add", which is also what an older server without `reactionsSelf`
// gets: add-only, as before.
void MessageListModel::addReaction(int messageId, const QString &emoji)
{
    if (m_token.isEmpty() || messageId <= 0) return;

    const bool retract = talq::reactionClickRetracts(toStdStrings(selfReactionsOf(messageId)),
                                                     emoji.toStdString());
    qDebug() << (retract ? "Removing" : "Adding") << "reaction" << emoji << "on message"
             << messageId << "in" << m_token;

    const QString currentToken = m_token;
    const QString reactionPath = "apps/spreed/api/v1/reaction/" + currentToken + "/" + QString::number(messageId);
    // Shared by both legs. The set is updated from the row's state NOW, not from the state at click
    // time: a poll can change the row while the request is in flight.
    auto done = [this, messageId, currentToken, emoji, retract](bool ok, const QJsonObject &data, int status) {
        // A failure says so, wherever the user is by now. Not the 400/404 to a retract: that
        // reaction is already gone, which is what the click asked for.
        if (!ok && !(retract && (status == 400 || status == 404)))
            emit quietFailure(retract ? tr("Could not remove the reaction %1.").arg(emoji)
                                      : tr("Could not add the reaction %1.").arg(emoji));
        if (m_token != currentToken) return;
        auto selfAfter = [&](bool present) {
            QStringList after;
            for (const std::string &s : talq::selfReactionsAfter(toStdStrings(selfReactionsOf(messageId)),
                                                                emoji.toStdString(), present))
                after.append(QString::fromStdString(s));
            return after;
        };
        if (!ok) {
            // The server answers 400/404 to a DELETE of a reaction that is not there. That means
            // our record is stale (it was taken away elsewhere and the poll has not said so yet):
            // forget it, so the NEXT click adds instead of repeating a retract that can never
            // succeed. Any other failure (offline, 5xx) changes nothing -- the click can be repeated.
            if (retract && (status == 400 || status == 404))
                setSelfReactions(messageId, selfAfter(false), /*repaint*/true);
            return;
        }
        setSelfReactions(messageId, selfAfter(!retract));   // before updateReactions, which saves the row
        updateReactions(messageId, data);
    };
    if (retract) {
        QUrlQuery params;
        params.addQueryItem("reaction", emoji);
        m_api->del(reactionPath, params, done);
    } else {
        QJsonObject body;
        body["reaction"] = emoji;
        m_api->post(reactionPath, body, done);
    }
}

void MessageListModel::updateReactions(int messageId, const QJsonObject &data)
{
    int idx = -1;
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id == messageId) { idx = i; break; }
    }
    if (idx < 0) return;

    QJsonObject reactionsMap;
    for (auto it = data.begin(); it != data.end(); ++it) {
        if (it.value().isArray())
            reactionsMap[it.key()] = it.value().toArray().size();
        else
            reactionsMap[it.key()] = it.value().toInt();
    }
    m_messages[idx].reactions = reactionsMap;
    // Also update rawJson so the cache saves the new reactions
    if (!m_messages[idx].rawJson.isEmpty())
        m_messages[idx].rawJson["reactions"] = data;
    emit dataChanged(index(idx), index(idx), {ReactionsRole, ReactionsSelfRole});
    m_cache->saveMessages(m_token, {m_messages[idx]});
}

void MessageListModel::applyReactionSystemMessage(const QJsonObject &systemMessageJson)
{
    // bug 8 — Nextcloud Talk delivers a reaction by another user as a system
    // message (systemMessage == "reaction" / "reaction_revoked") whose `parent`
    // is the target comment, carrying the authoritative updated reactions map.
    // Previously these events were dropped at ingestion and the target's
    // reactions never updated (and stayed missing across reopen/restart because
    // the cached snapshot was never refreshed). Apply the delta via the same
    // path the local addReaction uses — which updates m_messages, rawJson, the
    // ReactionsRole, and the cache. No-op if the parent/map is absent or the
    // target isn't currently loaded.
    const QJsonObject parent = systemMessageJson.value(QStringLiteral("parent")).toObject();
    const int targetId = parent.value(QStringLiteral("id")).toInt();
    if (targetId <= 0 || !parent.contains(QStringLiteral("reactions")))
        return;
    // The user's own set on this message. The server injects `reactionsSelf` on a parent only when
    // the user has a reaction there (ChatController::loadSelfReactions, :1309-1347, which skips
    // ids with none), so a parent that has `reactions` and no `reactionsSelf` means "none" --
    // taking the key as absent-means-unchanged left the tint, and the next click's toggle, stale
    // after the user's reaction was removed from another device. An older server never sends the
    // key at all; the set is then simply always empty, which is the add-only behaviour it had.
    // Taken before updateReactions so the repaint and the cached row both carry it.
    {
        QStringList self;
        for (const QJsonValue &v : parent.value(QStringLiteral("reactionsSelf")).toArray())
            if (!v.toString().isEmpty()) self.append(v.toString());
        setSelfReactions(targetId, self);
    }
    updateReactions(targetId, parent.value(QStringLiteral("reactions")).toObject());
}

// Control rows are EVENTS, not content. Reactions, edits and deletions all
// arrive as ordinary-looking entries in the same arrays as real messages, and
// each one carries an authoritative update for a message we may already be
// holding -- in memory, in the cache, or both.
//
// Every receive path used to filter them out with its own copy of the same
// condition, and the copies had drifted: the live poll applied a reaction but a
// history page silently dropped it, an edit was discarded everywhere, and a
// deletion never reached the cache from any path at all. One funnel instead, so
// a rule fixed here is fixed on every path that ingests server data.
//
// Returns true when the row was absorbed and must not be admitted as content.
bool MessageListModel::absorbControlMessage(const QJsonObject &obj, const Message &m)
{
    if (m.isReactionMessage()) {
        applyReactionSystemMessage(obj);
        return true;
    }
    if (m.isEditMessage()) {
        applyEditSystemMessage(obj);
        return true;
    }
    if (m.isDeletedMessage()) {
        // "message_deleted" names its victim in `parent`; a "comment_deleted"
        // row IS the victim, already replaced by its tombstone.
        int target = m.id;
        if (m.systemMessage == QLatin1String("message_deleted"))
            target = obj.value(QStringLiteral("parent")).toObject()
                        .value(QStringLiteral("id")).toInt();
        removeMessageById(target);
        return true;
    }
    if (m.isCallJoinLeave())
        return true;
    return false;
}

// The topics a page of server rows says were just made, by root id. The `thread_created`
// notice is posted inside its topic: isThread is true and threadId is the root message's id
// (not the notice's own). Its `parent` is the root, as the server has it now, when it says so.
QHash<int, MessageListModel::TopicMade> MessageListModel::topicsCreatedIn(const QJsonArray &page)
{
    QHash<int, TopicMade> out;
    for (const QJsonValue &v : page) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("systemMessage")).toString() != QLatin1String("thread_created"))
            continue;
        if (!o.value(QStringLiteral("isThread")).toBool())
            continue;
        const int root = o.value(QStringLiteral("threadId")).toInt();
        if (root <= 0 || root == o.value(QStringLiteral("id")).toInt())
            continue;
        TopicMade made;
        made.title = o.value(QStringLiteral("threadTitle")).toString();
        const QJsonObject parent = o.value(QStringLiteral("parent")).toObject();
        if (parent.value(QStringLiteral("id")).toInt() == root
            && parent.value(QStringLiteral("isThread")).toBool()
            && parent.value(QStringLiteral("threadId")).toInt() == root)
            made.root = parent;
        out.insert(root, made);
    }
    return out;
}

// `m`, a message held as in no topic, as the topic's root: the server's own copy when the notice
// carried it, else what the notice says of it (in the topic, titled), written into the cached
// JSON as well, since that is what a restart reads back.
void MessageListModel::fileAsTopicRoot(Message &m, const TopicMade &made)
{
    if (!made.root.isEmpty()) {
        const QString token = m.token;
        m = Message::fromJson(made.root);
        if (m.token.isEmpty())
            m.token = token;   // a `parent` may not repeat it
        return;
    }
    m.threadId = m.id;
    m.threadTitle = made.title;
    if (!m.rawJson.isEmpty()) {
        m.rawJson[QStringLiteral("isThread")] = true;
        m.rawJson[QStringLiteral("threadId")] = m.id;
        m.rawJson[QStringLiteral("threadTitle")] = made.title;
    }
}

bool MessageListModel::putTopicRoot(int row, const Message &now)
{
    // Over the cached copy (keyed by token and id), or a restart brings the old one back.
    if (m_cache && !m_token.isEmpty())
        m_cache->saveMessages(m_token, {now});
    if (passesThreadFilter(now)) {
        m_messages[row] = now;
        emit dataChanged(index(row), index(row));
        return false;
    }
    // General no longer shows it.
    beginRemoveRows(QModelIndex(), row, row);
    m_messages.removeAt(row);
    endRemoveRows();
    m_messageIds.remove(now.id);
    return true;
}

int MessageListModel::refileTopicRoots(const QHash<int, TopicMade> &topics)
{
    if (topics.isEmpty())
        return 0;
    int filed = 0;
    for (int row = 0; row < m_messages.size(); ++row) {
        const Message &held = m_messages[row];
        if (held.id <= 0 || held.threadId > 0)
            continue;   // a pending message, or already in a topic
        const auto t = topics.constFind(held.id);
        if (t == topics.cend())
            continue;
        Message now = held;
        fileAsTopicRoot(now, t.value());
        ++filed;
        if (putTopicRoot(row, now))
            --row;
    }
    return filed;
}

// A page read from the server carries `fresh` already in its topic, while the row held is not:
// the page's copy is the truth (it is real server JSON). Called before the page's own filter,
// which would drop a topic's root from General unseen and leave the stale row for good.
bool MessageListModel::adoptTopicRoot(const Message &fresh)
{
    if (fresh.id <= 0 || fresh.threadId != fresh.id || !m_messageIds.contains(fresh.id))
        return false;
    for (int row = 0; row < m_messages.size(); ++row) {
        if (m_messages[row].id != fresh.id)
            continue;
        if (m_messages[row].threadId > 0)
            return false;
        putTopicRoot(row, fresh);
        return true;
    }
    return false;
}

void MessageListModel::applyEditSystemMessage(const QJsonObject &systemMessageJson)
{
    // Mirrors applyReactionSystemMessage: the authoritative new state rides on
    // `parent`, so re-parse that and replace the loaded copy in place, then
    // write it back to the cache so a restart does not resurrect the old text.
    const QJsonObject parent = systemMessageJson.value(QStringLiteral("parent")).toObject();
    const int targetId = parent.value(QStringLiteral("id")).toInt();
    if (targetId <= 0)
        return;

    const Message edited = Message::fromJson(parent);

    int idx = -1;
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id == targetId) { idx = i; break; }
    }
    if (idx < 0) {
        // Not loaded right now. The cache still holds the stale body, and
        // nothing later would correct it, so overwrite that copy directly --
        // saveMessages keys on (token, message_id), so this replaces it.
        if (m_cache && !m_token.isEmpty())
            m_cache->saveMessages(m_token, {edited});
        return;
    }

    m_messages[idx] = edited;
    emit dataChanged(index(idx), index(idx),
                     {MessageTextRole, LastEditTimestampRole});
    if (m_cache && !m_token.isEmpty())
        m_cache->saveMessages(m_token, {m_messages[idx]});
}

void MessageListModel::removeMessageById(int id)
{
    if (id <= 0)
        return;

    // Purge the CACHE first, and unconditionally.
    //
    // Two bugs lived in the old guard `if (!m_messageIds.contains(id)) return;`.
    // It dropped the row from m_messages and nothing else, so SQLite kept the
    // deleted message forever and handed it straight back on the next load --
    // a message deleted on the server reappeared in the chat after a restart.
    // And because the guard returned early when the target was not currently
    // loaded, a deletion for anything scrolled out of the window (or trimmed by
    // trimOldMessages) was discarded entirely, so the cache was never told at
    // all -- that copy could never be reclaimed by any later event.
    //
    // The reaction path already learned this exact lesson; see
    // applyReactionSystemMessage, whose comment records reactions "stayed
    // missing across reopen/restart because the cached snapshot was never
    // refreshed". Deletion is the same shape of bug with a worse symptom:
    // content the sender explicitly retracted staying on someone's screen.
    if (m_cache && !m_token.isEmpty())
        m_cache->deleteMessage(m_token, id);

    if (!m_messageIds.contains(id))
        return;                       // not on screen; the cache purge was the point
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id == id) {
            beginRemoveRows(QModelIndex(), i, i);
            m_messages.removeAt(i);
            endRemoveRows();
            m_messageIds.remove(id);
            return;
        }
    }
}

void MessageListModel::clearLocalHistory()
{
    qInfo() << "MessageListModel: clearing local history for" << m_token;
    if (!m_messages.isEmpty()) {
        beginResetModel();
        m_messages.clear();
        m_messageIds.clear();
        endResetModel();
    } else {
        m_messageIds.clear();
    }
    m_oldestMessageId = 0;
    m_unreadBoundary = 0;
    m_hasMoreHistory = false;
    reinsertOutboxTemps();   // a cleared room does not cancel what we still owe it
    if (m_cache && !m_token.isEmpty())
        m_cache->clearConversation(m_token);
    emit unreadBoundaryChanged();
    emit hasMoreHistoryChanged();
}

static QString messageRefusalText(talq::TalkRequest request, const QJsonObject &data, int status);

void MessageListModel::deleteMessage(int messageId)
{
    if (m_token.isEmpty() || messageId <= 0) return;

    // Remove locally immediately
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id == messageId) {
            beginRemoveRows({}, i, i);
            m_messageIds.remove(messageId);
            m_messages.removeAt(i);
            endRemoveRows();
            break;
        }
    }

    // Tell server
    QString path = "apps/spreed/api/v1/chat/" + m_token + "/" + QString::number(messageId);
    m_api->del(path, [this](bool ok, const QJsonObject &data, int status) {
        if (!ok)
            emit errorOccurred(messageRefusalText(talq::TalkRequest::DeleteMessage, data, status));
    });
}

// The words for a refused edit, delete or pin of a chat message. TalkRefusalPolicy.h decides
// which reason Talk's answer is; an unrecognised one keeps the old generic line.
static QString messageRefusalText(talq::TalkRequest request, const QJsonObject &data, int status)
{
    using talq::TalkRefusal;
    const TalkRefusal why = talq::classifyTalkRefusal(
        request, status, data.value(QStringLiteral("error")).toString().toStdString());
    switch (request) {
    case talq::TalkRequest::EditMessage:
        switch (why) {
        case TalkRefusal::NoConnection:
            return MessageListModel::tr("The message was not edited: TalQ could not reach the server.");
        case TalkRefusal::TooOldToEdit:
            return MessageListModel::tr("The message was not edited: a message can only be edited "
                                        "for 24 hours after it was sent.");
        case TalkRefusal::EmptyText:
            return MessageListModel::tr("The message was not edited: the new text is empty.");
        case TalkRefusal::TooLong:
            return MessageListModel::tr("The message was not edited: the new text is too long.");
        case TalkRefusal::NotYourMessage:
            return MessageListModel::tr("The message was not edited: you are not allowed to change it.");
        case TalkRefusal::MessageGone:
            return MessageListModel::tr("The message was not edited: it is no longer there.");
        case TalkRefusal::WrongKind:
            return MessageListModel::tr("The message was not edited: this kind of message can't be edited.");
        default:
            return MessageListModel::tr("Failed to edit message (HTTP %1)").arg(status);
        }
    case talq::TalkRequest::DeleteMessage:
        switch (why) {
        case TalkRefusal::NoConnection:
            return MessageListModel::tr("The message was not deleted: TalQ could not reach the server.");
        case TalkRefusal::NotYourMessage:
            return MessageListModel::tr("The message was not deleted: you are not allowed to delete it.");
        case TalkRefusal::WrongKind:
            return MessageListModel::tr("The message was not deleted: it was already deleted, or it is "
                                        "a kind of message that can't be deleted.");
        default:
            return MessageListModel::tr("Failed to delete message");
        }
    case talq::TalkRequest::PinMessage:
        switch (why) {
        case TalkRefusal::NoConnection:
            return MessageListModel::tr("The message was not pinned: TalQ could not reach the server.");
        case TalkRefusal::MessageGone:
            return MessageListModel::tr("The message was not pinned: it is no longer there.");
        case TalkRefusal::WrongKind:
            return MessageListModel::tr("The message was not pinned: this kind of message can't be pinned.");
        case TalkRefusal::NotModerator:
            return MessageListModel::tr("The message was not pinned: only moderators can pin messages.");
        default:
            return MessageListModel::tr("Failed to pin message");
        }
    default:
        break;
    }
    return MessageListModel::tr("The server refused it (HTTP %1).").arg(status);
}

void MessageListModel::editMessage(int messageId, const QString &newText)
{
    if (m_token.isEmpty() || messageId <= 0) { emit editFinished(messageId, false); return; }

    int idx = -1;
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id == messageId) { idx = i; break; }
    }
    if (idx < 0) {
        emit errorOccurred(QStringLiteral("Cannot edit: message not found locally"));
        emit editFinished(messageId, false);
        return;
    }

    QJsonObject body;
    body["message"] = newText;
    QString path = "apps/spreed/api/v1/chat/" + m_token + "/" + QString::number(messageId);
    QString token = m_token;  // stale-callback guard

    m_api->put(path, body,
        [this, messageId, token](bool ok, const QJsonObject &data, int status) {
            if (m_token != token) { emit editFinished(messageId, ok); return; }
            if (!ok) {
                emit errorOccurred(messageRefusalText(talq::TalkRequest::EditMessage, data, status));
                emit editFinished(messageId, false);
                return;
            }
            // 0.40.1 fix (#33) — Talk's PUT /chat/{token}/{id} returns the
            // SYSTEM "message_edited" notification, NOT the edited message
            // itself. The updated message body lives in the response's
            // `parent` field. Earlier code replaced the bubble with the
            // system notification, which the painter/filter rightly hides,
            // so the bubble disappeared until a chat reopen reloaded the
            // original (with new text) from cache/server.
            QJsonObject updatedObj = data;
            if (data.contains(QStringLiteral("parent"))) {
                const QJsonValue parent = data.value(QStringLiteral("parent"));
                if (parent.isObject())
                    updatedObj = parent.toObject();
            }
            Message updated = Message::fromJson(updatedObj);
            if (updated.id <= 0) { emit editFinished(messageId, true); return; }
            for (int i = 0; i < m_messages.size(); ++i) {
                if (m_messages[i].id == messageId) {
                    // This response's `parent` is built without loadSelfReactions, so it never
                    // carries `reactionsSelf`; replacing the row wholesale would forget which
                    // reactions are the user's, and the next click on one would add, not retract.
                    if (!updatedObj.contains(QStringLiteral("reactionsSelf"))) {
                        updated.reactionsSelf = m_messages[i].reactionsSelf;
                        if (!updated.rawJson.isEmpty())
                            updated.rawJson["reactionsSelf"] =
                                QJsonArray::fromStringList(updated.reactionsSelf);
                    }
                    m_messages[i] = updated;
                    QModelIndex mi = index(i);
                    emit dataChanged(mi, mi);
                    m_cache->saveMessages(m_token, {updated});
                    break;
                }
            }
            emit editFinished(messageId, true);
        });
}

void MessageListModel::pinMessage(int messageId)
{
    if (m_token.isEmpty() || messageId <= 0) return;

    // POST to pin endpoint (no body needed)
    QJsonObject empty;
    QString path = "apps/spreed/api/v1/chat/" + m_token + "/" + QString::number(messageId) + "/pin";
    m_api->post(path, empty, [this](bool ok, const QJsonObject &data, int status) {
        if (!ok)
            emit errorOccurred(messageRefusalText(talq::TalkRequest::PinMessage, data, status));
    });
}

QString MessageListModel::messageLink(int messageId) const
{
    if (m_token.isEmpty() || messageId <= 0) return {};

    // Build the Talk web URL for this message
    QString serverUrl = m_api->serverUrl();
    return serverUrl + "/call/" + m_token + "#message_" + QString::number(messageId);
}

void MessageListModel::sendFile(const QString &filePath)
{
    sendFileWithCaption(filePath, QString());
}

void MessageListModel::sendFileWithCaption(const QString &filePath, const QString &caption,
                                           bool deleteWhenShared)
{
    if (m_token.isEmpty() || filePath.isEmpty()) return;
    FileSend fs;
    fs.path = filePath;
    fs.share.caption = caption;
    fs.owned = deleteWhenShared;
    fs.token = m_token;
    fs.share.threadId = m_threadId;
    enqueueFileSends({fs});
}

void MessageListModel::sendFilesWithCaption(const QStringList &filePaths, const QString &caption,
                                            bool firstDeleteWhenShared, bool silent, int replyToId)
{
    QStringList paths;
    for (const QString &p : filePaths)
        if (!p.isEmpty()) paths.append(p);
    if (paths.isEmpty() || m_token.isEmpty()) return;

    // The names the engine would derive (from the junction-resolved path), made distinct.
    QStringList names;
    QStringList mimes;
    for (const QString &p : paths) {
        QString local = p;
        if (local.startsWith(QLatin1String("file:///")))
            local = QUrl(local).toLocalFile();
        names.append(talq::multifile::uploadNameFor(talq::resolveJunctionsInPath(local)));
        mimes.append(talq::multifile::mimeForName(local));
    }
    const QStringList unique = talq::multifile::uniqueUploadNames(names);
    // One caption: on the LAST file of a batch that arrives as an album (2 to 10 pictures and videos,
    // not a reply: the reply below goes on every file, and a reply is never in an album), whose caption
    // is its last message's (core/AlbumLogic.h); on the first of anything else.
    const int captionAt = talq::multifile::captionIndexFor(mimes, replyToId > 0);

    QVector<FileSend> batch;
    for (int i = 0; i < paths.size(); ++i) {
        FileSend fs;
        fs.path = paths.at(i);
        fs.share.caption = i == captionAt ? caption : QString();
        fs.owned = i == 0 && firstDeleteWhenShared;   // the pasted image is the first file, wherever the caption goes
        fs.name = unique.at(i);
        fs.token = m_token;
        fs.share.threadId = m_threadId;
        fs.share.replyToId = replyToId > 0 ? replyToId : 0;
        fs.share.silent = silent;
        fs.batchIndex = i + 1;
        fs.batchTotal = paths.size();
        batch.append(fs);
    }
    enqueueFileSends(batch);
}

QString MessageListModel::sendFileQuietly(const QString &filePath, const QString &token, const QString &caption)
{
    if (token.isEmpty() || filePath.isEmpty()) return QString();
    FileSend fs;
    fs.path = filePath;
    fs.token = token;
    fs.quiet = true;
    fs.share.caption = caption;
    // Named here: the queue may start it before enqueueFileSends returns.
    fs.holdId = QUuid::createUuid().toString(QUuid::Id128);
    enqueueFileSends({fs});
    return fs.holdId;
}

void MessageListModel::enqueueFileSends(const QVector<FileSend> &items)
{
    // Every file, batch and voice note goes through here, with the room it was started in.
    if (!items.isEmpty() && !items.first().token.isEmpty() && !items.first().quiet)
        emit userSentTo(items.first().token);
    for (FileSend fs : items) {
        if (fs.holdId.isEmpty())
            fs.holdId = QUuid::createUuid().toString(QUuid::Id128);
        fs.holdSinceMs = outboxNowMs();
        m_fileQueue.append(fs);
    }
    pumpFileQueue();
}

QVector<MessageListModel::UploadGateItem> MessageListModel::uploadsForInstallGate() const
{
    QVector<UploadGateItem> out;
    if (m_fileQueueRunning && !m_uploadHoldId.isEmpty())
        out.append({m_uploadHoldId, m_uploadRoom, m_uploadHoldSinceMs});
    for (const FileSend &fs : m_fileQueue)
        out.append({fs.holdId, fs.token, fs.holdSinceMs});
    return out;
}

void MessageListModel::pumpFileQueue()
{
    while (!m_fileQueueRunning && !m_fileQueue.isEmpty()) {
        const FileSend fs = m_fileQueue.takeFirst();
        m_fileQueueRunning = true;
        m_uploadBatchIndex = fs.batchIndex;
        m_uploadBatchTotal = fs.batchTotal;
        m_uploadRoom = fs.token;
        m_uploadHoldId = fs.holdId;
        m_uploadHoldSinceMs = fs.holdSinceMs;
        m_uploadQuiet = fs.quiet;
        // The watchdog is NOT armed here: it starts with the first progress emission (the name
        // check). A file that cannot even be opened ends that with the end-of-upload edge, which
        // stops the watchdog, BEFORE it reports its error (possibly a modal box): a timer running
        // under that box would fire a false "stopped responding" if the user left it up.
        startFileSend(fs);
        // The engine names the transfer (m_uploadFileName) when its name check starts; only a send
        // with no room or no path ends before that: nothing is running, so go straight on to the
        // next. Otherwise the end of the transfer comes as the progress edge handled in the
        // constructor (a file that cannot be opened included, after its name check).
        if (m_uploadFileName.isEmpty()) {
            m_fileQueueRunning = false;
            m_fileQueueWatchdog.stop();
            if (fs.quiet)
                emit quietFileSendFinished(fs.holdId, false, tr("there was nothing to send"), false);
        }
    }
    if (!m_fileQueueRunning && m_fileQueue.isEmpty()) {
        m_uploadBatchIndex = 0;
        m_uploadBatchTotal = 0;
        m_uploadRoom.clear();
        m_uploadHoldId.clear();
        m_uploadHoldSinceMs = 0;
        m_uploadQuiet = false;
        flushBatchFailures();     // a batch says what failed ONCE, when it is over
    }
}

void MessageListModel::reportUploadFailure(const QString &name, const QString &reason,
                                           const QString &singleText, bool noConnection)
{
    // One file on its own says so at once. The files of a BATCH collect their failures and say them
    // together when the batch is over (flushBatchFailures): a refusal that hits every file (quota,
    // a proxy limit, the server down) used to stack one modal box per file, because the next upload
    // started inside the first box's event loop -- and none of them said which file it was about.
    // A quiet send's failure goes to its owner only. Still the failed send's state: the next file
    // is pumped from the event loop, after this.
    if (m_uploadQuiet) {
        emit quietFileSendFinished(m_uploadHoldId, false, reason, noConnection);
        return;
    }
    if (m_uploadBatchTotal > 1) {
        m_batchFailures.append({name, reason});
        return;
    }
    emit errorOccurred(!singleText.isEmpty() ? singleText
                                              : tr("Could not send \u201C%1\u201D: %2").arg(name, reason));
}

void MessageListModel::flushBatchFailures()
{
    if (m_batchFailures.isEmpty()) return;
    const QVector<UploadFailure> failures = m_batchFailures;
    m_batchFailures.clear();
    constexpr int kShown = 10;
    QStringList lines;
    for (int i = 0; i < failures.size() && i < kShown; ++i)
        lines.append(QStringLiteral("\u2022 ") + failures.at(i).name
                     + QStringLiteral(" \u2014 ") + failures.at(i).reason);
    if (failures.size() > kShown)
        lines.append(tr("\u2026 and %n more", nullptr, failures.size() - kShown));
    emit errorOccurred(tr("%n file(s) could not be sent:", nullptr, failures.size())
                       + QLatin1Char('\n') + lines.join(QLatin1Char('\n')));
}

void MessageListModel::clearFileQueue()
{
    for (const FileSend &fs : m_fileQueue) {
        if (fs.owned) QFile::remove(fs.path);     // nobody is going to send it now
        // Nothing else to forget: a queued file has no upload id yet, so nothing is noted for it
        // in m_voiceMessageFiles or m_tempUploadSources.
    }
    m_fileQueue.clear();
    m_batchFailures.clear();
}

// Why a WebDAV step of an upload (the PUT of a file or a chunk, the MOVE that assembles a chunked
// one) was refused, as the reason clause reportUploadFailure takes; `fallback` for anything a user
// cannot act on (TalkRefusalPolicy.h UploadFile).
static QString uploadRefusalReason(int status, const QString &fallback)
{
    switch (talq::classifyTalkRefusal(talq::TalkRequest::UploadFile, status, std::string())) {
    case talq::TalkRefusal::FileTooLarge:
        return MessageListModel::tr("the file is larger than the server accepts");
    case talq::TalkRefusal::QuotaExceeded:
        return MessageListModel::tr("your storage on the server is full");
    default:
        return fallback;
    }
}

void MessageListModel::startFileSend(const FileSend &fs)
{
    const QString &filePath = fs.path;
    const bool deleteWhenShared = fs.owned;
    if (fs.token.isEmpty() || filePath.isEmpty()) return;
    const quint64 gen = ++m_uploadGen;     // this upload is now "the one in flight"

    // First the server-side name. The user's own name is kept, but one already on the server from
    // an EARLIER send would be replaced by this upload (and the earlier message would then show
    // this file): a WebDAV PROPFIND asks whether it is taken, and "name (2).ext", "name (3).ext"...
    // are tried until one is free. When the server cannot say (no answer, any other status), a
    // short random suffix makes the name unique instead (MultiFileLogic.h). The check names the
    // transfer, so from here on every way out of startFileSend must emit the end-of-upload edge.
    if (!fs.nameChecked) {
        const QString namePath = filePath.startsWith(QLatin1String("file:///"))
            ? QUrl(filePath).toLocalFile() : filePath;
        const QString base = fs.name.isEmpty()
            ? talq::multifile::uploadNameFor(talq::resolveJunctionsInPath(namePath)) : fs.name;
        const QString candidate = talq::multifile::numberedName(base, fs.nameNumber);
        m_uploadProgress = 0;
        m_uploadFileName = candidate;
        emit uploadProgressChanged();
        const QString path = QStringLiteral("/remote.php/dav/files/") + m_api->davUser()
            + QLatin1Char('/') + attachmentFolder() + QLatin1Char('/') + candidate;
        QMap<QByteArray, QByteArray> checkHeaders;
        checkHeaders.insert("Depth", "0");
        auto *check = m_api->davRequest("PROPFIND", path, QByteArray(), checkHeaders, 30000);
        m_currentUploadReply = check;
        connect(check, &QNetworkReply::finished, this,
                [this, check, next = FileSend(fs), base, candidate, gen]() mutable {
            check->deleteLater();
            if (gen != m_uploadGen) return;      // given up on (the watchdog has said so)
            const int status = check->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (status == 207 && next.nameNumber < 100) {        // taken: try the next number
                ++next.nameNumber;
                startFileSend(next);
                return;
            }
            if (status == 404) {
                next.name = candidate;                           // free
            } else {
                next.name = talq::multifile::suffixedName(
                    base, QUuid::createUuid().toString(QUuid::Id128).left(8));
                qInfo().nospace() << "Upload: could not check whether " << candidate
                                  << " is free (HTTP " << status << ") -- uploading as " << next.name;
            }
            next.nameChecked = true;
            startFileSend(next);
        });
        return;
    }
    // Bookkeeping is keyed by this upload's id (gen), which the share callback carries: two
    // uploads of the same name can never take each other's voice flag or temp file.
    if (fs.voice) m_voiceMessageFiles.insert(gen);

    // Accept both raw paths and file:// URLs
    QString localPath = filePath;
    if (localPath.startsWith("file:///"))
        localPath = QUrl(localPath).toLocalFile();
    // What gets removed after the share, as the caller named it -- not the junction-resolved
    // path below, which can point somewhere else.
    const QString ownedTempPath = deleteWhenShared ? localPath : QString();

    // Resolve junctions in path (Qt 6 blocks traversal of untrusted mount points). Keeps the root
    // of a UNC path, which the inline version used to drop (UploadPathLogic.h).
    localPath = talq::resolveJunctionsInPath(localPath);

    // If the path traverses a junction/symlink, copy to temp first
    // (Windows blocks junction traversal from protected dirs like Program Files)
    QString readPath = localPath;
    QString tempCopy;
    QFile file(readPath);
    if (!file.open(QIODevice::ReadOnly)) {
        const QString openError = file.errorString();   // the reason the USER can act on
        const QString original = QFileInfo(localPath).fileName();
        // Try copying to temp as fallback, under a name that is never reused (TempFileLogic.h):
        // QFile::copy refuses an existing destination, so the old fixed "talq_upload_<name>" made a
        // stale copy or a second file of the same name fail here. The server-side name below comes
        // from the ORIGINAL path, so the copy is free to be anonymous.
        QString copyWhy;
        tempCopy = talq::makeUploadCopy(
            localPath, QStandardPaths::writableLocation(QStandardPaths::TempLocation), &copyWhy);
        if (!tempCopy.isEmpty()) {
            qDebug() << "Upload: cannot read" << localPath << "in place (" << openError
                     << "); reading a copy at" << tempCopy;
            readPath = tempCopy;
            file.setFileName(readPath);
            if (!file.open(QIODevice::ReadOnly)) {
                // Named after the user's file: the copy's name means nothing to them.
                m_uploadProgress = -1; m_uploadFileName.clear(); emit uploadProgressChanged();
                reportUploadFailure(original, file.errorString(),
                                    "Cannot open file: " + localPath + "\n" + file.errorString());
                QFile::remove(tempCopy);
                forgetPendingUpload(gen);   // never reaches the share
                return;
            }
        } else {
            m_uploadProgress = -1; m_uploadFileName.clear(); emit uploadProgressChanged();
            reportUploadFailure(original, openError,
                "Cannot open file: " + localPath + "\n" + openError
                + ((copyWhy.isEmpty() || copyWhy == openError)
                       ? QString()
                       : QStringLiteral("\n(") + tr("copy to a temporary file: %1").arg(copyWhy)
                             + QLatin1Char(')')));
            forgetPendingUpload(gen);   // never reaches the share
            return;
        }
    }

    // The upload name: made safe for a WebDAV path (S5), and distinct within its batch when the
    // queue gave it one (MultiFileLogic.h -- the one sanitiser).
    QString fileName = fs.name.isEmpty() ? talq::multifile::uploadNameFor(localPath) : fs.name;
    if (!ownedTempPath.isEmpty())
        m_tempUploadSources.insert(gen, ownedTempPath);   // removed when its share succeeds

    const qint64 fileSize = file.size();

    // Files at/above the threshold stream via chunked upload (Nextcloud v2) so
    // we never readAll() the whole thing into memory or block the main thread.
    // Default boundary is 100 MB (the old hard reject limit); TALQ_CHUNK_-
    // THRESHOLD_BYTES lowers it so the harness can exercise chunking on a small
    // file deterministically.
    qint64 chunkThreshold = 100LL * 1024 * 1024;
    if (qEnvironmentVariableIsSet("TALQ_CHUNK_THRESHOLD_BYTES"))
        chunkThreshold = qMax<qint64>(1, qEnvironmentVariable("TALQ_CHUNK_THRESHOLD_BYTES").toLongLong());

    // Show upload progress
    m_uploadProgress = 0;
    m_uploadFileName = fileName;
    emit uploadProgressChanged();

    if (fileSize >= chunkThreshold) {
        file.close();   // uploadFileChunked re-opens and streams it in slices
        uploadFileChunked(readPath, fileName, fs.token, fs.share, tempCopy, gen);
        return;
    }

    // Small file: a single WebDAV PUT of the whole body is fine under the
    // threshold.
    QByteArray fileData = file.readAll();
    file.close();
    if (!tempCopy.isEmpty())
        QFile::remove(tempCopy);

    qDebug() << "Uploading file:" << fileName << "(" << fileData.size() << "bytes)";

    QString uploadPath = "/remote.php/dav/files/" + m_api->davUser()
                         + "/" + attachmentFolder() + "/" + fileName;
    auto *uploadReply = m_api->putAbsoluteUrl(uploadPath, fileData);
    m_currentUploadReply = uploadReply;

    // Track upload progress
    connect(uploadReply, &QNetworkReply::uploadProgress, this, [this, gen](qint64 sent, qint64 total) {
        if (gen != m_uploadGen) return;        // given up on: not the upload in flight any more
        if (total > 0) {
            m_uploadProgress = static_cast<double>(sent) / total;
            emit uploadProgressChanged();
        }
    });

    const QString token = fs.token;
    const FileShareMeta share = fs.share;
    connect(uploadReply, &QNetworkReply::finished, this, [this, uploadReply, fileName, token, share, gen]() {
        uploadReply->deleteLater();
        if (gen != m_uploadGen) {              // given up on (and aborted): leave the shared state alone
            forgetPendingUpload(gen);
            return;
        }

        int status = ApiClient::httpStatusOf(uploadReply);   // 0 for a door's unconfirmed 401 (#185)
        if (status != 201 && status != 204) {
            qWarning() << "File upload failed:" << status << uploadReply->errorString();
            m_uploadProgress = -1;
            m_uploadFileName.clear();
            emit uploadProgressChanged();
            forgetPendingUpload(gen);   // the share step that consumes it will never run
            reportUploadFailure(fileName, uploadRefusalReason(status, status > 0
                ? tr("the server refused the upload (HTTP %1)").arg(status)
                : tr("the upload failed")), QString(), status <= 0);
            return;
        }

        m_uploadProgress = 1.0;
        emit uploadProgressChanged();
        shareUploadedFile(fileName, token, share, gen,
                          talq::multifile::davFileIdNumber(QString::fromUtf8(uploadReply->rawHeader("OC-FileId"))));
    });
}

// Where uploads go, and where their share path is rooted. The user can set
// this server-side (capabilities config.attachments.folder); TalQ hard-coded
// "Talk" until 0.65.3 and so ignored the choice. All three call sites -- the
// WebDAV upload path, the share body, and the chunked-upload destination --
// must agree, which is why they all come through here.
QString MessageListModel::attachmentFolder() const
{
    QString f = m_attachmentFolder.isEmpty() ? QStringLiteral("Talk") : m_attachmentFolder;
    while (f.startsWith(QLatin1Char('/'))) f.remove(0, 1);
    while (f.endsWith(QLatin1Char('/')))   f.chop(1);
    return f.isEmpty() ? QStringLiteral("Talk") : f;
}

// Build the exact body to POST when forwarding `messageId`.
//
// Reads `rawJson`, deliberately NOT Message::message: fromJson() rewrites that
// field IN PLACE into rendered html (escape -> markdown -> placeholder
// substitution -> linkify), so by the time anything else sees it the original
// markup is gone. Forwarding used to take that html and flatten it further with
// QTextDocument::toPlainText(), which is why a forwarded message arrived as
// plain text with every marker eaten. rawJson is the server's own bytes and the
// only lossless copy we keep.
// The {mention-*} parameters of a server message, and the keys of every other
// rich object in it (rawBodyFor and taskToggledBodyFor).
static void splitMessageParameters(const QJsonObject &rawJson,
                                   std::vector<talq::MentionParam> *mentions,
                                   std::vector<std::string> *otherKeys)
{
    const QJsonObject params = rawJson.value("messageParameters").toObject();
    for (auto it = params.begin(); it != params.end(); ++it) {
        const QJsonObject p = it.value().toObject();
        if (it.key().startsWith(QLatin1String("mention"))) {
            mentions->push_back({ it.key().toStdString(),
                                  p.value("id").toString().toStdString(),
                                  p.value("name").toString().toStdString() });
        } else {
            otherKeys->push_back(it.key().toStdString());
        }
    }
}

QString MessageListModel::rawBodyFor(int messageId) const
{
    for (const Message &m : m_messages) {
        if (m.id != messageId) continue;

        const QString raw = m.rawJson.value("message").toString();
        if (raw.isEmpty()) return QString();   // optimistic send: no server copy yet

        std::vector<talq::MentionParam> mentions;
        std::vector<std::string> otherKeys;
        splitMessageParameters(m.rawJson, &mentions, &otherKeys);

        // A poll / deck card / shared file is not prose. Upstream re-shares
        // those through their own endpoint; sending the raw "{object}" would
        // deliver literal braces, so hand the caller nothing and let it stay on
        // whatever path already handles them.
        if (talq::carriesRichObject(raw.toStdString(), otherKeys))
            return QString();

        // No attribution here -- this is the SOURCE text. forwardBodyFor() adds
        // the "Forwarded from" line; editing must not.
        return QString::fromStdString(
            talq::forwardBody(raw.toStdString(), mentions, std::string()));
    }
    return QString();   // not in the model
}

// The box is located and flipped on the server's own text WITH its
// {mention-*} placeholders, because that is what the chat rendered and
// numbered (Message::fromJson renders it before substituting the mentions).
// The mentions then go back as `@"<mention-id>"` (TaskListLogic.h), not
// through rawBodyFor()'s forwardBody, which writes an @all as bold text and a
// group or team as a user: nobody reviews a tick's text before it is sent.
QString MessageListModel::taskToggledBodyFor(int messageId, int box, bool wasChecked,
                                             const QString &selfUserId) const
{
    if (messageId <= 0 || box < 0 || selfUserId.isEmpty()) return QString();
    for (const Message &m : m_messages) {
        if (m.id != messageId) continue;

        // Only the user's own markdown comment. A file share or a poll is not
        // edited from TalQ; the server refuses an edit of anything but a comment.
        if (m.actorType != QLatin1String("users") || m.actorId != selfUserId
            || m.isSystem || !m.markdown || m.fileId != 0 || m.pollId != 0
            || m.messageType != QLatin1String("comment"))
            return QString();

        const QString raw = m.rawJson.value("message").toString();
        if (raw.isEmpty()) return QString();

        std::vector<talq::MentionParam> mentions;
        std::vector<std::string> otherKeys;
        splitMessageParameters(m.rawJson, &mentions, &otherKeys);
        if (talq::carriesRichObject(raw.toStdString(), otherKeys))
            return QString();

        const QString toggled = talq::tasklist::toggledTaskText(
            raw, box, wasChecked,
            [](const QString &text) { return Message::renderBodyHtml(text, true); });
        if (toggled.isEmpty()) return QString();

        // The text as it stands and the one to send must differ in exactly one
        // character: the mark.
        const QJsonObject params = m.rawJson.value("messageParameters").toObject();
        bool okBefore = false, okAfter = false;
        const QString before = talq::tasklist::mentionsForEdit(raw, params, &okBefore);
        const QString after = talq::tasklist::mentionsForEdit(toggled, params, &okAfter);
        if (!okBefore || !okAfter || before.size() != after.size()) return QString();
        int differ = 0;
        for (qsizetype i = 0; i < before.size(); ++i)
            if (before.at(i) != after.at(i)) ++differ;
        return differ == 1 ? after : QString();
    }
    return QString();   // not in the model
}

// The body to POST when forwarding: the source text with an attribution line.
QString MessageListModel::forwardBodyFor(int messageId) const
{
    const QString body = rawBodyFor(messageId);
    if (body.isEmpty()) return QString();

    QString author;
    for (const Message &m : m_messages)
        if (m.id == messageId) { author = m.actorDisplayName; break; }

    return QString::fromStdString(
        talq::forwardBody(body.toStdString(), {}, author.toStdString()));
}

// The caption of a file message, as the server's own text: Talk sends "{file}" for a
// file alone and the caption itself for a file with one. Mentions go back to the
// form they were typed in (as rawBodyFor does), so the copy names the same people.
QString MessageListModel::fileCaptionFor(int messageId) const
{
    for (const Message &m : m_messages) {
        if (m.id != messageId || m.fileId <= 0) continue;
        QString caption = m.rawJson.value(QStringLiteral("message")).toString();
        const QJsonObject params = m.rawJson.value(QStringLiteral("messageParameters")).toObject();
        for (auto it = params.begin(); it != params.end(); ++it) {
            const QJsonObject param = it.value().toObject();
            if (param.value(QStringLiteral("type")).toString() == QLatin1String("file"))
                caption.remove(QStringLiteral("{") + it.key() + QLatin1Char('}'));
        }
        caption = caption.trimmed();
        if (caption.isEmpty()) return {};
        std::vector<talq::MentionParam> mentions;
        std::vector<std::string> otherKeys;
        splitMessageParameters(m.rawJson, &mentions, &otherKeys);
        return QString::fromStdString(
            talq::forwardBody(caption.toStdString(), mentions, std::string())).trimmed();
    }
    return {};
}

void MessageListModel::forwardAttachment(int fileId, const QString &path, const QString &fileName,
                                         const QString &caption, int permissions,
                                         const QString &targetToken, bool ownCopy)
{
    if (targetToken.isEmpty()) return;
    if (fileId <= 0) {
        emit errorOccurred(tr("Could not forward the attachment."));
        return;
    }
    const QPointer<MessageListModel> guard(this);
    // A file the user may read but not share on (someone else's attachment reaches its
    // recipients read-only; the server refuses a re-share): the user's OWN copy is shared
    // instead. ONE copy per file, at <attachments folder>/Forwarded/<fileId>/<name>, made on
    // the server with a WebDAV COPY the first time (nothing passes through this PC); every
    // later forward of the same file shares that copy again, so a large file is never
    // stored once per forward.
    auto downloadAndUpload = [this, guard, fileId, fileName, caption, targetToken, ownCopy]() {
        if (!guard) return;
        if (ownCopy) {   // the copy itself was refused: never make another
            emit errorOccurred(tr("Could not forward the attachment."));
            return;
        }
        withDavPath(fileId, [this, guard, fileId, fileName, caption, targetToken](const QString &davPath) {
            if (!guard) return;
            if (davPath.isEmpty()) {
                emit errorOccurred(tr("Could not forward the attachment."));
                return;
            }
            const QString base = QStringLiteral("/remote.php/dav/files/") + m_api->davUser() + QLatin1Char('/');
            const QString folder = attachmentFolder() + QStringLiteral("/Forwarded/") + QString::number(fileId);
            const QString target = folder + QLatin1Char('/') + fileName;
            auto fail = [this]() { emit errorOccurred(tr("Could not forward the attachment.")); };
            auto shareCopy = [this, guard, fileId, target, fileName, caption, targetToken]() {
                if (!guard) return;
                forwardAttachment(fileId, target, fileName, caption, 1 | 16, targetToken, true);
            };
            auto copy = [this, guard, base, davPath, target, shareCopy, fail]() {
                if (!guard) return;
                auto *reply = m_api->davRequest("COPY", base + ApiClient::encodeDavPath(davPath), QByteArray(),
                    {{"Destination", (m_api->serverUrl() + base + ApiClient::encodeDavPath(target)).toUtf8()},
                     {"Overwrite", "F"}}, 120'000);
                connect(reply, &QNetworkReply::finished, this, [reply, shareCopy, fail]() {
                    reply->deleteLater();
                    const int st = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    // 412: another forward of the same file made it meanwhile (Overwrite F).
                    if (st == 201 || st == 204 || st == 412) shareCopy(); else fail();
                });
            };
            // MKCOL each level (201 made, 405 already there), then COPY. The step holds itself
            // only weakly; each request's handler holds the next step strongly until it runs.
            auto parts = std::make_shared<QStringList>(folder.split(QLatin1Char('/'), Qt::SkipEmptyParts));
            auto mkcol = std::make_shared<std::function<void(int)>>();
            std::weak_ptr<std::function<void(int)>> self = mkcol;
            *mkcol = [this, guard, base, parts, self, copy, fail](int level) {
                if (!guard) return;
                if (level >= parts->size()) { copy(); return; }
                const QString dir = parts->mid(0, level + 1).join(QLatin1Char('/'));
                auto *reply = m_api->davRequest("MKCOL", base + ApiClient::encodeDavPath(dir));
                connect(reply, &QNetworkReply::finished, this, [reply, next = self.lock(), level, fail]() {
                    reply->deleteLater();
                    const int st = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    if ((st == 201 || st == 405) && next) (*next)(level + 1); else fail();
                });
            };
            // The copy may exist from an earlier forward: share it as it is.
            auto *head = m_api->davRequest("HEAD", base + ApiClient::encodeDavPath(target));
            connect(head, &QNetworkReply::finished, this, [head, shareCopy, mkcol]() {
                head->deleteLater();
                const int st = head->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                if (st >= 200 && st < 300) shareCopy(); else (*mkcol)(0);
            });
        });
    };

    if (!(permissions & 16) || path.isEmpty()) {
        downloadAndUpload();
        return;
    }
    const QString referenceId = talq::clientref::make();
    QJsonObject body{{QStringLiteral("shareType"), 10},
                     {QStringLiteral("shareWith"), targetToken},
                     {QStringLiteral("path"), path},
                     {QStringLiteral("permissions"), 1},
                     {QStringLiteral("referenceId"), referenceId}};
    QJsonObject meta{{QStringLiteral("referenceId"), referenceId}};
    if (!caption.isEmpty()) meta.insert(QStringLiteral("caption"), caption);
    body.insert(QStringLiteral("talkMetaData"),
                QString::fromUtf8(QJsonDocument(meta).toJson(QJsonDocument::Compact)));
    int newestBefore = 0;
    if (m_conversations) {
        Conversation room;
        if (m_conversations->conversationForToken(targetToken, &room))
            newestBefore = room.lastMessageId;
    }
    if (m_token == targetToken) newestBefore = qMax(newestBefore, newestRealId());
    int markerBefore = 0;
    const quint64 ticket = beginOwnPost(targetToken, &markerBefore);
    m_api->post(QStringLiteral("apps/files_sharing/api/v1/shares"), body,
        [this, guard, targetToken, markerBefore, ticket, downloadAndUpload,
         referenceId, path, newestBefore](bool ok, const QJsonObject &, int status) {
            if (!guard) return;
            ownPostDone(targetToken, ticket);
            if (ok) {
                if (m_token == targetToken) refreshLatest();
                holdBackAfterOwnPost(targetToken, 0, markerBefore);
            } else if (status == 403) {
                // A 403 can also follow a share the server already posted. Read
                // without moving the read marker before making a second file.
                m_api->fetchLatestMessages(targetToken, 100,
                    [this, guard, targetToken, markerBefore, downloadAndUpload,
                     referenceId, path, newestBefore](bool readOk, const QJsonArray &page, int) {
                        if (!guard) return;
                        if (readOk && talq::multifile::sharePostedInPage(
                                page, referenceId, 0, path, newestBefore)) {
                            if (m_token == targetToken) refreshLatest();
                            holdBackAfterOwnPost(targetToken, 0, markerBefore);
                        } else {
                            downloadAndUpload();
                        }
                    });
            } else {
                emit errorOccurred(tr("Could not forward the attachment."));
            }
        });
}

// Forward an existing attachment by re-sharing its path into another
// conversation. Talk 24 has no forward endpoint, so this is what forwarding a
// file means; `path` comes from the file rich-object on the source message.
void MessageListModel::shareExistingFile(const QString &path, const QString &token)
{
    if (path.isEmpty() || token.isEmpty()) return;
    QJsonObject body;
    body["shareType"]   = 10;          // share to a Talk conversation
    body["shareWith"]   = token;
    body["path"]        = path;
    body["permissions"] = 1;           // read-only for recipients
    body["referenceId"] = talq::clientref::make();   // which app sent it (core/ClientRef.h)
    // Where the read marker stands before the share moves it (holdBackAfterOwnPost).
    int markerBefore = 0;
    const quint64 ticket = beginOwnPost(token, &markerBefore);
    m_api->post("apps/files_sharing/api/v1/shares", body,
        [this, token, markerBefore, ticket](bool ok, const QJsonObject &, int status) {
            ownPostDone(token, ticket);
            if (!ok) {
                // files_sharing sends no Talk code: the status alone (TalkRefusalPolicy.h ShareFile).
                switch (talq::classifyTalkRefusal(talq::TalkRequest::ShareFile, status, std::string())) {
                case talq::TalkRefusal::NoConnection:
                    emit errorOccurred(tr("Could not forward the attachment: TalQ could not reach the server."));
                    break;
                case talq::TalkRefusal::CannotPostThere:
                    emit errorOccurred(tr("Could not forward the attachment: it is no longer available to you, "
                                          "or that conversation is gone, read-only, or you may not post in it."));
                    break;
                case talq::TalkRefusal::AlreadyShared:
                    // Talk posts the file message for the existing share and only then refuses
                    // (TalkRefusalPolicy.h ShareFile): it is most likely in the room. Show it, put
                    // the read marker back as after a post, and never suggest forwarding it again.
                    if (m_token == token) refreshLatest();
                    holdBackAfterOwnPost(token, 0, markerBefore);
                    emit errorOccurred(tr("The attachment was already shared in that conversation. "
                                          "The server has most likely posted it there once more; "
                                          "check the conversation before forwarding it again."));
                    break;
                default:
                    emit errorOccurred(tr("Could not forward the attachment."));
                    break;
                }
                return;
            }
            if (m_token == token) refreshLatest();
            // The share went to General (no topic) and moved the read marker to its message.
            holdBackAfterOwnPost(token, 0, markerBefore);
        });
}

void MessageListModel::shareUploadedFile(const QString &fileName, const QString &token,
                                         const FileShareMeta &share, quint64 gen, qint64 fileId)
{
    qDebug() << "File uploaded, sharing to conversation" << token;

    QJsonObject body;
    body["shareType"] = 10;  // share to Talk conversation
    body["shareWith"] = token;
    body["path"] = attachmentFolder() + "/" + fileName;
    body["permissions"] = 1;  // read permission for recipients
    // Which app sent it (core/ClientRef.h). A share takes it as a top-level field, not in
    // talkMetaData (Chat/SystemMessage/Listener.php reads the request parameter).
    const QString referenceId = talq::clientref::make();
    body["referenceId"] = referenceId;

    // talkMetaData carries everything about the share that is not the file
    // itself. Until 0.65.3 only the caption was sent, so attaching a file while
    // a topic was open dropped it into the ROOM ROOT instead of the topic —
    // silently, in the feature 0.65.x had just shipped. The user saw their
    // upload vanish from the topic they were looking at.
    QJsonObject metaData;
    // The same referenceId again, for the history check before a second share (postUploadShare):
    // the server keeps unknown keys of the object with the file message's parameters.
    metaData["referenceId"] = referenceId;
    if (!share.caption.isEmpty())
        metaData["caption"] = share.caption;      // capability: media-caption
    // The topic is the one that was open when the user pressed Send, carried with the upload
    // (FileSend::share). It used to be read HERE, from whatever is open NOW: an upload finishes
    // asynchronously, and a batch of files takes minutes, so a user who moved to another topic
    // (or room -- hence the old token check) had the file filed under the wrong one.
    // Read server-side by Chat/SystemMessage/Listener.php (fixMimeTypeOfVoiceMessage), which
    // reads replyTo and silent from the same object. A replyTo the server cannot reply to (gone,
    // another room, a system message) is dropped there and the file is shared without it.
    if (share.threadId > 0)
        metaData["threadId"] = share.threadId;    // capability: threads
    if (share.replyToId > 0)
        metaData["replyTo"] = share.replyToId;
    if (share.silent)
        metaData["silent"] = true;                // media-caption (not silent-send) gates it

    // A voice message is an ordinary audio attachment PLUS this flag; without
    // it every client renders a file pill instead of a player. The server only
    // honours it for audio/mpeg or audio/wav (ChatController.php:2556), which
    // is why VoiceRecorder writes mp3 and not the opus used elsewhere.
    //
    // The upload id carries this flag through the share callback.
    if (m_voiceMessageFiles.remove(gen))
        metaData["messageType"] = QStringLiteral("voice-message");
    if (!metaData.isEmpty())
        body["talkMetaData"] = QString::fromUtf8(QJsonDocument(metaData).toJson(QJsonDocument::Compact));

    // Where the read marker stands before the share moves it (holdBackAfterOwnPost).
    int markerBefore = 0;
    const quint64 ticket = beginOwnPost(token, &markerBefore);
    const int shareThread = share.threadId;
    // The newest server id known in the room before the share: what lets the history check prove
    // that its window covers the share (as for the outbox, SendRetryPolicy::probeVerdict).
    int knownNewestId = 0;
    if (m_conversations) {
        Conversation room;
        if (m_conversations->conversationForToken(token, &room)) knownNewestId = room.lastMessageId;
    }
    if (token == m_token) knownNewestId = qMax(knownNewestId, newestRealId());
    const auto finish = [this, fileName, token, gen, markerBefore, shareThread, ticket]
        (bool ok, int status) {
            ownPostDone(token, ticket);
            if (gen != m_uploadGen) {
                // This upload was given up on while its share was in flight; the progress state
                // now belongs to another file. If the share went through anyway, finish the
                // bookkeeping and show the message -- and touch nothing shared.
                const QString temp = m_tempUploadSources.take(gen);
                if (ok) {
                    if (!temp.isEmpty()) QFile::remove(temp);
                    if (m_token == token) refreshLatest();
                    holdBackAfterOwnPost(token, shareThread, markerBefore);
                }
                return;
            }
            m_uploadProgress = -1;
            m_uploadFileName.clear();
            emit uploadProgressChanged();

            if (ok) {
                qDebug() << "File shared:" << fileName;
                // The server has the file now: a temp file TalQ made for it (a pasted image, a
                // recorded voice note) has done its job. Only after a success -- on a failure
                // it is the sole copy, and the startup sweep takes it a day later.
                const QString temp = m_tempUploadSources.take(gen);
                if (!temp.isEmpty()) QFile::remove(temp);
                // Refresh to pick up the server-generated file share message
                // (file shares don't create an optimistic placeholder)
                if (m_token == token) {
                    refreshLatest();
                }
                // The share moved the read marker to its message.
                holdBackAfterOwnPost(token, shareThread, markerBefore);
                if (m_uploadQuiet)
                    emit quietFileSendFinished(m_uploadHoldId, true, QString(), false);
            } else {
                m_tempUploadSources.remove(gen);
                // files_sharing sends no Talk code: the status alone (TalkRefusalPolicy.h ShareFile).
                // The file itself is on the server by now; only its message is missing.
                QString why;
                bool noConnection = false;
                switch (talq::classifyTalkRefusal(talq::TalkRequest::ShareFile, status, std::string())) {
                case talq::TalkRefusal::NoConnection:
                    why = tr("it was uploaded, but TalQ could not reach the server to share it into the conversation");
                    noConnection = true;
                    break;
                case talq::TalkRefusal::CannotPostThere:
                    why = tr("the conversation is gone or read-only, or you may no longer post in it");
                    break;
                case talq::TalkRefusal::AlreadyShared:
                    // Talk posts the file message for the share that already exists and only then
                    // refuses (TalkRefusalPolicy.h ShareFile): it is most likely in the room. Show
                    // it, put the read marker back as after a post, and never ask for a second send.
                    if (m_token == token) refreshLatest();
                    holdBackAfterOwnPost(token, shareThread, markerBefore);
                    why = tr("a file with this name was already shared in that conversation; the server "
                             "has most likely posted it there once more, so check the conversation "
                             "before sending it again");
                    break;
                default:
                    why = tr("the server refused to share it into the conversation");
                    break;
                }
                reportUploadFailure(fileName, why, QString(), noConnection);
            }
        };
    postUploadShare(body, token, referenceId, fileId, body.value(QStringLiteral("path")).toString(),
                    knownNewestId, gen, finish);
}

// The share POST of an upload. A share that FAILED may still have posted its file message (Talk
// stores it before it answers, and does not dedupe on referenceId), so it is never simply posted
// again: after the settle time the room's newest 100 messages are read, and the share goes out
// ONCE more only when that page provably covers the first attempt (SendRetryPolicy::probeVerdict)
// and holds neither its referenceId nor the uploaded file. A refusal (403 "already shared"
// included) is never retried, nor is a failure that hung so long the server may still be working
// on it -- but the check still runs for it, so one that did land is reported as sent.
void MessageListModel::postUploadShare(const QJsonObject &body, const QString &token,
                                       const QString &referenceId, qint64 fileId,
                                       const QString &path, int knownNewestId, quint64 gen,
                                       const std::function<void(bool ok, int status)> &finish)
{
    const qint64 postedAtMs = QDateTime::currentMSecsSinceEpoch();
    m_api->post("apps/files_sharing/api/v1/shares", body,
        [this, body, token, referenceId, fileId, path, knownNewestId, gen, finish, postedAtMs]
        (bool ok, const QJsonObject &, int status) {
        if (ok || gen != m_uploadGen
            || talq::sendretry::classifyFailure(status) == talq::sendretry::Failure::Permanent) {
            finish(ok, status);
            return;
        }
        const bool slow = QDateTime::currentMSecsSinceEpoch() - postedAtMs >= talq::sendretry::kSlowFailureMs;
        // Stopped while a 401 through one of the organisation's other ways in is being confirmed
        // (#185, spec 5.15 rule 8): held before it left, or refused by a door that may drop the
        // password. Either way Nextcloud did not store it with the password, so it spends nothing
        // and the upload is not given up because of it: the share step waits for the check to end.
        const bool stopped = status == 0 && m_api && m_api->doorAuthHold();
        if (stopped)
            qInfo().nospace() << "Upload: share stopped token=" << token
                              << " -- a 401 through another way in is being confirmed; checking the room's"
                                 " history once that has ended";
        else
            qInfo().nospace() << "Upload: share failed token=" << token << " http=" << status
                              << " -- checking the room's history before "
                              << (slow ? "deciding (no second share after a slow failure)" : "sharing again");
        checkUploadShare(body, token, referenceId, fileId, path, knownNewestId, gen, finish, status, slow,
                         stopped, int(talq::sendretry::retryDelayMs(1)));
    });
}

// The share step after a failed share POST (postUploadShare): wait waitMs, then read the room's
// history and share once more only when the share is provably absent. While a door's 401 is being
// confirmed (#185, spec 5.15 rule 8) every authenticated request is held, the history check too,
// so the step waits for the check to end instead of ending the upload as failed. It looks again
// every second: the check's end is the "server answers again" edge, and the upload should go on
// at once. The check always ends (cleared, confirmed, or its door taken off the list), and the
// queue's watchdog is kept from reading the wait as a hung transfer. stopped: the failure that
// led here was stopped by such a check, so it was no attempt; an absent share then starts the
// whole step again, with its own one re-share after it.
void MessageListModel::checkUploadShare(const QJsonObject &body, const QString &token,
                                        const QString &referenceId, qint64 fileId,
                                        const QString &path, int knownNewestId, quint64 gen,
                                        const std::function<void(bool ok, int status)> &finish,
                                        int status, bool slow, bool stopped, int waitMs)
{
    // The share step makes no upload progress: keep the queue's stall watchdog from reading the
    // wait for the check as a hung transfer.
    const auto keepAlive = [this, gen]() {
        if (gen == m_uploadGen && m_fileQueueRunning)
            m_fileQueueWatchdog.start(kUploadStallMs);
    };
    keepAlive();
    QTimer::singleShot(waitMs, this,
        [this, body, token, referenceId, fileId, path, knownNewestId, gen, finish, keepAlive, status, slow,
         stopped]() {
        if (gen != m_uploadGen) { finish(false, status); return; }
        // Signed out meanwhile (a confirmed 401 ends that way): no account to ask for.
        if (!m_api || !m_api->isAuthenticated()) { finish(false, status); return; }
        if (m_api->doorAuthHold()) {
            // The history check would be held too: wait for the 401 check to end.
            checkUploadShare(body, token, referenceId, fileId, path, knownNewestId, gen, finish, status, slow,
                             stopped, kShareHoldPollMs);
            return;
        }
        keepAlive();
        // Same flags as the outbox's check: never move the read marker or clear notifications.
        QUrlQuery params;
        params.addQueryItem("lookIntoFuture", "0");
        params.addQueryItem("markNotificationsAsRead", "0");
        params.addQueryItem("limit", "100");
        params.addQueryItem("setReadMarker", "0");
        QNetworkReply *probe = m_api->getRaw("apps/spreed/api/v1/chat/" + token, params);
        connect(probe, &QNetworkReply::finished, this,
            [this, probe, body, token, referenceId, fileId, path, knownNewestId, gen, finish, keepAlive,
             status, slow, stopped]() {
            probe->deleteLater();
            if (gen != m_uploadGen) { finish(false, status); return; }
            const int http = ApiClient::httpStatusOf(probe);   // 0 for a door's unconfirmed 401 (#185)
            // As in probeToken: 304 is an empty room; anything but a clean 200 with an
            // envelope tells nothing (a captive portal answers 200 with HTML).
            QJsonArray page;
            bool answered = false;
            if (probe->error() == QNetworkReply::NoError) {
                if (http == 304) {
                    answered = true;
                } else {
                    const QJsonDocument doc = QJsonDocument::fromJson(probe->readAll());
                    const QJsonObject ocs = doc.object().value(QStringLiteral("ocs")).toObject();
                    if (!doc.isNull() && ocs.value(QStringLiteral("data")).isArray()) {
                        page = ocs.value(QStringLiteral("data")).toArray();
                        answered = true;
                    }
                }
            }
            if (!answered) {
                // Stopped by a door's 401 check that opened meanwhile (rule 8): no answer either
                // way, so wait for it to end and read the history then.
                if (http == 0 && m_api && m_api->doorAuthHold()) {
                    checkUploadShare(body, token, referenceId, fileId, path, knownNewestId, gen, finish,
                                     status, slow, stopped, kShareHoldPollMs);
                    return;
                }
                qInfo().nospace() << "Upload: history check failed token=" << token << " http=" << http
                                  << " -- not sharing again (could duplicate)";
                finish(false, status);
                return;
            }
            const qint64 lastGiven = probe->rawHeader("X-Chat-Last-Given").toLongLong();
            const bool emptyHistory = http == 304 || (page.isEmpty() && lastGiven == 0);
            const bool found = talq::multifile::sharePostedInPage(page, referenceId, fileId, path,
                                                                  knownNewestId);
            const auto verdict = talq::sendretry::probeVerdict(found, emptyHistory, lastGiven,
                                                               knownNewestId);
            if (verdict == talq::sendretry::ProbeVerdict::Delivered) {
                qInfo().nospace() << "Upload: the share is already in the room token=" << token
                                  << " -- not sharing again";
                finish(true, 200);
                return;
            }
            if (verdict != talq::sendretry::ProbeVerdict::Absent || slow) {
                qInfo().nospace() << "Upload: the share is not provably absent token=" << token
                                  << " page=" << page.size() << " lastGiven=" << lastGiven
                                  << " -- not sharing again (could duplicate)";
                finish(false, status);
                return;
            }
            if (stopped) {
                // The failed share was no attempt (rule 8): the step starts again, so it still
                // has its one re-share after this POST.
                qInfo().nospace() << "Upload: the share is not in the room token=" << token
                                  << " -- sharing again (the 401 check had stopped it)";
                keepAlive();
                postUploadShare(body, token, referenceId, fileId, path, knownNewestId, gen, finish);
                return;
            }
            qInfo().nospace() << "Upload: the share is not in the room token=" << token
                              << " -- sharing once more";
            keepAlive();
            m_api->post("apps/files_sharing/api/v1/shares", body,
                [this, body, token, referenceId, fileId, path, knownNewestId, gen, finish]
                (bool again, const QJsonObject &, int againStatus) {
                // Stopped by a door's 401 check that opened meanwhile: it spent nothing either
                // (rule 8), so wait for the check to end and look again.
                if (!again && againStatus == 0 && gen == m_uploadGen && m_api && m_api->doorAuthHold()) {
                    checkUploadShare(body, token, referenceId, fileId, path, knownNewestId, gen, finish,
                                     againStatus, false, true, kShareHoldPollMs);
                    return;
                }
                finish(again, againStatus);
            });
        });
    });
}

// Chunked-upload state. Held alive only by the in-flight QNetworkReply callback;
// when the last reply completes the shared_ptr drops and the file handle closes
// — no self-referential std::function, so nothing leaks.
struct ChunkUploadState {
    QFile   file;
    qint64  size = 0;
    qint64  offset = 0;
    int     index = 0;
    qint64  chunkSize = 10LL * 1024 * 1024;   // 10 MB (Nextcloud allows 5 MB–5 GB)
    QString uploadFolder;                     // /remote.php/dav/uploads/<user>/<uuid>
    QString destUrl;                          // full URL of the final dav/files target
    QString fileName, token, tempCopy;
    FileShareMeta share;                      // caption, topic, reply, silent: fixed at Send
    quint64 gen = 0;                          // the upload this belongs to (MessageListModel::m_uploadGen)
};

void MessageListModel::uploadFileChunked(const QString &readPath, const QString &fileName,
                                         const QString &token, const FileShareMeta &share,
                                         const QString &tempCopy, quint64 gen)
{
    // Per-upload state shared across the async MKCOL → chunk PUTs → MOVE chain.
    auto st = std::make_shared<ChunkUploadState>();
    st->file.setFileName(readPath);
    if (!st->file.open(QIODevice::ReadOnly)) {
        const QString why = st->file.errorString();
        if (!tempCopy.isEmpty()) QFile::remove(tempCopy);
        forgetPendingUpload(gen);
        m_uploadProgress = -1; m_uploadFileName.clear(); emit uploadProgressChanged();
        // After the end-of-upload edge, like every other failure: a modal box raised before it
        // would hold the queue (and the watchdog, already running) behind it.
        reportUploadFailure(fileName, why, "Cannot open file for upload: " + why);
        return;
    }
    st->size = st->file.size();
    st->fileName = fileName; st->token = token; st->tempCopy = tempCopy;
    st->share = share;
    st->gen = gen;
    if (qEnvironmentVariableIsSet("TALQ_CHUNK_SIZE_BYTES"))
        st->chunkSize = qMax<qint64>(1, qEnvironmentVariable("TALQ_CHUNK_SIZE_BYTES").toLongLong());

    const QString uuid = QUuid::createUuid().toString(QUuid::Id128);  // 32 hex chars, no braces
    st->uploadFolder = "/remote.php/dav/uploads/" + m_api->davUser() + "/talq-" + uuid;
    st->destUrl = m_api->serverUrl()
                + "/remote.php/dav/files/" + m_api->davUser()
                + "/" + attachmentFolder() + "/" + fileName;

    qDebug() << "Chunked upload:" << fileName << "(" << st->size << "bytes, "
             << st->chunkSize << "B chunks) ->" << st->uploadFolder;

    // Ensure the destination parent (the attachment folder) exists, then MKCOL the upload
    // session folder, then start sending chunks. Each MKCOL accepts 201
    // (created) or 405 (already exists). Creating the folder defensively avoids the
    // 409-on-MOVE when a fresh account has never had it auto-created. The same
    // attachmentFolder() as the destination URL above: a hard-coded "Talk" here made a
    // folder the MOVE then did not go to. Only the last level is created; a nested folder
    // whose parent is missing fails here (409) as the MOVE would.
    const QString destParent = "/remote.php/dav/files/" + m_api->davUser() + "/" + attachmentFolder();
    auto *mkParent = m_api->davRequest("MKCOL", destParent);
    m_currentUploadReply = mkParent;
    connect(mkParent, &QNetworkReply::finished, this, [this, mkParent, st]() {
        mkParent->deleteLater();
        if (st->gen != m_uploadGen) { dropStaleChunkedUpload(st); return; }
        const int ps = ApiClient::httpStatusOf(mkParent);
        if (ps != 201 && ps != 405) {
            qWarning() << "Chunked upload: destination-parent MKCOL failed:" << ps;
            failChunkedUpload(st, tr("the server could not prepare the upload destination"), ps <= 0);
            return;
        }
        auto *mk = m_api->davRequest("MKCOL", st->uploadFolder);
        m_currentUploadReply = mk;
        connect(mk, &QNetworkReply::finished, this, [this, mk, st]() {
            mk->deleteLater();
            if (st->gen != m_uploadGen) { dropStaleChunkedUpload(st); return; }
            const int status = ApiClient::httpStatusOf(mk);
            if (status != 201 && status != 405) {
                qWarning() << "Chunked upload MKCOL failed:" << status << mk->errorString();
                failChunkedUpload(st, tr("the server could not start the upload"), status <= 0);
                return;
            }
            uploadNextChunk(st);   // keeps st alive only via the in-flight reply
        });
    });
}

void MessageListModel::dropStaleChunkedUpload(const std::shared_ptr<ChunkUploadState> &st)
{
    st->file.close();
    if (!st->tempCopy.isEmpty()) QFile::remove(st->tempCopy);
    forgetPendingUpload(st->gen);
}

void MessageListModel::failChunkedUpload(const std::shared_ptr<ChunkUploadState> &st,
                                         const QString &reason, bool noConnection)
{
    if (st->gen != m_uploadGen) { dropStaleChunkedUpload(st); return; }
    st->file.close();
    if (!st->tempCopy.isEmpty()) QFile::remove(st->tempCopy);
    // A voice note that failed before the share step would otherwise leave its name in the set
    // for the rest of the session (shareUploadedFile is what consumes it).
    forgetPendingUpload(st->gen);
    m_uploadProgress = -1; m_uploadFileName.clear(); emit uploadProgressChanged();
    reportUploadFailure(st->fileName, reason, QString(), noConnection);
}

void MessageListModel::uploadNextChunk(std::shared_ptr<ChunkUploadState> st)
{
    if (st->offset >= st->size) {
        // All chunks uploaded — MOVE .file to assemble at the destination. The
        // Destination/OC-Total-Length headers go ONLY on the MOVE: empirically
        // this Nextcloud rejects a Destination header on the chunk PUTs with
        // 404 (the v2 doc says to send it, but the deployed server does not).
        QMap<QByteArray, QByteArray> moveHeaders;
        moveHeaders["Destination"]     = st->destUrl.toUtf8();
        moveHeaders["OC-Total-Length"] = QByteArray::number(st->size);
        auto *mv = m_api->davRequest("MOVE", st->uploadFolder + "/.file",
                                     QByteArray(), moveHeaders);
        m_currentUploadReply = mv;
        // Assembling a multi-GB file on the server sends no progress: do not let the stall watchdog
        // judge it by the ordinary allowance.
        m_fileQueueWatchdog.start(kUploadAssembleMs);
        connect(mv, &QNetworkReply::finished, this, [this, st, mv]() {
            mv->deleteLater();
            if (st->gen != m_uploadGen) { dropStaleChunkedUpload(st); return; }
            const int status = ApiClient::httpStatusOf(mv);
            if (status != 201 && status != 204) {
                qWarning() << "Chunked upload MOVE failed:" << status << mv->errorString();
                failChunkedUpload(st, uploadRefusalReason(
                    status, tr("the server could not assemble the uploaded file")), status <= 0);
                return;
            }
            st->file.close();
            if (!st->tempCopy.isEmpty()) QFile::remove(st->tempCopy);
            m_uploadProgress = 1.0; emit uploadProgressChanged();
            shareUploadedFile(st->fileName, st->token, st->share, st->gen,
                              talq::multifile::davFileIdNumber(QString::fromUtf8(mv->rawHeader("OC-FileId"))));
        });
        return;
    }

    const qint64 thisLen = qMin(st->chunkSize, st->size - st->offset);
    st->file.seek(st->offset);
    const QByteArray chunk = st->file.read(thisLen);
    if (chunk.size() != thisLen) {
        failChunkedUpload(st, tr("it could not be read"));
        return;
    }
    ++st->index;
    const QString chunkName = QStringLiteral("%1").arg(st->index, 5, 10, QLatin1Char('0'));
    const qint64 base = st->offset;
    auto *put = m_api->davRequest("PUT", st->uploadFolder + "/" + chunkName, chunk);
    m_currentUploadReply = put;
    connect(put, &QNetworkReply::uploadProgress, this, [this, st, base](qint64 sent, qint64) {
        if (st->gen != m_uploadGen) return;    // given up on
        if (st->size > 0) {
            m_uploadProgress = static_cast<double>(base + sent) / st->size;
            emit uploadProgressChanged();
        }
    });
    connect(put, &QNetworkReply::finished, this, [this, st, put, thisLen]() {
        put->deleteLater();
        if (st->gen != m_uploadGen) { dropStaleChunkedUpload(st); return; }
        const int status = ApiClient::httpStatusOf(put);
        if (status != 201 && status != 204 && status != 200) {
            qWarning() << "Chunk PUT failed:" << status << put->errorString();
            failChunkedUpload(st, uploadRefusalReason(status, tr("an upload chunk failed")), status <= 0);
            return;
        }
        st->offset += thisLen;
        uploadNextChunk(st);
    });
}

void MessageListModel::onLastCommonReadChanged(int messageId)
{
    if (messageId <= m_lastCommonRead)
        return;

    int oldRead = m_lastCommonRead;
    m_lastCommonRead = messageId;

    // Keep the poller's request-side hint in sync. Without this the poller
    // would keep telling the server "I know value 0" and the server would
    // wake the long-poll on every read advance forever (cheap but noisy).
    m_poller->setLastKnownCommonRead(messageId);

    // Persist to cache
    if (m_cache && !m_token.isEmpty())
        m_cache->saveLastCommonRead(m_token, messageId);

    // Only emit dataChanged for messages that actually changed status
    int first = -1, last = -1;
    for (int i = 0; i < m_messages.size(); ++i) {
        int id = m_messages[i].id;
        if (id > oldRead && id <= messageId) {
            if (first < 0) first = i;
            last = i;
        }
    }
    if (first >= 0)
        emit dataChanged(index(first), index(last), {IsReadRole});
}

// ── Downloading an attachment ────────────────────────────────────────────
//
// Until 0.69.7 this issued GET /index.php/f/<id>/download, which is not a
// route Nextcloud has ever declared (apps/files/appinfo/routes.php declares
// only /f/{fileid} -> View#showFile). It returned 404 on every request, for
// every file, for every user, and the error branch then quietly opened
// /f/<id> in a browser -- so "Download" reliably produced the Nextcloud web
// UI and never a file. The silent hand-off is why it went unnoticed: it was
// byte-identical to the "Open in Nextcloud" menu entry sitting next to it, so
// the failure was indistinguishable from a different action succeeding.
//
// The route that works is the user's own WebDAV home. Talk resolves the file
// rich-object's `path` against the REQUESTING user's folder, so a file another
// participant uploaded is reachable at the recipient's own DAV path -- no
// share juggling, no owner lookup.
//
// `fileId` stays the key the callers pass, because it is the only durable one:
// `path` is a snapshot taken when the message was parsed and goes stale the
// moment anyone renames or moves the file, while the id is valid forever. So
// the path is looked up from the model here rather than threaded through the
// UI, and when it is missing or stale the id is resolved back to a live path
// over DAV SEARCH before giving up.
//
// Deliberately NOT used: the OCS direct-download API (POST
// apps/dav/api/v1/direct). It works, but it mints an unauthenticated, reusable
// URL valid for eight hours, and it is gated on link sharing being enabled
// server-wide -- a security posture change and an admin-toggleable dependency,
// in exchange for nothing this route does not already do.
// Send a recording as a voice message. The upload is the ordinary attachment
// path; the only difference is the messageType flag added at share time.
void MessageListModel::sendVoiceMessage(const QString &filePath, const QString &token, int threadId)
{
    // The room and topic come from the caller, NOT from what is open now: a recording belongs to
    // where it was started (VoiceRoomPolicy.h), and the user may be on Home (no room) by the time
    // it ends. The voice flag travels with the queued send and is noted under the upload's id
    // only when its transfer starts (startFileSend).
    if (token.isEmpty() || filePath.isEmpty() || !QFileInfo::exists(filePath))
        return;
    FileSend fs;
    fs.path = filePath;
    fs.voice = true;
    fs.owned = true;     // a recording is always a temp file TalQ made (MainWindow records into %TEMP%)
    fs.token = token;
    fs.share.threadId = threadId;
    enqueueFileSends({fs});
}

void MessageListModel::forgetPendingUpload(quint64 uploadId)
{
    m_voiceMessageFiles.remove(uploadId);
    m_tempUploadSources.remove(uploadId);
}

void MessageListModel::downloadFile(int fileId, const QString &fileName,
                                    bool openWhenDone)
{
    startFileFetch(fileId, fileName, openWhenDone, QString());
}

void MessageListModel::saveFileAs(int fileId, const QString &fileName,
                                  const QString &destPath)
{
    if (destPath.isEmpty()) return;
    startFileFetch(fileId, fileName, /*openWhenDone*/ false, destPath);
}

void MessageListModel::startFileFetch(int fileId, const QString &fileName,
                                      bool openWhenDone, const QString &destPath)
{
    if (fileId <= 0 || fileName.isEmpty()) {
        reportSaveFailed(destPath);
        return;
    }

    withDavPath(fileId,
        [this, fileId, fileName, openWhenDone, destPath](const QString &path) {
        if (path.isEmpty()) {
            reportSaveFailed(destPath);
            emit errorOccurred(tr("Could not locate \"%1\" on the server.").arg(fileName));
            return;
        }
        fetchDavFile(path, fileId, fileName, openWhenDone, destPath);
    });
}

// The voice-message player waits for its cache file and blocks every later click on that clip
// until the wait ends, so a fetch with a destination that ends without fileSavedAs must say so
// (it used to end silently and the clip did nothing until TalQ restarted). Sent before the modal
// error box, whose nested event loop would otherwise hold the waiter's state for as long as the
// box is up.
void MessageListModel::reportSaveFailed(const QString &destPath)
{
    if (!destPath.isEmpty())
        emit fileSaveFailed(destPath);
}

void MessageListModel::withDavPath(int fileId, std::function<void(const QString &)> done)
{
    // The path the message was parsed with, if this message is still loaded.
    QString davPath;
    for (const Message &m : m_messages) {
        if (m.fileId == fileId) {
            davPath = m.filePath;
            break;
        }
    }

    // A `path` that carries no directory component is the server's degraded
    // answer for a share it could not resolve into the viewer's home (see the
    // guest / allowInaccurate branches of SystemMessage.php). It is a display
    // name, not a location, so it must not be turned into a DAV URL.
    if (!davPath.contains(QLatin1Char('/')))
        davPath.clear();

    if (davPath.isEmpty()) {
        resolveDavPathById(fileId, std::move(done));
        return;
    }
    done(davPath);
}

void MessageListModel::findFile(int fileId, QObject *context,
                                std::function<void(const QString &)> done)
{
    const QPointer<QObject> ctx(context);
    withDavPath(fileId, [this, ctx, done](const QString &path) {
        if (!ctx) return;
        done(path.isEmpty() ? QString()
                            : QStringLiteral("/remote.php/dav/files/") + m_api->davUser()
                                  + QLatin1Char('/') + ApiClient::encodeDavPath(path));
    });
}

qint64 MessageListModel::fileSizeOf(int fileId) const
{
    for (const Message &m : m_messages)
        if (m.fileId == fileId) return m.fileSize;
    return 0;
}

void MessageListModel::fetchFileBytes(int fileId, qint64 maxBytes, QObject *context,
                                      std::function<void(const QByteArray &, const QString &)> done)
{
    if (fileId <= 0) {
        done({}, QStringLiteral("no file id"));
        return;
    }
    const QPointer<QObject> ctx(context);
    withDavPath(fileId, [this, ctx, maxBytes, done](const QString &path) {
        if (!ctx) return;
        if (path.isEmpty()) {
            done({}, QStringLiteral("not found on the server"));
            return;
        }
        const QString url = QStringLiteral("/remote.php/dav/files/") + m_api->davUser()
                            + QLatin1Char('/') + ApiClient::encodeDavPath(path);
        // Inactivity, not a total cap: a large original crawling over a slow
        // link keeps going, a black-holed one fails into the caller's fallback
        // instead of hanging there for good.
        QNetworkReply *reply = m_api->getAbsoluteUrl(url, 30'000);
        ApiClient::bindReplyLifetime(reply, ctx.data());

        // Counted as it streams, so an oversized file is dropped at the cap
        // rather than buffered whole first.
        auto body = std::make_shared<QByteArray>();
        auto overCap = std::make_shared<bool>(false);
        connect(reply, &QNetworkReply::readyRead, ctx.data(), [reply, body, overCap, maxBytes]() {
            if (*overCap) return;
            body->append(reply->readAll());
            if (body->size() > maxBytes) {
                *overCap = true;
                body->clear();
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::finished, ctx.data(), [reply, body, overCap, maxBytes, done]() {
            if (*overCap) {
                done({}, QStringLiteral("larger than %1 bytes").arg(maxBytes));
                return;
            }
            if (reply->error() != QNetworkReply::NoError) {
                done({}, reply->errorString());
                return;
            }
            body->append(reply->readAll());   // whatever readyRead did not take
            if (body->size() > maxBytes) {
                done({}, QStringLiteral("larger than %1 bytes").arg(maxBytes));
                return;
            }
            done(*body, QString());
        });
    });
}

// Resolve a fileId back to a path in the current user's DAV home. Nextcloud
// exposes no /f/<id> alias over DAV and its REPORT filter only understands
// system tags, but the SEARCH backend declares oc:fileid as a searchable
// property -- so one authenticated round trip recovers the live href.
void MessageListModel::resolveDavPathById(int fileId,
                                          std::function<void(const QString &)> done)
{
    const QString body = QStringLiteral(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<d:searchrequest xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\">"
        "<d:basicsearch>"
        "<d:select><d:prop><oc:fileid/></d:prop></d:select>"
        "<d:from><d:scope><d:href>/files/%1</d:href><d:depth>infinity</d:depth></d:scope></d:from>"
        "<d:where><d:eq><d:prop><oc:fileid/></d:prop><d:literal>%2</d:literal></d:eq></d:where>"
        "<d:limit><d:nresults>1</d:nresults></d:limit>"
        "</d:basicsearch></d:searchrequest>")
        .arg(m_api->davUser(), QString::number(fileId));

    auto *reply = m_api->davRequest("SEARCH", QStringLiteral("/remote.php/dav/"),
                                    body.toUtf8(),
                                    {{"Content-Type", "text/xml; charset=utf-8"}});

    connect(reply, &QNetworkReply::finished, this, [this, reply, done]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            qWarning() << "DAV SEARCH by fileid failed:" << reply->errorString();
            done(QString());
            return;
        }

        // The response href is already percent-encoded and prefixed with the
        // DAV root; hand back the portion below the user's home so the caller
        // can treat it exactly like a `path` from a message.
        const QString xml = QString::fromUtf8(reply->readAll());
        const QString prefix = QStringLiteral("/remote.php/dav/files/")
                               + m_api->davUser() + QLatin1Char('/');
        const int at = xml.indexOf(prefix);
        if (at < 0) {
            done(QString());
            return;
        }
        const int end = xml.indexOf(QLatin1Char('<'), at);
        if (end < 0) {
            done(QString());
            return;
        }
        done(QUrl::fromPercentEncoding(
            xml.mid(at + prefix.size(), end - at - prefix.size()).toUtf8()));
    });
}

void MessageListModel::fetchDavFile(const QString &davPath, int fileId,
                                    const QString &fileName, bool openWhenDone,
                                    const QString &destPath)
{
    const QString url = QStringLiteral("/remote.php/dav/files/") + m_api->davUser()
                        + QLatin1Char('/') + ApiClient::encodeDavPath(davPath);
    auto *reply = m_api->getAbsoluteUrl(url);
    // A download in flight holds a planned return to the server's own address
    // (#185, spec 5.5: hasDownloadsInFlight). Every way out of here deletes the reply.
    // Both edges are signalled: the gate is read at the start too, else its end
    // would look like no change.
    ++m_downloadsInFlight;
    emit downloadsInFlightChanged();
    connect(reply, &QObject::destroyed, this, [this]() {
        --m_downloadsInFlight;
        emit downloadsInFlightChanged();
    });

    // Choose the destination BEFORE the bytes arrive and stream into it. The
    // previous implementation buffered the whole reply with readAll(), which
    // holds an entire video in memory to write it straight back out.
    //
    // An explicit destPath is a place the user just picked in a save dialog
    // (or the audio cache's own name), so it is written as given -- they have
    // already answered the overwrite question. Only the implicit Downloads
    // destination gets de-duplicated: Downloads/<name>, with " (1)", " (2)" …
    // appended rather than overwriting, the name cleaned of what NTFS reads as
    // something else (LocalFileName.h), and the file CREATED by that pick, so
    // one another program makes in between is never truncated.
    QString savePath;
    QFile *out = nullptr;
    if (destPath.isEmpty()) {
        const QString dir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        if (dir.isEmpty() || !QDir().mkpath(dir)) {
            reply->abort();
            reply->deleteLater();
            emit errorOccurred(tr("Cannot write to the Downloads folder."));
            return;
        }
        out = talq::createUniqueFile(dir, talq::safeDownloadName(fileName), &savePath).release();
    } else {
        savePath = destPath;
        out = new QFile(savePath);
        if (!out->open(QIODevice::WriteOnly)) {
            delete out;
            out = nullptr;
        }
    }
    if (!out) {
        reply->abort();
        reply->deleteLater();
        reportSaveFailed(destPath);
        emit errorOccurred(tr("Cannot save \"%1\".").arg(QFileInfo(savePath).fileName()));
        return;
    }

    connect(reply, &QNetworkReply::readyRead, out, [reply, out]() {
        out->write(reply->readAll());
    });

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, out, savePath, fileId, fileName, openWhenDone, destPath]() {
        reply->deleteLater();
        const bool ok = reply->error() == QNetworkReply::NoError;
        if (ok)
            out->write(reply->readAll());   // whatever readyRead did not take
        out->close();
        const qint64 written = out->size();
        delete out;

        if (!ok || written <= 0) {
            // A half-written file is worse than none: it looks like a download
            // that worked until you open it.
            QFile::remove(savePath);
            qWarning() << "File download failed:" << reply->errorString()
                       << "id" << fileId;
            // NO silent browser hand-off. That branch is what hid the broken
            // route for the whole life of this feature, and it is exactly the
            // "Open in Nextcloud" action the user can already choose
            // deliberately. Say what went wrong instead.
            reportSaveFailed(destPath);
            emit errorOccurred(tr("Could not download \"%1\".").arg(fileName));
            return;
        }

        qDebug() << "File downloaded to:" << savePath << written << "bytes";

        // Mark-of-the-Web BEFORE anything is told the file exists, and before
        // it is opened: without it Windows runs a received program with no
        // "from the internet" warning (DownloadMark.h). Off the GUI thread,
        // because the check behind it can take seconds. A failure to mark
        // keeps the file; only a file Windows refused, the antivirus flagged
        // or the check removed is not used.
        // reply->url() is the address the bytes really came from, which may be one of
        // the organisation's doors (#185); the Mark-of-the-Web names the server.
        talq::markDownloadedFileAsync(savePath, m_api->canonicalUrl(reply->url()), this,
            [this, savePath, fileName, openWhenDone, destPath](talq::DownloadMarkOutcome mark) {
            if (mark == talq::DownloadMarkOutcome::Blocked) {
                reportSaveFailed(destPath);
                emit errorOccurred(tr("Windows security settings blocked \"%1\", so it was not saved.")
                                       .arg(fileName));
                return;
            }
            if (mark == talq::DownloadMarkOutcome::VirusFound) {
                reportSaveFailed(destPath);
                emit errorOccurred(tr("Your antivirus flagged \"%1\", so it was not saved.")
                                       .arg(fileName));
                return;
            }
            if (!talq::downloadUsable(mark)) {
                reportSaveFailed(destPath);
                emit errorOccurred(tr("\"%1\" was removed by a security check (Windows or your "
                                      "antivirus), so it was not saved.").arg(fileName));
                return;
            }
            if (!destPath.isEmpty()) {
                // The user chose this location. Announcing it back to them would
                // be telling them something they just typed.
                emit fileSavedAs(savePath);
                return;
            }
            emit fileDownloaded(savePath, openWhenDone);
            if (openWhenDone)
                QDesktopServices::openUrl(QUrl::fromLocalFile(savePath));
        });
    });
}

// A forward of text goes through the target room's send outbox, like a composer send: a
// referenceId, kept on disk, a history check in THAT room before any second POST, bounded
// attempts, and a failed bubble with Retry / Discard there. It goes to General (no topic, no reply).
void MessageListModel::sendMessageToToken(const QString &targetToken, const QString &text)
{
    if (targetToken.isEmpty() || text.trimmed().isEmpty()) return;
    queueTextForRoom(targetToken, text, 0, false, 0, true);
}

void MessageListModel::sendSticker(const QString &key, int replyToId)
{
    const auto *s = talq::stickers::Store::instance().find(key);
    if (!s || m_token.isEmpty()) return;
    // The emoji as it is, with no bot's name in front: TalQ draws the picture only for exactly this text.
    queueTextForRoom(m_token, s->emoji, replyToId, false, m_threadId, false, talq::stickers::makeReference(key));
}

void MessageListModel::forwardSticker(const QString &targetToken, const QString &key)
{
    const auto *s = talq::stickers::Store::instance().find(key);
    if (!s || targetToken.isEmpty()) return;
    queueTextForRoom(targetToken, s->emoji, 0, false, 0, true, talq::stickers::makeReference(key));
}

void MessageListModel::setConversationListModel(ConversationListModel *c)
{
    if (c == m_conversations)
        return;
    if (m_conversations)
        disconnect(m_conversations, &ConversationListModel::countChanged, this, nullptr);
    m_conversations = c;
    if (!c)
        return;
    // countChanged follows every SUCCESSFUL list refresh, after the list was
    // replaced, so the room's lastMessage read here is the fresh one. This is
    // the trigger when the list learns of a reaction after the poll delivered it.
    connect(c, &ConversationListModel::countChanged, this, [this]() {
        if (!m_token.isEmpty())
            markHiddenRowsRead();
        // A put-back of the read marker still due in any room is tried again with the fresh list.
        retryPendingReadHolds();
    });
}

int MessageListModel::roomLastMessageId() const
{
    Conversation room;
    if (m_token.isEmpty() || !m_conversations
        || !m_conversations->conversationForToken(m_token, &room))
        return 0;
    return room.lastMessageId;
}

void MessageListModel::markAsRead()
{
    markAsReadImpl(false);
}

void MessageListModel::markAsReadImpl(bool onlyHiddenRows, bool keepDivider)
{
    if (m_token.isEmpty()) return;
    // On its way to a topic (Subscribed topics): General is only passing through.
    if (m_threadId <= 0 && !m_readsSuspendedFor.isEmpty() && m_readsSuspendedFor == m_token)
        return;

    // Read marker only advances while TalQ is the FOREGROUND/active app —
    // opening a room (or having one open in the background) must NOT mark its
    // messages read; the user hasn't actually seen them. Query the LIVE app
    // state, never a cached flag: on Windows a cached "is active" bool could
    // stick false after a tray-restore / notification focus-steal / restart and
    // then never mark anything read again (the 0.50.2 regression). markAsRead
    // is re-invoked on focus-return (applicationStateChanged) and on every new
    // message, so a live query self-corrects.
    if (QGuiApplication::applicationState() != Qt::ApplicationActive) return;

    // Find the newest message ID (index 0 in newest-first order)
    int lastId = 0;
    for (int i = 0; i < m_messages.size(); ++i) {
        if (m_messages[i].id > 0) {
            lastId = m_messages[i].id;
            break;
        }
    }

    if (lastId <= 0) return;

    // Forward-only read marker (H1, ChatSyncLogic.h). The /read endpoint stores
    // exactly the value we POST — it does NOT forward-clamp (that is precisely
    // how markAsUnread() below moves the marker backward). So if this device is
    // behind the per-user read marker — stale cache, a dropped refreshLatest
    // (generation race), another device that read further, or a topic/thread
    // filter making `lastId` the newest THREAD message rather than the room's
    // true newest — POSTing `lastId` would drag the server marker BACKWARD and
    // the next /room refresh would re-inflate the server-authoritative unread
    // badge and re-seed the "New messages" divider above already-read messages
    // (bugs 2/5/6). Only POST when it strictly advances the known marker.
    const int knownServerRead = m_conversations
        ? m_conversations->lastReadMessageForToken(m_token) : 0;
    if (onlyHiddenRows && !talq::hiddenRowsReadAllowed(lastId, knownServerRead))
        return;

    // H9 (ChatSyncLogic.h): the room has ONE read marker, but a topic view shows one topic and
    // the General view leaves the topics out. Posting this view's newest id passed unread
    // messages in every other view, so here the marker moves only as far as syncReadMarker
    // finds everything seen. A room without topics keeps the path below.
    if (isTopicView() && m_threadsModel && m_conversations) {
        const int viewBucket = m_threadId > 0 ? m_threadId : 0;
        // What this view shows is seen: the next run raises the view's seen point over what the
        // view has loaded, never over a message it has not (the General view's first page is the
        // room's newest page filtered here, so older General messages after the marker may not
        // be loaded yet), and moves the divider below it. Not for the triggers that bring nothing
        // new to the screen: they must not undo a "Mark as unread" (lowerSeen).
        if (!onlyHiddenRows) {
            m_readSyncSeenView = true;
            if (!keepDivider)
                m_readSyncMoveDivider = true;
            m_readSyncDismiss = true;
        }
        // Nothing can lie after the marker: no request for it. The poll cursor counts too, since
        // the poll also brings what this view leaves out.
        Conversation room;
        const bool haveRoom = m_conversations->conversationForToken(m_token, &room);
        const int pollSeen = (m_poller->isPolling() && m_poller->currentToken() == m_token)
            ? m_poller->lastKnownMessageId() : 0;
        const int newestKnown = qMax(lastId, qMax(haveRoom ? room.lastMessageId : 0, pollSeen));
        const auto hs = m_readSyncs.constFind(m_token);
        const bool holdDue = hs != m_readSyncs.cend() && hs->holdFloor > 0;
        // Not by the list's marker alone while an own post is out: it may be the server's move to
        // that post, with a put-back still to come, and this view's seen point would pass what it
        // has not loaded (readFloorFor).
        if (!holdDue && haveRoom && readFloorFor(m_token) >= newestKnown) {
            // Everything this view shows is read on the server: it is seen, with no window.
            if (!onlyHiddenRows) {
                m_threadsModel->noteSeen(m_token, viewBucket, lastId);
                if (!keepDivider && lastId > m_unreadBoundary) {
                    m_unreadBoundary = lastId;
                    emit unreadBoundaryChanged();
                }
                m_readSyncSeenView = false;
                m_readSyncMoveDivider = false;
            }
            // The read on open that this path replaced cleared the room's chat notifications
            // (mentions, replies, reactions, all messages in a room set so). With no read
            // request to carry that, one request does it alone.
            if (m_readSyncDismiss) {
                m_readSyncDismiss = false;
                // Up to the marker, not "all": a message may have come that is not known here yet.
                dismissSeenNotifications(m_token, newestKnown);
            }
            return;
        }
        syncReadMarker(m_token);
        return;
    }

    // H8 (ChatSyncLogic.h): in a one-to-one room Talk makes a reaction the
    // room's lastMessage and counts it as unread, but it is never a row here, so
    // the newest visible id leaves the room at "1 unread" while it is open. Move
    // past the visible messages to the room's last entry only when it is not a
    // readable message, the view is the whole room, and the live poll of THIS
    // room has already delivered up to it (a stopped poller keeps its old token
    // and cursor, and a starting one is seeded from the view, so neither counts).
    const int pollSeenUpTo = (m_poller->isPolling() && m_poller->currentToken() == m_token)
        ? m_poller->lastKnownMessageId() : 0;
    Conversation room;
    if (m_conversations && m_conversations->conversationForToken(m_token, &room))
        lastId = talq::readMarkerTarget(lastId, room.lastMessageId, room.lastMessageReadable,
                                        m_threadId > 0 || m_hideThreadMessages, pollSeenUpTo);

    if (!talq::shouldPostReadMarker(lastId, knownServerRead))
        return;

    QString token = m_token;

    // POST /apps/spreed/api/v1/chat/{token}/read
    QJsonObject body;
    body["lastReadMessage"] = lastId;
    m_api->post("apps/spreed/api/v1/chat/" + token + "/read", body,
        [this, token, lastId](bool ok, const QJsonObject &data, int) {
            if (!ok || !m_conversations) return;
            // Mirror the server-side state into our cache: the room as the
            // server answered it (marker and unread numbers). Without this the
            // ConversationListModel would still think this room had old
            // unread messages until the next 30 s auto-refresh — and a
            // chat switch in that window would re-show the divider.
            m_conversations->applyReadAnswer(token, data, lastId);
            // Advance the local "New messages" divider anchor on this confirmed
            // read so the separator moves below the messages we just read
            // WITHIN the session — not only after navigating away and back
            // (bug 6). Forward-only, mirroring markReadAt's own guard.
            if (lastId > m_unreadBoundary) {
                m_unreadBoundary = lastId;
                emit unreadBoundaryChanged();
            }
        });
}

void MessageListModel::setThreadListModel(ThreadListModel *t)
{
    m_threadsModel = t;
    if (!t) return;
    // The topic list is read from the server: a topic it holds whose root is a row
    // held here as in no topic (the notice was missed) is filed too.
    connect(t, &ThreadListModel::topicsListed, this,
            [this](const QString &token, const QHash<int, QString> &titles) {
        if (token != m_token)
            return;
        QHash<int, TopicMade> topics;
        for (auto it = titles.cbegin(); it != titles.cend(); ++it)
            topics.insert(it.key(), TopicMade{it.value(), {}});
        refileTopicRoots(topics);
    });
    // Its seeds and caps of seen points stand no higher than a post's floor (readFloorFor).
    QPointer<MessageListModel> self(this);
    t->setReadFloorSource([self](const QString &token) { return self ? self->readFloorFor(token) : 0; });
}

void MessageListModel::placeDividerForView()
{
    if (m_token.isEmpty() || !(m_threadId > 0 || m_hideThreadMessages)
        || !m_threadsModel || !m_conversations)
        return;
    int seenHere = talq::seenIn(m_threadsModel->seenFloors(m_token), m_threadId > 0 ? m_threadId : 0);
    if (seenHere == INT_MAX)
        seenHere = 0;   // no seen point of its own (silenced topics have had one since 2026-12-06)
    const int boundary = qMax(m_conversations->lastReadMessageForToken(m_token), seenHere);
    if (boundary != m_unreadBoundary) {
        m_unreadBoundary = boundary;
        emit unreadBoundaryChanged();
    }
}

void MessageListModel::syncReadMarker(const QString &token)
{
    if (token.isEmpty() || !m_conversations || !m_threadsModel) return;
    Conversation room;
    if (!m_conversations->conversationForToken(token, &room))
        return;   // not in the room list (yet): its marker is not known; a put-back waits for it
    ReadSync &s = m_readSyncs[token];
    if (s.busy) {
        s.again = true;   // run again once the current run is over
        return;
    }
    const bool hold = s.holdFloor > 0;
    // Only the open room in a topic or General view reads forward: a room that is not open has
    // nothing on screen. Any room carries out a put-back after our own post.
    const bool open = token == m_token && isTopicView();
    if (!hold && !open) return;
    if (hold)
        s.lastAttemptMs = QDateTime::currentMSecsSinceEpoch();

    ReadRun run;
    run.token = token;
    run.hold = hold;
    // A forward run starts no higher than below an own post still out: the list's marker may be
    // that post's own move, with its put-back still to come (readFloorFor).
    run.floorId = qMax(0, hold ? s.holdFloor : readFloorFor(token));
    run.holdSeq = s.holdSeq;
    const bool inFront = QGuiApplication::applicationState() == Qt::ApplicationActive;
    if (open) {
        run.viewBucket = m_threadId > 0 ? m_threadId : 0;
        run.viewThreadId = m_threadId;
        run.viewHide = m_hideThreadMessages;
        run.viewRows = int(m_messages.size());
        run.viewNewest = newestRealId();
        run.seenView = inFront && m_readSyncSeenView;
        run.moveDivider = m_readSyncMoveDivider;
    }
    // A visible read since the last run, with TalQ in front: the notifications of what this view
    // shows go (mentions, replies, and every message in a room set to all messages). A POST /read
    // dismisses them only when it sets the marker to the room's last message, and a held marker
    // stops short of it, so a mention read here would stay in the notification list and on other
    // devices. One by one: the server's own way (markNotificationsAsRead) clears all of the room's
    // at once, also of a topic nobody has looked at, and the phone then never told of it.
    const bool dismiss = open && inFront && m_readSyncDismiss;

    // Request volume: a forward run that could only find what the last one found is not sent.
    // That one posted nothing from this same floor, and nothing it judged has changed (the seen
    // points, the view's rows); either it stopped below a message of another view, which nothing
    // newer can move, or it reached the room's end and nothing newer is known.
    // The cap is judged against the list's marker, which the floor is unless an own post is out.
    if (!hold && s.lastValid && s.lastFloor == run.floorId && s.lastCap <= room.lastReadMessage
        && s.lastViewBucket == run.viewBucket && s.lastViewRows == run.viewRows
        && s.lastViewNewest == run.viewNewest) {
        const talq::SeenFloors seenNow = m_threadsModel->seenFloors(token);
        const int pollSeen = (m_poller->isPolling() && m_poller->currentToken() == token)
            ? m_poller->lastKnownMessageId() : 0;
        const int newestKnown = qMax(run.viewNewest, qMax(room.lastMessageId, pollSeen));
        const bool unchanged = s.lastSeen == seenNow
            && (s.lastBlockedBucket >= 0 ? s.lastBlockedBucket != run.viewBucket
                                         : (!s.lastFull && newestKnown <= s.lastEnd));
        if (unchanged) {
            m_readSyncSeenView = false;
            m_readSyncMoveDivider = false;
            // The view's seen point is where the last run left it: the divider may follow it.
            const int top = talq::seenIn(seenNow, run.viewBucket);
            if (run.moveDivider && top != INT_MAX && top > m_unreadBoundary) {
                m_unreadBoundary = top;
                emit unreadBoundaryChanged();
            }
            if (dismiss) {
                m_readSyncDismiss = false;
                dismissSeenNotifications(token);
            }
            return;
        }
    }

    s.busy = true;
    s.again = false;
    s.lastValid = false;
    run.seq = ++s.seq;
    if (open) {
        m_readSyncSeenView = false;
        m_readSyncMoveDivider = false;
        if (dismiss) {
            m_readSyncDismiss = false;
            dismissSeenNotifications(token);
        }
    }

    requestReadPage(run, run.floorId);
}

void MessageListModel::requestReadPage(const ReadRun &run, int from)
{
    // The room's messages after `from`, oldest first: at once (timeout 0), and without
    // moving the marker or touching the user's status. No threadId: every view counts.
    QUrlQuery params;
    params.addQueryItem("lookIntoFuture", "1");
    params.addQueryItem("lastKnownMessageId", QString::number(from));
    params.addQueryItem("limit", QString::number(kChatPageLimit));
    params.addQueryItem("timeout", "0");
    params.addQueryItem("includeLastKnown", "0");
    params.addQueryItem("setReadMarker", "0");
    params.addQueryItem("markNotificationsAsRead", "0");
    params.addQueryItem("noStatusUpdate", "1");
    QNetworkReply *reply = m_api->getRaw("apps/spreed/api/v1/chat/" + run.token, params);
    connect(reply, &QNetworkReply::finished, this, [this, reply, run]() { onReadWindow(reply, run); });
}

bool MessageListModel::runViewStillOpen(const ReadRun &run) const
{
    return run.viewBucket >= 0 && run.token == m_token && isTopicView()
        && m_threadId == run.viewThreadId && m_hideThreadMessages == run.viewHide;
}

void MessageListModel::onReadWindow(QNetworkReply *reply, ReadRun run)
{
    reply->deleteLater();
    {
        const auto it = m_readSyncs.constFind(run.token);
        if (it == m_readSyncs.cend() || it->seq != run.seq)
            return;   // superseded: "Mark as unread" moved the marker since (it ends the run)
    }

    // 304 means nothing after the floor. Anything that is not a clean answer posts nothing;
    // the next trigger tries again (a put-back: its retry).
    const int httpStatus = ApiClient::httpStatusOf(reply);   // 0 for a door's unconfirmed 401 (#185)
    QJsonArray page;
    bool answered = false;
    if (reply->error() == QNetworkReply::NoError) {
        if (httpStatus == 304) {
            answered = true;
        } else {
            const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
            const QJsonObject ocs = doc.object().value(QStringLiteral("ocs")).toObject();
            if (!doc.isNull() && ocs.value(QStringLiteral("data")).isArray()) {
                page = ocs.value(QStringLiteral("data")).toArray();
                answered = true;
            }
        }
    }
    if (!answered) { readRunFailed(run); return; }
    // Another post of ours since this window was asked for: decide on a fresh window.
    if (run.hold) {
        auto it = m_readSyncs.find(run.token);
        if (it != m_readSyncs.end() && it->holdSeq != run.holdSeq) {
            it->again = true;
            finishReadSync(run.token, false);
            return;
        }
    }

    Conversation room;
    const bool haveRoom = m_conversations && m_conversations->conversationForToken(run.token, &room);
    // Ours: the room's own actor is this user, as the room list judges it (Conversation.cpp).
    const QString me = (haveRoom && !room.actorId.isEmpty()) ? room.actorId : m_api->davUser();
    const int pageFloor = run.entries.empty() ? run.floorId : run.entries.back().id;
    std::vector<talq::ReadEntry> after;
    after.reserve(size_t(page.size()));
    for (const QJsonValue &v : page) {
        const QJsonObject o = v.toObject();
        talq::ReadEntry e;
        e.id = o.value(QStringLiteral("id")).toInt();
        if (e.id <= pageFloor) continue;
        // The topic, by Message::fromJson's rule: threadId comes on every message, and only
        // isThread says the message is in a topic.
        e.bucket = o.value(QStringLiteral("isThread")).toBool()
            ? o.value(QStringLiteral("threadId")).toInt() : 0;
        if (e.bucket > 0 && !run.titles.contains(e.bucket))
            run.titles.insert(e.bucket, o.value(QStringLiteral("threadTitle")).toString());
        const bool own = o.value(QStringLiteral("actorType")).toString() == QLatin1String("users")
            && o.value(QStringLiteral("actorId")).toString() == me;
        const std::string type = o.value(QStringLiteral("messageType")).toString().toStdString();
        const std::string sys = o.value(QStringLiteral("systemMessage")).toString().toStdString();
        e.counts = talq::lastEntryIsReadable(type, sys, own);
        // The server counts our own messages after the marker as unread too.
        e.ownPost = own && talq::lastEntryIsReadable(type, sys, false);
        if (e.counts) {
            // A mention of the user, @all, a group, or a reply to one of ours: what can set the
            // room's unread-mention flag. Any doubt counts as one (the flag then stays).
            const QJsonObject parent = o.value(QStringLiteral("parent")).toObject();
            e.mention = talq::toastgate::mentionsUser(
                            o.value(QStringLiteral("messageParameters")).toObject(), me)
                || (parent.value(QStringLiteral("actorType")).toString() == QLatin1String("users")
                    && parent.value(QStringLiteral("actorId")).toString() == me);
        }
        after.push_back(e);
    }
    std::sort(after.begin(), after.end(),
              [](const talq::ReadEntry &a, const talq::ReadEntry &b) { return a.id < b.id; });
    // Rows the server keeps from this user (expired ones, replies meant for someone else)
    // leave a full window short. X-Chat-Last-Given still names the last row it covered: it
    // goes in as a row that does not count, so the cap may pass it and the next window
    // starts after it.
    const int lastGiven = reply->rawHeader("X-Chat-Last-Given").toInt();
    const bool cutShort = lastGiven > (after.empty() ? pageFloor : after.back().id);
    if (cutShort) {
        talq::ReadEntry tail;
        tail.id = lastGiven;
        after.push_back(tail);
    }
    // The window may not reach the room's end.
    const bool full = page.size() >= kChatPageLimit || cutShort;
    run.entries.insert(run.entries.end(), after.begin(), after.end());
    after.swap(run.entries);
    ++run.pages;
    if (m_threadsModel
        && talq::readNeedsNextPage(after, run.floorId, m_threadsModel->seenFloors(run.token), full, run.pages)) {
        after.swap(run.entries);
        requestReadPage(run, run.entries.back().id);
        return;
    }

    // The open view: what it has loaded is seen now (H9), never what it has not. Its seen point
    // goes over its own entries in this window while each one is loaded in the view, and the
    // divider goes below that.
    const bool viewOpen = runViewStillOpen(run);
    if (viewOpen && run.seenView && m_threadsModel
        && QGuiApplication::applicationState() == Qt::ApplicationActive) {
        const int was = talq::seenIn(m_threadsModel->seenFloors(run.token), run.viewBucket);
        int top = was;
        if (was != INT_MAX) {
            // The rows really in the view now. Not m_messageIds: it can hold ids that are not in
            // the list (see refreshLatest), and such an id would count as shown.
            QSet<int> loaded;
            loaded.reserve(int(m_messages.size()));
            for (const Message &m : m_messages) {
                if (m.id > 0)
                    loaded.insert(m.id);
            }
            top = talq::seenTopInView(after, run.viewBucket, was,
                                      [&loaded](int id) { return loaded.contains(id); });
            if (top > was)
                m_threadsModel->noteSeen(run.token, run.viewBucket, top);
        } else {
            top = newestRealId();   // a silenced topic has no seen point: the divider follows the view
        }
        if (run.moveDivider && top > m_unreadBoundary) {
            m_unreadBoundary = top;
            emit unreadBoundaryChanged();
        }
    }

    const talq::SeenFloors seen = m_threadsModel ? m_threadsModel->seenFloors(run.token)
                                                 : talq::SeenFloors();
    const int capEnd = talq::readCap(after, run.floorId, seen);
    // A full window read to its end: there may be more after it.
    const bool more = full && !after.empty() && capEnd == after.back().id;
    const int windowEnd = after.empty() ? run.floorId : after.back().id;
    // The message the cap stopped below (none when it reached the window's end).
    int blockerId = 0, blockerBucket = -1;
    for (const talq::ReadEntry &e : after) {
        if (e.id > capEnd) {
            blockerId = e.id;
            blockerBucket = e.bucket;
            break;
        }
    }
    // It is in a topic the bar does not show (the server lists only the most recently active
    // topics): put it in the bar, or nothing here could ever read it.
    if (blockerBucket > 0 && run.token == m_token && m_threadsModel) {
        m_threadsModel->ensureTopicListed(run.token, blockerBucket, blockerId, run.titles.value(blockerBucket));
    }

    auto sit = m_readSyncs.find(run.token);
    if (sit == m_readSyncs.end()) return;
    int target = 0;
    if (run.hold) {
        if (more) {
            // Nothing unseen in this window: look at the next one before deciding.
            sit->holdFloor = capEnd;
            if (viewOpen) {
                m_readSyncSeenView = m_readSyncSeenView || run.seenView;
                m_readSyncMoveDivider = m_readSyncMoveDivider || run.moveDivider;
            }
            finishReadSync(run.token, true);
            return;
        }
        if (full && !after.empty() && capEnd < after.back().id) {
            // The window stops at a message not seen here, and more may follow before our
            // post, unseen ones in another view among them. Back below it rather than leave
            // those read.
            target = capEnd;
        } else {
            // H10: back below anything unseen in another view, or leave the server's move.
            // This may move the marker back, so H1 does not gate it.
            target = talq::heldMarkerAfterOwnPost(after, run.floorId, sit->holdBucket, seen);
        }
        if (target <= 0) {
            // Nothing unseen in another view: the server's move to our post stands.
            clearReadHold(run.token, run.holdSeq);
            if (haveRoom)
                noteUnreadHere(run.token, after, run.floorId, room.lastReadMessage, windowEnd);
            finishReadSync(run.token, false);
            return;
        }
    } else {
        const int known = haveRoom ? room.lastReadMessage : 0;
        if (!talq::shouldPostReadMarker(capEnd, known)) {
            // Nothing to move. Remember this window (the next run that could only find the same
            // is not sent), and what the room's number should say.
            sit->lastValid = true;
            sit->lastFloor = run.floorId;
            sit->lastCap = capEnd;
            sit->lastEnd = windowEnd;
            sit->lastFull = full;
            sit->lastBlockedBucket = blockerBucket;
            sit->lastViewBucket = run.viewBucket;
            sit->lastViewRows = run.viewRows;
            sit->lastViewNewest = run.viewNewest;
            sit->lastSeen = seen;
            noteUnreadHere(run.token, after, run.floorId, known, windowEnd);
            finishReadSync(run.token, false);
            return;
        }
        target = capEnd;   // H1: forward only
    }
    // The next window, after this POST, goes on with what this run was asked for.
    if (more && viewOpen) {
        m_readSyncSeenView = m_readSyncSeenView || run.seenView;
        m_readSyncMoveDivider = m_readSyncMoveDivider || run.moveDivider;
    }
    confirmAndPostRead(run, target, more, after, windowEnd);
}

void MessageListModel::confirmAndPostRead(const ReadRun &run, int target, bool more,
                                          const std::vector<talq::ReadEntry> &after, int windowEnd)
{
    // The server's marker now. The room list's can be 30 s old: another device may have moved it
    // back since (its own put-back, a "Mark as unread"), and a forward POST from that stale floor
    // would pass messages this window never judged; or it may have read further, and a POST below
    // that would make what it read unread again.
    m_api->get(QStringLiteral("apps/spreed/api/v4/room/") + run.token,
        [this, run, target, more, after, windowEnd](bool ok, const QJsonObject &fresh, int) {
        {
            const auto it = m_readSyncs.constFind(run.token);
            if (it == m_readSyncs.cend() || it->seq != run.seq) return;
        }
        if (!ok || !fresh.contains(QStringLiteral("lastReadMessage"))) {
            readRunFailed(run);
            return;
        }
        const int now = fresh.value(QStringLiteral("lastReadMessage")).toInt();
        // The room as the server has it now, for the list too.
        if (m_conversations)
            m_conversations->applyReadAnswer(run.token, fresh, now);
        auto sit = m_readSyncs.find(run.token);
        if (sit == m_readSyncs.end() || sit->seq != run.seq) return;
        if (run.hold) {
            // Read on past our post on another device (that read stands), or the marker is
            // already at or below where it would go back to: nothing to put back. Not the first
            // while another post of ours is still out: the marker past ours may be its move.
            if ((sit->holdPostId > 0 && now > sit->holdPostId && !ownPostOut(run.token))
                || target >= now) {
                clearReadHold(run.token, run.holdSeq);
                noteUnreadHere(run.token, after, run.floorId, now, windowEnd);
                finishReadSync(run.token, false);
                return;
            }
        } else {
            if (now < run.floorId) {
                // Behind the list's marker (moved back on another device): the window began too
                // late, and this POST would pass what it never judged. Again from the server's
                // marker, which the list holds now; never from the same floor twice.
                if (m_conversations && m_conversations->lastReadMessageForToken(run.token) == now)
                    sit->again = true;
                finishReadSync(run.token, false);
                return;
            }
            if (target <= now) {
                // Read as far or further elsewhere: a POST would only move it back.
                noteUnreadHere(run.token, after, run.floorId, now, windowEnd);
                finishReadSync(run.token, false);
                return;
            }
        }
        QJsonObject body;
        body[QStringLiteral("lastReadMessage")] = target;
        m_api->post(QStringLiteral("apps/spreed/api/v1/chat/") + run.token + QStringLiteral("/read"), body,
            [this, run, target, more, after, windowEnd](bool okPost, const QJsonObject &data, int) {
                // The room list takes the server's answer, whatever room is open by now.
                if (okPost && m_conversations)
                    m_conversations->applyReadAnswer(run.token, data, target);
                {
                    const auto it = m_readSyncs.constFind(run.token);
                    if (it == m_readSyncs.cend() || it->seq != run.seq) return;
                }
                if (!okPost) {
                    // A put-back stays due until a POST of it has gone through.
                    readRunFailed(run);
                    return;
                }
                if (run.hold)
                    clearReadHold(run.token, run.holdSeq);
                if (!more)
                    noteUnreadHere(run.token, after, run.floorId,
                                   data.value(QStringLiteral("lastReadMessage")).toInt(target),
                                   windowEnd);
                // The next window only once the marker really is at the end of this one.
                finishReadSync(run.token, more && m_conversations
                               && m_conversations->lastReadMessageForToken(run.token) >= target);
            });
    });
}

void MessageListModel::finishReadSync(const QString &token, bool more)
{
    auto it = m_readSyncs.find(token);
    if (it == m_readSyncs.end()) return;
    it->busy = false;
    if (!more && !it->again) return;
    it->again = false;
    syncReadMarker(token);
}

void MessageListModel::readRunFailed(const ReadRun &run)
{
    if (run.hold)
        scheduleHoldRetry(run.token);
    finishReadSync(run.token, false);
}

bool MessageListModel::clearReadHold(const QString &token, quint64 holdSeq)
{
    auto it = m_readSyncs.find(token);
    if (it == m_readSyncs.end()) return true;
    if (it->holdSeq != holdSeq) {
        it->again = true;   // another post since: its put-back runs next
        return false;
    }
    it->holdFloor = 0;
    it->holdBucket = -1;
    it->holdPostId = 0;
    it->failures = 0;
    return true;
}

void MessageListModel::scheduleHoldRetry(const QString &token)
{
    auto it = m_readSyncs.find(token);
    if (it == m_readSyncs.end() || it->holdFloor <= 0 || it->retryQueued) return;
    ++it->failures;
    // A few quick tries (after 2, 4, 8, 16 s). After that the room list's refresh (every 30 s)
    // and opening the room try again, for as long as the put-back is due.
    if (it->failures > 4) return;
    it->retryQueued = true;
    QTimer::singleShot(1000 << it->failures, this, [this, token]() {
        auto t = m_readSyncs.find(token);
        if (t == m_readSyncs.end()) return;
        t->retryQueued = false;
        if (t->holdFloor > 0)
            syncReadMarker(token);
    });
}

void MessageListModel::retryPendingReadHolds()
{
    // The list refreshes on every chat event in any room: a put-back that keeps failing is tried
    // from here at most every 30 s once its quick retries are spent.
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    QStringList due;
    for (auto it = m_readSyncs.cbegin(); it != m_readSyncs.cend(); ++it) {
        if (it->holdFloor <= 0 || it->busy)
            continue;
        if (it->failures > 4 && nowMs - it->lastAttemptMs < 30000)
            continue;
        due.append(it.key());
    }
    for (const QString &token : due)
        syncReadMarker(token);   // nothing for a room the list does not hold
}

void MessageListModel::noteUnreadHere(const QString &token, const std::vector<talq::ReadEntry> &after,
                                      int floorId, int marker, int windowEnd)
{
    // The window starts at floorId: it tells nothing about a lower marker's messages below it.
    if (!m_conversations || !m_threadsModel || marker <= 0 || marker < floorId) return;
    talq::MutedBuckets muted;
    const talq::SeenFloors seen = m_threadsModel->seenFloors(token, &muted);
    const talq::UnreadHere u = talq::unreadHere(after, marker, seen, muted);
    m_conversations->setLocalUnread(token, marker, qMax(windowEnd, marker), u.serverCounted,
                                    u.unseen, u.muted, !u.mention);
}

void MessageListModel::dismissSeenNotifications(const QString &token, int readUpTo)
{
    if (token.isEmpty() || m_dismissInFlight.contains(token)) return;
    // What the view shows now; another view may be open when the answer comes.
    QSet<int> seen;
    for (const Message &m : m_messages)
        if (m.id > 0) seen.insert(m.id);
    if (seen.isEmpty()) return;
    m_dismissInFlight.insert(token);
    // The server stores a message before it makes its notification: a moment later it is there.
    QTimer::singleShot(1500, this, [this, token, seen, readUpTo]() {
        QNetworkReply *reply = m_api->getRaw("apps/notifications/api/v2/notifications", QUrlQuery());
        connect(reply, &QNetworkReply::finished, this, [this, reply, token, seen, readUpTo]() {
            reply->deleteLater();
            m_dismissInFlight.remove(token);
            if (reply->error() != QNetworkReply::NoError) return;
            const QJsonArray all = QJsonDocument::fromJson(reply->readAll()).object()
                .value(QStringLiteral("ocs")).toObject().value(QStringLiteral("data")).toArray();
            for (const QJsonValue &v : all) {
                const QJsonObject n = v.toObject();
                // Of a chat message: "token/message", with "/topic" after it or not.
                const QStringList of = n.value(QStringLiteral("object_id")).toString().split(QLatin1Char('/'));
                const int id = n.value(QStringLiteral("notification_id")).toInt();
                if (id > 0 && n.value(QStringLiteral("app")).toString() == QLatin1String("spreed")
                    && n.value(QStringLiteral("object_type")).toString() == QLatin1String("chat")
                    && of.size() >= 2 && of.at(0) == token
                    && (seen.contains(of.at(1).toInt()) || (of.at(1).toInt() > 0 && of.at(1).toInt() <= readUpTo)))
                    m_api->del(QStringLiteral("apps/notifications/api/v2/notifications/%1").arg(id),
                               [](bool, const QJsonObject &, int) {});
            }
        });
    });
}

void MessageListModel::suspendReadsForTopicOpen(const QString &token)
{
    m_readsSuspendedFor = token;
}

void MessageListModel::resumeReads(const QString &token)
{
    if (m_readsSuspendedFor == token)
        m_readsSuspendedFor.clear();
}

void MessageListModel::holdBackAfterOwnPost(const QString &token, int bucket, int before, int postId)
{
    if (token.isEmpty() || !m_threadsModel || !m_conversations) return;
    // Only where the room is read per topic: the open room in a topic or General view, and any
    // other room while the server has topics (every room then opens in its General view). The
    // put-back is carried out for that room whatever is open by then. A view of the whole room
    // keeps the server's move.
    if (token == m_token ? !isTopicView() : !m_threadsModel->threadsCapable()) return;
    // `before` can be old: the room list refreshes every 30 s, and a message kept while offline
    // is sent much later. Meanwhile another device may have read further, or a read or put-back
    // from here moved the marker, and the server keeps whatever is posted. So the list's marker
    // now is the floor whenever it cannot be this post's own move: below a known post's id. It
    // counts no higher than a put-back still due or another own post still out (readFloorFor):
    // the list may show that post's move. Past a known post, something moved the marker on: the
    // server's move stands; but not while another post of ours is out, which may have moved it.
    const int known = readFloorFor(token);
    if (postId > 0 && known > postId && !ownPostOut(token)) return;
    if (postId > 0) {
        if (known > 0 && known < postId)
            before = known;
    } else if (known > 0 && before > 0) {
        // The post's id is not known (a file share, a forwarded file, a poll): the list's marker
        // may already be the server's move to the post itself, which cannot be told apart. It may
        // only lower the floor; a floor too low only makes something unread again.
        before = qMin(before, known);
    }
    if (before <= 0) return;
    // An unseen message in the post's own topic counts too (-1): one the view never loaded (the
    // General view filters the room's newest page here), and any in a room that is not open (a
    // forward or a share into General there) would otherwise be passed by the server's move.
    Q_UNUSED(bucket);
    ReadSync &s = m_readSyncs[token];
    // The newest of the hold's posts whose id is known: a marker past it was moved on elsewhere
    // (confirmAndPostRead). Once a post without a known id is in the hold, a marker past the known
    // ones may be that post's own move, so no post id is trusted until the hold is done.
    const bool newHold = s.holdFloor <= 0;
    if (postId <= 0)
        s.holdPostId = 0;
    else if (newHold)
        s.holdPostId = postId;
    else if (s.holdPostId > 0)
        s.holdPostId = qMax(s.holdPostId, postId);
    s.holdBucket = -1;
    s.holdFloor = newHold ? before : qMin(s.holdFloor, before);
    ++s.holdSeq;
    s.failures = 0;
    s.lastValid = false;
    syncReadMarker(token);
}

int MessageListModel::readFloorFor(const QString &token) const
{
    const int known = m_conversations ? m_conversations->lastReadMessageForToken(token) : 0;
    if (token.isEmpty() || known <= 0) return known;
    int floor = known;
    const auto sit = m_readSyncs.constFind(token);
    if (sit != m_readSyncs.cend()) {
        if (sit->holdFloor > 0)
            floor = qMin(floor, sit->holdFloor);
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        for (auto it = sit->postsOut.cbegin(); it != sit->postsOut.cend(); ++it) {
            if (it->before > 0 && nowMs - it->sinceMs < kOwnPostOutMaxMs)
                floor = qMin(floor, it->before);
        }
    }
    for (const OutboxEntry &e : m_outbox) {
        if (e.token == token && e.everPosted && !e.permanent && e.readMarkerAtSend > 0)
            floor = qMin(floor, e.readMarkerAtSend);
    }
    return floor;
}

bool MessageListModel::ownPostOut(const QString &token) const
{
    for (const OutboxEntry &e : m_outbox) {
        if (e.token == token && e.everPosted && !e.permanent)
            return true;
    }
    const auto sit = m_readSyncs.constFind(token);
    if (sit == m_readSyncs.cend()) return false;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (auto it = sit->postsOut.cbegin(); it != sit->postsOut.cend(); ++it) {
        if (nowMs - it->sinceMs < kOwnPostOutMaxMs)
            return true;
    }
    return false;
}

quint64 MessageListModel::beginOwnPost(const QString &token, int *before)
{
    const int floor = readFloorFor(token);
    if (before) *before = floor;
    if (token.isEmpty()) return 0;
    ReadSync &s = m_readSyncs[token];
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    // One whose answer never came stops counting (see kOwnPostOutMaxMs).
    for (auto it = s.postsOut.begin(); it != s.postsOut.end();) {
        if (nowMs - it->sinceMs >= kOwnPostOutMaxMs)
            it = s.postsOut.erase(it);
        else
            ++it;
    }
    ReadSync::PostOut out;
    out.before = floor;
    out.sinceMs = nowMs;
    const quint64 ticket = ++m_ownPostTickets;
    s.postsOut.insert(ticket, out);
    return ticket;
}

void MessageListModel::ownPostDone(const QString &token, quint64 ticket)
{
    auto it = m_readSyncs.find(token);
    if (it != m_readSyncs.end())
        it->postsOut.remove(ticket);
}

void MessageListModel::scheduleMessage(const QString &text, qint64 sendAt,
                                       int replyToId, bool silent)
{
    if (m_token.isEmpty() || text.trimmed().isEmpty()) return;
    if (sendAt <= QDateTime::currentSecsSinceEpoch()) {
        // Refuse to schedule in the past — the server would reject anyway,
        // but giving an inline error here is friendlier than waiting for the
        // OCS round-trip. Through scheduleFailed(), not errorOccurred(): the composer has
        // already emptied its box, and this is the only copy of the text.
        emit scheduleFailed(m_token, text,
                            scheduleRefusalText(talq::ScheduleRefusal::PastTime, 400),
                            replyToId > 0 ? replyToId : 0, talq::ScheduleRefusal::PastTime);
        return;
    }
    emit userSentTo(m_token);

    QJsonObject body;
    // With the bot's @-mention in front where a plain send would get one: the server posts the
    // stored text as it stands when the time comes, and a bot that only answers a mention would
    // never see it. `text` (the user's own words) is what a refusal hands back to the box.
    body["message"]  = outgoingText(text, replyToId);
    body["sendAt"]   = sendAt;
    if (replyToId > 0) body["replyTo"] = replyToId;
    if (silent)        body["silent"]  = true;
    if (m_threadId > 0) body["threadId"] = m_threadId;

    QString token = m_token;
    m_api->post("apps/spreed/api/v1/chat/" + token + "/schedule", body,
        [this, sendAt, token, text, replyToId](bool ok, const QJsonObject &data, int status) {
            if (!ok) {
                // `data` is the refusal's ocs.data ({"error":"send-at"}); ApiClient hands it
                // over on an HTTP error as well as on an OCS-level one.
                const talq::ScheduleRefusal why = talq::classifyScheduleFailure(
                    status, data.value(QStringLiteral("error")).toString().toStdString());
                emit scheduleFailed(token, text, scheduleRefusalText(why, status),
                                    replyToId > 0 ? replyToId : 0, why);
                return;
            }
            if (m_token == token)
                emit messageScheduled(sendAt);
        });
}

QString MessageListModel::scheduleRefusalText(talq::ScheduleRefusal why, int status)
{
    switch (why) {
    case talq::ScheduleRefusal::NoConnection:
        return tr("TalQ could not reach the server.");
    case talq::ScheduleRefusal::PastTime:
        return tr("That send time has already passed. Pick a later time.");
    case talq::ScheduleRefusal::EmptyMessage:
        return tr("There was no text to schedule.");
    case talq::ScheduleRefusal::TooLong:
        return tr("The message is too long to schedule.");
    case talq::ScheduleRefusal::ReplyGone:
        return tr("The message you are replying to is no longer there.");
    case talq::ScheduleRefusal::ReplyForbidden:
        return tr("You can’t reply to that message from here.");
    case talq::ScheduleRefusal::NotAMember:
        return tr("Scheduled messages need you to be a member of this conversation.");
    case talq::ScheduleRefusal::Unknown:
        break;
    }
    return tr("The server refused it (HTTP %1).").arg(status);
}

void MessageListModel::markAsUnread(int messageId)
{
    if (m_token.isEmpty() || messageId <= 0) return;

    // Setting lastReadMessage to (messageId - 1) effectively makes messageId
    // and everything newer "unread" from the server's perspective. The IDs
    // aren't guaranteed sequential client-side (reactions/joins are filtered
    // out of m_messages) but they are sequential server-side, and the server
    // accepts any integer here — it just compares numerically.
    const int newBoundary = messageId - 1;

    // Update the local unread divider immediately so the "New messages"
    // pill pops in above the targeted message — otherwise the only visible
    // signal would be the sidebar's unread badge, which is easy to miss
    // while you're still looking at the chat you just acted on.
    if (newBoundary != m_unreadBoundary) {
        m_unreadBoundary = newBoundary;
        emit unreadBoundaryChanged();
    }
    // No seen point of this room may stay above it either, or the next read from another view
    // would pass the message again (H9).
    if (m_threadsModel)
        m_threadsModel->lowerSeen(m_token, newBoundary);
    // A read-marker run still out was worked out against the old marker: its answer is
    // dropped, and the next run waits until the server has this post. A put-back still due
    // stays: it goes on from the lowered marker afterwards (holdBackAfterOwnPost).
    ReadSync &rs = m_readSyncs[m_token];
    ++rs.seq;
    rs.busy = true;
    rs.again = false;
    rs.lastValid = false;
    const quint64 seq = rs.seq;
    m_readSyncSeenView = false;
    m_readSyncMoveDivider = false;
    m_readSyncDismiss = false;

    QString token = m_token;
    QJsonObject body;
    body["lastReadMessage"] = newBoundary;
    m_api->post("apps/spreed/api/v1/chat/" + token + "/read", body,
        [this, token, seq, newBoundary](bool ok, const QJsonObject &data, int) {
            if (ok && m_conversations) {
                // The lowered marker at once (only from a full answer: markReadAt, the
                // fallback, cannot lower it).
                if (data.contains(QStringLiteral("unreadMessages")))
                    m_conversations->applyReadAnswer(token, data, newBoundary);
                // Refresh the conversation list so the sidebar's unread badge
                // and last-read pointer pick up the change immediately, without
                // waiting for the next 30 s auto-refresh.
                m_conversations->refresh();
            }
            auto it = m_readSyncs.find(token);
            if (it != m_readSyncs.end() && it->seq == seq) {
                if (it->holdFloor > 0)
                    it->again = true;
                finishReadSync(token, false);
            }
        });
}
