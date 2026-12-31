#include "core/BackgroundAccounts.h"

#include "core/Accounts.h"
#include "core/ApiClient.h"
#include "core/AuthManager.h"
#include "core/CallWarmup.h"
#include "core/PushClient.h"
#include "core/UserStatusManager.h"

#include <QDebug>
#include <QJsonArray>
#include <QJsonObject>
#include <QUrl>

#include <algorithm>

namespace {
constexpr int kFirstRetryMs = 15'000;
constexpr int kLastRetryMs = 5 * 60'000;
constexpr int kRingCheckMs = 2'000;
constexpr int kRingChecksMax = 30;        // a minute, as long as TalQ's own ring
constexpr int kCallWithVideo = 4;         // Talk's in-call flag
} // namespace

BackgroundAccounts::BackgroundAccounts(AuthManager *active, QObject *parent)
    : QObject(parent)
    , m_active(active)
    , m_shown(active->slot())
{
    m_ringTimer.setInterval(kRingCheckMs);
    connect(&m_ringTimer, &QTimer::timeout, this, &BackgroundAccounts::checkRing);
    connect(m_active, &AuthManager::accountChanged, this, &BackgroundAccounts::sync);
    connect(m_active, &AuthManager::loggedInChanged, this, &BackgroundAccounts::sync);
    // Also when the one on screen cannot sign in: the others do not wait for it.
    connect(m_active, &AuthManager::restoringChanged, this, [this]() {
        if (!m_active->isRestoringSession()) sync();
    });
}

BackgroundAccounts::~BackgroundAccounts()
{
    for (const auto &r : m_running)
        end(*r);
}

BackgroundAccounts::Running *BackgroundAccounts::find(const QString &slot) const
{
    for (const auto &r : m_running) {
        if (r->slot == slot) return r.get();
    }
    return nullptr;
}

