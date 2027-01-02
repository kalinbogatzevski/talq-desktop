#include "core/MessagePoller.h"
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrlQuery>
#include <QDebug>

MessagePoller::MessagePoller(ApiClient *api, QObject *parent)
    : QObject(parent)
    , m_api(api)
{
    m_retryTimer.setSingleShot(true);
    connect(&m_retryTimer, &QTimer::timeout, this, &MessagePoller::poll);
}

void MessagePoller::start(const QString &conversationToken, int lastKnownMessageId)
{
    stop();
    m_stopping = false;   // fresh run — clear the teardown flag stop() just set
    m_token = conversationToken;
    m_lastKnownMessageId = lastKnownMessageId;
    m_loggedTransport = false;
    m_refusalDelayMs = FIRST_RETRY_MS;
    m_polling = true;
    qDebug() << "Poller: starting for" << conversationToken << "lastKnown:" << lastKnownMessageId;
    poll();
}

void MessagePoller::stop()
{
    m_stopping = true;
    m_polling = false;
    m_retryTimer.stop();
    if (m_currentReply) {
        auto *reply = m_currentReply;
        m_currentReply = nullptr;
        // A late finished() must not re-enter a half-torn-down poller.
        disconnect(reply, nullptr, this, nullptr);
        // During application teardown (~QCoreApplication: the event loop and
        // network dispatcher are already gone) abort() dereferences dead Qt
        // state and crashes. The reply is a child of the NAM and is freed with
        // it, so skipping abort() at shutdown leaks nothing. In normal
        // operation (e.g. switching conversations) the loop is alive, so the
        // in-flight long-poll is aborted exactly as before.
        if (!QCoreApplication::closingDown())
            reply->abort();
        reply->deleteLater();
    }
}

void MessagePoller::poll()
{
    if (!m_polling || m_token.isEmpty()) {
        qDebug() << "Poller: poll() skipped — polling:" << m_polling << "token:" << m_token;
        return;
    }

    QUrlQuery params;
    params.addQueryItem("lookIntoFuture", "1");
    params.addQueryItem("timeout", QString::number(POLL_TIMEOUT_SECS));
    params.addQueryItem("limit", "100");
    // Do NOT mark messages read as a side-effect of polling — the read marker
    // must only advance while TalQ is the foreground app (gated in
    // MessageListModel::markAsRead). Polling here merely fetches new
    // messages; an open room in the background stays unread.
    params.addQueryItem("setReadMarker", "false");
    // Nor the notifications: that switch is separate and on by default. Each new poll (one follows
    // every message) took the room's notifications away from all of the user's devices, seen or not.
    params.addQueryItem("markNotificationsAsRead", "0");
    params.addQueryItem("includeLastKnown", "0");

    if (m_lastKnownMessageId > 0)
        params.addQueryItem("lastKnownMessageId", QString::number(m_lastKnownMessageId));
    // The common-read marker comes back as X-Chat-Last-Common-Read only when the request names the
    // value we know, as a PARAMETER (a 304 cannot carry custom headers, so the server needs it to tell
    // whether ours is stale and to end the long-poll early when it moves). It was sent as a request
    // header before, which the server ignores.
    if (m_lastKnownCommonRead > 0)
        params.addQueryItem("lastCommonReadId", QString::number(m_lastKnownCommonRead));

    // 0.41.3-beta — DELIBERATELY DO NOT pass threadId on the long-poll.
    // Upstream Talk's pollNewMessages omits it; the client (MessageList-
    // Model) filters by threadId locally via passesThreadFilter. Server-
    // side filtering caused the "topic tab shows zero messages" bug
    // when a peer's client posted into the room without attaching a
    // threadId — those messages were excluded from the receiver's
    // filtered long-poll and silently lost from the topic view.
    (void)m_threadId;

    QString path = "apps/spreed/api/v1/chat/" + m_token;
    m_currentReply = m_api->getLongPoll(path, params, POLL_TIMEOUT_SECS);

    connect(m_currentReply, &QNetworkReply::finished, this, &MessagePoller::handlePollResponse);
}

