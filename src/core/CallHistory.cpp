#include "core/CallHistory.h"

#include "core/ApiClient.h"
#include "core/CallLog.h"
#include "models/ConversationListModel.h"

#include <QDateTime>
#include <QJsonArray>
#include <QUrlQuery>

#include <algorithm>

namespace talq {

static constexpr int kPage = 200;                         // the most the server gives
static constexpr int kAtOnce = 4;
static constexpr int kMaxRooms = 60;                      // of those never read, the liveliest
static constexpr qint64 kOldest = 60LL * 24 * 60 * 60;    // and only when something happened there since

static bool canHaveCalls(const Conversation &c)
{
    return !c.isFederated && (c.type == Conversation::OneToOne || c.type == Conversation::Group || c.type == Conversation::Public);
}

CallHistory::CallHistory(ApiClient *api, ConversationListModel *chats, CallLog *log, QObject *parent)
    : QObject(parent), m_api(api), m_chats(chats), m_log(log)
{
    connect(m_chats, &ConversationListModel::listRefreshed, this, &CallHistory::onListRefreshed);
}

void CallHistory::setUser(const QString &userId)
{
    if (userId == m_user) return;
    m_user = userId;
    ++m_generation;
    m_queue.clear();
    m_reading.clear();
    m_withCall.clear();
    m_askedAt.clear();
    m_running = 0;
    m_catchUpWanted = false;
    emit readingChanged();
}

void CallHistory::onListRefreshed()
{
    if (m_user.isEmpty() || !m_log->active()) return;
    QSet<QString> running;
    const QVector<Conversation> all = m_chats->all();
    for (const Conversation &c : all) {
        if (!canHaveCalls(c)) continue;
        if (c.hasCall) running.insert(c.token);
        const bool news = c.lastMessageId > m_log->readUpTo(c.token) && m_askedAt.value(c.token) != c.lastMessageId;
        if (news && !c.hasCall && (c.lastSystemMessage.startsWith(QLatin1String("call_")) || m_withCall.contains(c.token)))
            queue(c.token);
    }
    m_withCall = running;
    if (m_catchUpWanted) catchUp();
    next();
}

void CallHistory::catchUp()
{
    QVector<Conversation> all = m_chats->all();
    m_catchUpWanted = all.isEmpty();
    if (m_user.isEmpty() || !m_log->active() || all.isEmpty()) return;
    std::sort(all.begin(), all.end(), [](const Conversation &a, const Conversation &b) { return a.lastActivity > b.lastActivity; });
    const qint64 oldest = QDateTime::currentSecsSinceEpoch() - kOldest;
    int fresh = 0;
    for (const Conversation &c : std::as_const(all)) {
        if (!canHaveCalls(c)) continue;
        const qint64 upTo = m_log->readUpTo(c.token);
        if (upTo > 0 ? c.lastMessageId > upTo : c.lastActivity > oldest && ++fresh <= kMaxRooms) queue(c.token);
    }
    next();
}

void CallHistory::queue(const QString &token)
{
    if (!m_queue.contains(token) && !m_reading.contains(token)) m_queue.append(token);
}

void CallHistory::next()
{
    const bool before = m_running > 0;
    while (m_running < kAtOnce && !m_queue.isEmpty()) read(m_queue.takeFirst());
    if (before != (m_running > 0)) emit readingChanged();
}

void CallHistory::read(const QString &token)
{
    Conversation c;
    if (!m_chats->conversationForToken(token, &c)) return;
    ++m_running;
    m_reading.insert(token);
    m_askedAt.insert(token, c.lastMessageId);
    const qint64 after = m_log->readUpTo(token);
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("lookIntoFuture"), after > 0 ? QStringLiteral("1") : QStringLiteral("0"));
    q.addQueryItem(QStringLiteral("limit"), QString::number(kPage));
    if (after > 0) {
        q.addQueryItem(QStringLiteral("lastKnownMessageId"), QString::number(after));
        q.addQueryItem(QStringLiteral("timeout"), QStringLiteral("0"));
        q.addQueryItem(QStringLiteral("includeLastKnown"), QStringLiteral("0"));
    }
    q.addQueryItem(QStringLiteral("setReadMarker"), QStringLiteral("0"));
    q.addQueryItem(QStringLiteral("markNotificationsAsRead"), QStringLiteral("0"));
    q.addQueryItem(QStringLiteral("noStatusUpdate"), QStringLiteral("1"));
    const int generation = m_generation;
    m_api->getArray(QStringLiteral("apps/spreed/api/v1/chat/") + token, q,
                    [this, token, c, after, generation](bool ok, const QJsonArray &messages, int status) {
        if (generation != m_generation) return;
        --m_running;
        m_reading.remove(token);
        // 304: nothing new. Any other failure is tried again with the next look.
        if (ok || status == 304) {
            CallScan scan = callsIn(messages, token, c.type == Conversation::OneToOne, m_user, after);
            // Nobody is missed in a group whose calls the user does not want to hear of.
            if (c.type != Conversation::OneToOne && (c.notificationLevel == 3 || !c.notificationCalls))
                scan.calls.removeIf([](const CallEntry &e) { return e.kind == CallKind::Missed; });
            const bool more = after > 0 && messages.size() >= kPage / 2 && scan.upTo > after;
            // Only notices nobody may see, or a call that still runs: what the list knows is read all the same.
            if (messages.isEmpty() && !c.hasCall) scan.upTo = qMax<qint64>(after, c.lastMessageId);
            m_log->take(token, scan);
            if (more) queue(token);
        }
        next();
        if (m_running == 0) emit readingChanged();
    });
}

} // namespace talq