void BackgroundAccounts::sync()
{
    QSettings settings(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
    const QVector<talq::accounts::Account> all = talq::accounts::list(settings);
    const auto wanted = [&](const QString &slot) {
        return slot != m_active->slot()
            && std::any_of(all.cbegin(), all.cend(), [&](const talq::accounts::Account &a) { return a.slot == slot; });
    };
    if (m_shown != m_active->slot()) {
        m_shown = m_active->slot();
        const Running *r = find(m_shown);
        emit cameOnScreen(r ? r->chats : nullptr);
    }
    bool any = false;
    for (auto it = m_running.begin(); it != m_running.end();) {
        if (wanted((*it)->slot)) {
            ++it;
            continue;
        }
        end(**it);
        it = m_running.erase(it);
        any = true;
    }
    for (const talq::accounts::Account &a : all) {
        if (!wanted(a.slot) || find(a.slot)) continue;
        start(a.slot, talq::accounts::shortName(a, all));
        any = true;
    }
    if (any) emit changed();
}

void BackgroundAccounts::restart(const QString &slot)
{
    const auto it = std::find_if(m_running.begin(), m_running.end(), [&](const auto &r) { return r->slot == slot; });
    if (it != m_running.end()) {
        end(**it);
        m_running.erase(it);
    }
    sync();
}

void BackgroundAccounts::start(const QString &slot, const QString &name)
{
    auto owned = std::make_unique<Running>();
    Running &r = *owned;
    r.slot = slot;
    r.name = name;
    r.owner = new QObject(this);
    r.api = new ApiClient(r.owner);
    r.auth = new AuthManager(r.api, r.owner);
    r.chats = new ConversationListModel(r.api, r.owner);
    r.push = new PushClient(r.api, r.owner);
    r.auth->useInBackground(slot);
    r.status = new UserStatusManager(r.api, r.auth, r.owner);
    r.chats->setCountMutedChats(m_countMuted);
    m_running.push_back(std::move(owned));

    connect(r.auth, &AuthManager::userInfoChanged, r.owner, [this, &r]() {
        r.chats->setSelfUserId(r.auth->userId());
        if (m_hideRule && !r.auth->userId().isEmpty())
            r.chats->setDebugRoomRule(m_hideRule(r.auth->serverUrl(), r.auth->userId()));
    });
    connect(r.auth, &AuthManager::loggedInChanged, r.owner, [this, &r]() {
        if (!r.auth->isLoggedIn()) return;
        r.refused = false;
        r.retryMs = 0;
        r.push->start();
        r.chats->startAutoRefresh();
        r.chats->refresh();
        r.status->onLoggedIn();
        emit changed();
    });
    connect(r.auth, &AuthManager::accountChangeFailed, r.owner, [this, &r](const QString &, bool refused) {
        r.refused = refused;
        qInfo() << "Accounts: one in the background" << (refused ? "has to sign in again" : "cannot be reached, trying later");
        if (refused) goQuiet(r);
        emit changed();
        if (refused) return;
        r.retryMs = r.retryMs ? qMin(r.retryMs * 2, kLastRetryMs) : kFirstRetryMs;
        QTimer::singleShot(r.retryMs, r.auth, [auth = r.auth]() { auth->tryRestore(); });
    });
    // Cut off while it runs: asked once more, for the person this time, and that answer counts.
    connect(r.chats, &ConversationListModel::unauthorized, r.owner, [&r]() {
        if (!r.refused && !r.auth->isRestoringSession()) r.auth->tryRestore();
    });
    connect(r.auth, &AuthManager::accountRefused, r.owner, [this](const QString &slot) { emit m_active->accountRefused(slot); });
    connect(r.auth, &AuthManager::serverInfoChanged, this, [this]() {
        // A server has said what it is called: the popups say so too, of every account (two can have one name).
        const QSettings settings(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
        const QVector<talq::accounts::Account> all = talq::accounts::list(settings);
        for (const talq::accounts::Account &a : all)
            if (Running *one = find(a.slot)) one->name = talq::accounts::shortName(a, all);
        emit changed();
    });
    connect(r.push, &PushClient::pushReceived, r.chats, [chats = r.chats]() { chats->refresh(); });
    connect(r.chats, &ConversationListModel::totalUnreadChanged, this, &BackgroundAccounts::changed);
    connect(r.chats, &ConversationListModel::newUnreadMessage, this, [this, &r](const NewUnreadInfo &info) {
        if (!r.status->isDoNotDisturb())
            emit newUnread(r.api, r.slot, r.name, r.auth->userId(), info);
    });
    connect(r.chats, &ConversationListModel::incomingCallDetected, this,
            [this, &r](const QString &name, const QString &token, int flags) { onCall(r.slot, name, token, flags); });
    r.auth->tryRestore();
}

void BackgroundAccounts::dropRing(const Running &r)
{
    if (m_ring.slot != r.slot || m_ring.token.isEmpty()) return;
    const bool shown = m_ring.shown;
    stopRinging();
    if (shown) emit ringEnded();
}

// Refused by its server: nothing of its chats is shown, and it is not asked again (a server slows down everybody
// at an address that keeps sending a wrong password). restart() brings it back.
void BackgroundAccounts::goQuiet(Running &r)
{
    dropRing(r);
    r.push->stop();
    r.status->onLoggedOut();
    r.api->cancelAll();         // a list asked for before must not come in after this
    r.chats->forgetAccount();
    r.api->setCredentials({}, {});
}

void BackgroundAccounts::end(Running &r)
{
    dropRing(r);
    r.push->stop();
    r.chats->stopAutoRefresh();
    for (QObject *o : { static_cast<QObject *>(r.auth), static_cast<QObject *>(r.chats), static_cast<QObject *>(r.push) })
        disconnect(o, nullptr, this, nullptr);
    disconnect(r.auth, nullptr, r.owner, nullptr);
    r.api->setProperty("talqClosing", true);
    r.api->cancelAll();         // its answers call into the others: they end while those are still there
    r.owner->deleteLater();     // sync() can run from inside a signal of one of them
}

int BackgroundAccounts::unreadOf(const QString &slot) const
{
    const Running *r = find(slot);
    return r ? r->chats->totalUnread() : 0;
}

ConversationListModel *BackgroundAccounts::chatsOf(const QString &slot) const
{
    const Running *r = find(slot);
    return r ? r->chats : nullptr;
}

ApiClient *BackgroundAccounts::apiOf(const QString &slot) const
{
    const Running *r = find(slot);
    return r ? r->api : nullptr;
}

int BackgroundAccounts::totalUnread() const
{
    int n = 0;
    for (const auto &r : m_running)
        n += r->chats->totalUnread();
    return n;
}

bool BackgroundAccounts::needsSignIn(const QString &slot) const
{
    const Running *r = find(slot);
    return r && r->refused;
}

void BackgroundAccounts::setCountMutedChats(bool on)
{
    m_countMuted = on;
    for (const auto &r : m_running)
        r->chats->setCountMutedChats(on);
}

void BackgroundAccounts::onCall(const QString &slot, const QString &name, const QString &token, int flags)
{
    const Running *r = find(slot);
    if (!r || !m_ring.token.isEmpty() || r->status->isDoNotDisturb()) return;
    if (!r->chats->callRingsForToken(token)) return;
    m_ring = { slot, token, name, false, (flags & kCallWithVideo) != 0 };
    m_ringTimer.start();
    // As a ring of the account on screen does: the call's plugins load while it rings, not after
    // Answer (4.7 s of the first call's 12 were that).
    talq::startCallWarmup();
    checkRing();
}

void BackgroundAccounts::checkRing()
{
    Running *r = find(m_ring.slot);
    if (!r || m_ring.token.isEmpty()) return;
    const auto over = [this](bool missed) {
        const Ring ring = m_ring;
        const Running *who = find(ring.slot);
        const QString account = who ? who->name : QString();
        stopRinging();
        if (ring.shown) emit ringEnded();
        if (missed && ring.shown) emit callMissed(ring.slot, account, ring.token, ring.name, ring.group);
    };
    if (++m_ring.checks > kRingChecksMax) {
        over(true);
        return;
    }
    r->api->getArray(QStringLiteral("apps/spreed/api/v4/call/") + m_ring.token,
                     [this, slot = m_ring.slot, token = m_ring.token, over](bool ok, const QJsonArray &people, int) {
        Running *r = find(slot);
        if (!ok || !r || m_ring.token != token || m_ring.slot != slot) return;   // the next look decides
        bool other = false, self = false;
        for (const QJsonValue &v : people) {
            const QJsonObject p = v.toObject();
            const bool me = p.value(QStringLiteral("actorType")).toString() == QLatin1String("users")
                && p.value(QStringLiteral("actorId")).toString() == r->auth->userId();
            (me ? self : other) = true;
        }
        if (self || !other) {
            over(!self);          // answered on another device, or the caller hung up
            return;
        }
        if (m_ring.shown) return;
        m_ring.shown = true;
        m_ring.group = r->chats->conversationTypeForToken(token) != 1;
        emit ringing(slot, r->name, token, m_ring.name, m_ring.group, m_ring.video);
    });
}

void BackgroundAccounts::stopRinging()
{
    m_ringTimer.stop();
    m_ring = {};
}
