#include "models/TopicSeenSync.h"
#include "core/TopicSeenSyncLogic.h"
#include "models/ConversationListModel.h"
#include "models/ThreadListModel.h"

#include <QDateTime>
#include <QDebug>

#include <utility>

namespace {
constexpr int kDebounceMs = 2000;
constexpr qint64 kFetchAllEveryMs = 30 * 1000;
}

TopicSeenSync::TopicSeenSync(ApiClient *api, ThreadListModel *threads,
                             ConversationListModel *conversations, QObject *parent)
    : QObject(parent), m_api(api), m_threads(threads), m_conversations(conversations)
{
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(kDebounceMs);
    connect(&m_debounce, &QTimer::timeout, this, &TopicSeenSync::flush);
}

void TopicSeenSync::setEnabled(bool on)
{
    if (on == m_enabled) return;
    m_enabled = on;
    ++m_gen;
    m_debounce.stop();
    m_serverKnown.clear();
    m_pending.clear();
    m_sending.clear();
    m_sendAgain.clear();
    m_failed.clear();
    m_fetching.clear();
    m_fetchAgain.clear();
    m_fetchingAll = false;
    m_lastFetchAllMs = 0;
    if (on)
        fetchAll(true);
}

bool TopicSeenSync::handlePush(const QString &message)
{
    QString token;
    if (!talq::seensync::parsePush(message, &token))
        return false;
    if (!m_enabled)
        return true;
    if (token.isEmpty())
        fetchAll(true);
    else
        fetchRoom(token);
    return true;
}

void TopicSeenSync::onListRefreshed()
{
    if (!m_enabled) return;
    if (!m_failed.isEmpty()) {
        for (const QString &token : std::as_const(m_failed))
            m_pending.insert(token);
        m_failed.clear();
        if (!m_debounce.isActive())
            m_debounce.start();
    }
    fetchAll(false);
}

void TopicSeenSync::onSeenSaved(const QString &token)
{
    if (!m_enabled || token.isEmpty() || !m_threads) return;
    // Lowered or merged from the server: nothing above what the server holds, nothing to send.
    if (talq::seensync::risenSince(m_threads->seenFloors(token), m_serverKnown.value(token)).empty())
        return;
    schedule(token);
}

void TopicSeenSync::schedule(const QString &token)
{
    m_pending.insert(token);
    // Not restarted by later changes: a room read continuously still sends every ~2 s.
    if (!m_debounce.isActive())
        m_debounce.start();
}

void TopicSeenSync::flush()
{
    if (!m_enabled) return;
    const QSet<QString> rooms = m_pending;
    m_pending.clear();
    for (const QString &token : rooms)
        send(token);
}

void TopicSeenSync::send(const QString &token)
{
    if (!m_enabled || !m_threads) return;
    if (m_sending.contains(token)) {
        m_sendAgain.insert(token);              // sent when the one out has answered
        return;
    }
    const talq::SeenFloors risen =
        talq::seensync::risenSince(m_threads->seenFloors(token), m_serverKnown.value(token));
    if (risen.empty()) return;
    m_sending.insert(token);
    QPointer<TopicSeenSync> guard(this);
    const int gen = m_gen;
    m_api->postTopicSeen(token, talq::seensync::toJson(risen),
        [guard, gen, token, risen](bool ok, const QJsonObject &data, int status) {
            if (!guard || guard->m_gen != gen) return;
            guard->m_sending.remove(token);
            if (ok) {
                guard->m_failed.remove(token);
                // What was sent is held now, whatever the answer carries besides.
                talq::seensync::mergeMax(guard->m_serverKnown[token], risen);
                guard->applyServer(token, talq::seensync::parseRoomAnswer(data));
            } else if (status == 404) {
                // Not (or no longer) a participant there: not retried; a later rise tries again.
                talq::seensync::mergeMax(guard->m_serverKnown[token], risen);
            } else {
                qWarning() << "TopicSeenSync: sending the seen points failed, status" << status;
                guard->m_failed.insert(token);
            }
            if (guard->m_sendAgain.remove(token))
                guard->onSeenSaved(token);
        });
}

void TopicSeenSync::fetchAll(bool force)
{
    if (!m_enabled || m_fetchingAll) return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!force && m_lastFetchAllMs > 0 && now - m_lastFetchAllMs < kFetchAllEveryMs) return;
    m_lastFetchAllMs = now;
    m_fetchingAll = true;
    QPointer<TopicSeenSync> guard(this);
    const int gen = m_gen;
    m_api->fetchAllTopicSeen([guard, gen](bool ok, const QJsonObject &data, int status) {
        if (!guard || guard->m_gen != gen) return;
        guard->m_fetchingAll = false;
        if (!ok) {
            qWarning() << "TopicSeenSync: reading the seen points failed, status" << status;
            return;                             // the next refresh after the 30 s asks again
        }
        const QHash<QString, talq::SeenFloors> rooms = talq::seensync::parseAllRooms(data);
        for (auto it = rooms.cbegin(); it != rooms.cend(); ++it)
            guard->applyServer(it.key(), it.value());
    });
}

void TopicSeenSync::fetchRoom(const QString &token)
{
    if (!m_enabled || token.isEmpty()) return;
    if (m_fetching.contains(token)) {
        m_fetchAgain.insert(token);
        return;
    }
    m_fetching.insert(token);
    QPointer<TopicSeenSync> guard(this);
    const int gen = m_gen;
    m_api->fetchTopicSeen(token, [guard, gen, token](bool ok, const QJsonObject &data, int) {
        if (!guard || guard->m_gen != gen) return;
        guard->m_fetching.remove(token);
        if (ok)
            guard->applyServer(token, talq::seensync::parseRoomAnswer(data));
        if (guard->m_fetchAgain.remove(token))
            guard->fetchRoom(token);
    });
}

void TopicSeenSync::applyServer(const QString &token, const talq::SeenFloors &server)
{
    if (server.empty()) return;
    talq::seensync::mergeMax(m_serverKnown[token], server);
    if (!m_threads || !m_threads->mergeServerSeen(token, server))
        return;
    // The room's grey number is counted from these points.
    if (m_conversations)
        m_conversations->topicsSeenChanged(token);
}
