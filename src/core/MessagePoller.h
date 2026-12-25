#pragma once

#include <QObject>
#include <QNetworkReply>
#include <QTimer>
#include <QJsonArray>
#include "core/ApiClient.h"

/**
 * Long-polls the Talk chat API for new messages.
 *
 * Uses the standard Talk polling pattern:
 *   GET /apps/spreed/api/v1/chat/{token}?lookIntoFuture=1&timeout=30&lastKnownMessageId=X
 *
 * The server holds the connection open for up to 30 seconds, returning
 * immediately if new messages arrive. On completion, the poller automatically
 * re-issues the request. An answer that is none (401, 404, 5xx, a proxy's page) came
 * without that wait, so the next request waits instead: 2 s, doubling up to 30 s.
 */
class MessagePoller : public QObject
{
    Q_OBJECT

public:
    explicit MessagePoller(ApiClient *api, QObject *parent = nullptr);

    void start(const QString &conversationToken, int lastKnownMessageId = 0);
    void stop();
    bool isPolling() const { return m_polling; }
    QString currentToken() const { return m_token; }
    // bug 1 — the cursor the poller has already advanced to (from the
    // X-Chat-Last-Given header). startPoller clamps against this so a
    // competing refresh/restart can never seed the cursor BACKWARD (the
    // 18055→18054 revert seen in the field log), which caused redundant
    // re-fetches and model-reset churn around conversation open.
    int lastKnownMessageId() const { return m_lastKnownMessageId; }

    void setThreadId(int id) { m_threadId = id; }
    int threadId() const { return m_threadId; }

    // The common-read marker we already know: sent as lastCommonReadId on the long-poll, so the server
    // answers with X-Chat-Last-Common-Read and ends the poll early when it moves.
    void setLastKnownCommonRead(int messageId) { m_lastKnownCommonRead = messageId; }

signals:
    void messagesReceived(const QJsonArray &messages);
    void lastCommonReadChanged(int messageId);
    void pollError(const QString &error);
    void pollSuccess();  // emitted on any successful poll response (200 or 304)

private:
    void poll();
    void handlePollResponse();
    void pollAfterRefusal();

    ApiClient *m_api;
    QNetworkReply *m_currentReply = nullptr;
    QString m_token;
    int m_lastKnownMessageId = 0;
    int m_lastKnownCommonRead = 0;
    bool m_polling = false;
    // Set by stop() (and cleared by start()) to distinguish OUR intentional
    // teardown from an unexpected socket abort in handlePollResponse — see
    // bug 1: a transient cancel must resume the loop, not silently kill it.
    bool m_stopping = false;
    int m_threadId = 0;
    // The one pending "ask again later". stop() ends it, so a room left meanwhile never gets a
    // second poll running beside the new room's.
    QTimer m_retryTimer;
    int m_refusalDelayMs = FIRST_RETRY_MS;
    // One-shot per poller run: log the negotiated transport (HTTP/2 + reuse)
    // on the first poll response, to confirm in field diagnostics that the
    // long-poll rides a warm connection rather than reconnecting each cycle.
    bool m_loggedTransport = false;
    static constexpr int POLL_TIMEOUT_SECS = 15;
    static constexpr int FIRST_RETRY_MS = 2000;
    static constexpr int LONGEST_RETRY_MS = 30000;
};