void MessagePoller::handlePollResponse()
{
    if (!m_currentReply)
        return;

    auto *reply = m_currentReply;
    m_currentReply = nullptr;

    int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

    if (reply->error() == QNetworkReply::OperationCanceledError) {
        reply->deleteLater();
        // Our own stop()/teardown sets m_stopping AND nulls m_currentReply
        // (so it is caught by the !m_currentReply guard above and never gets
        // here). An OperationCanceledError reaching this point while we are
        // NOT stopping is therefore an UNEXPECTED abort — sleep/wake, VPN or
        // proxy drop, an idle keep-alive socket teardown, or a global
        // cancelAll. The old code treated it as an intentional stop and
        // returned without re-polling and without emitting pollError, so the
        // open room's ONLY live-update path died silently (m_connected stayed
        // true, no reconnect UI) while the conversation list kept refreshing —
        // "new message in the list but missing in the open room" (bug 1).
        // Surface it and resume.
        if (m_stopping || !m_polling)
            return;
        emit pollError(QStringLiteral("poll connection aborted; reconnecting"));
        if (m_polling)   // a slot of pollError may have stopped us
            m_retryTimer.start(FIRST_RETRY_MS);
        return;
    }

    if (reply->error() != QNetworkReply::NoError && status == 0) {
        QString errorMsg = reply->errorString();
        reply->deleteLater();
        emit pollError(errorMsg);
        // Retry after a short delay
        if (m_polling) {
            m_retryTimer.start(FIRST_RETRY_MS);
        }
        return;
    }

    QByteArray body = reply->readAll();

    // Update lastKnownMessageId from response header
    QByteArray lastGiven = reply->rawHeader("X-Chat-Last-Given");
    if (!lastGiven.isEmpty()) {
        m_lastKnownMessageId = lastGiven.toInt();
    }

    // Read receipt: last message all participants have read.
    // Only arrives on 200 responses — 304 cannot carry custom headers (RFC
    // restriction). The periodic refreshReadMarker() in MessageListModel
    // is the reliable path for pure-read updates on servers whose HPB does
    // not broadcast read-marker events.
    QByteArray lastCommonRead = reply->rawHeader("X-Chat-Last-Common-Read");
    if (!lastCommonRead.isEmpty()) {
        int v = lastCommonRead.toInt();
        if (v > m_lastKnownCommonRead) m_lastKnownCommonRead = v;
        emit lastCommonReadChanged(v);
    }

    // One-shot transport proof for the field log: confirm the long-poll is on a
    // reused HTTP/2 connection (the basis of the chat-speed work), not a fresh
    // connect each cycle. Logged once per poller run to avoid per-cycle spam.
    if (!m_loggedTransport) {
        m_loggedTransport = true;
        qInfo().nospace() << "Poller: transport for " << m_token
                          << " HTTP/2=" << reply->attribute(QNetworkRequest::Http2WasUsedAttribute).toBool();
    }

    reply->deleteLater();

    if (status == 304) {
        // No new messages (timeout expired) — poll again immediately
        m_refusalDelayMs = FIRST_RETRY_MS;
        emit pollSuccess();
        if (m_polling) {
            poll();
        }
        return;
    }

    const QJsonValue dataVal = status == 200
        ? QJsonDocument::fromJson(body).object()["ocs"].toObject()["data"]
        : QJsonValue();
    // Anything else is no answer to the poll: a refusal (401 of a disabled account, 404 of a room
    // that is gone), a server error, or a 200 that is somebody else's page. The server did not hold
    // the request open, so asking again at once would ask without end.
    if (!dataVal.isArray()) {
        pollAfterRefusal();
        qInfo() << "Poller: unexpected answer" << status << "for" << m_token
                << "- next try in" << m_retryTimer.interval() << "ms";
        return;
    }

    m_refusalDelayMs = FIRST_RETRY_MS;
    emit pollSuccess();
    const QJsonArray messages = dataVal.toArray();
    if (!messages.isEmpty()) {
        qDebug() << "Poller:" << messages.size() << "new message(s) in" << m_token
                 << "lastKnown:" << m_lastKnownMessageId;
        emit messagesReceived(messages);
    }

    // Continue polling
    if (m_polling) {
        poll();
    }
}

void MessagePoller::pollAfterRefusal()
{
    if (!m_polling)
        return;
    m_retryTimer.start(m_refusalDelayMs);
    m_refusalDelayMs = qMin(m_refusalDelayMs * 2, LONGEST_RETRY_MS);
}
