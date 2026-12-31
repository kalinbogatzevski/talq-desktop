#include "core/UserStatusManager.h"
#include "core/ApiClient.h"
#include "core/AuthManager.h"
#include "core/TalqLog.h"

#include <QColor>
#include <QDateTime>
#include <QJsonObject>
#include <QJsonArray>
#include <QNetworkReply>
#include <QDebug>
#include <QGuiApplication>
#include <QPalette>
#include <QScopeGuard>
#include <QSettings>
#include <QSessionManager>
#include <QTimer>

#include <memory>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {
inline QString statusPath(const QString &suffix = QString())
{
    return QStringLiteral("apps/user_status/api/v1/user_status") + suffix;
}
const QString kHeartbeat     = QStringLiteral("apps/user_status/api/v1/heartbeat");
const QString kAutoAwayKey   = QStringLiteral("userStatus/autoAwaySetByTalq");
const QString kKnownDndKey   = QStringLiteral("userStatus/lastKnownDnd");
// refreshThen(): a status read newer than this is fresh enough to rely on, and
// the longest we wait for a read before letting the caller carry on regardless.
constexpr qint64 kFreshEnoughMs  = 5000;
// The longest refreshThen() waits for the server's answer before letting its
// caller carry on regardless. Nothing is held pending while it waits (see
// CallManager::detectIncomingCall), so it can be generous: a longer cap only
// means a slow link still gets its answer before a call is finally refused.
constexpr int    kStatusReadCapMs = 4000;
// How often the user's status is read from the server. Other messengers learn of
// a status change made on another device at once because the server pushes it;
// this server cannot (notify_push 1.4.1 has no status event and the user_status
// app sends nothing to it), so TalQ approximates that by asking often. Do Not
// Disturb set on a phone therefore reaches the PC within this many ms, not
// within a minute. One small GET per user per interval, no write.
// COST (measured on a production Nextcloud, 2026-10-02: ~2.7 requests/s in total, ~64% of it chat
// and room polling): on top of the 60 s heartbeat's own read this adds
// 60000/kStatusPollMs GETs per client per minute - about +3 at 20 s, i.e. roughly
// +1 request/s for ~22 clients. Halve the interval only if that headroom exists.
constexpr int    kStatusPollMs   = 20000;
const QString kPredefined = QStringLiteral("apps/user_status/api/v1/predefined_statuses");
}

UserStatusManager::UserStatusManager(ApiClient *api, AuthManager *auth, QObject *parent)
    : QObject(parent)
    , m_api(api)
    , m_auth(auth)
{
    // Do Not Disturb as the last run knew it: used until the server answers, so a
    // relaunch (it took ~20 s here before the first answer) starts quiet.
    m_lastKnownDnd = QSettings().value(own(kKnownDndKey), false).toBool();
    connect(this, &UserStatusManager::statusChanged, this, &UserStatusManager::persistKnownDnd);

    m_heartbeat.setInterval(60000);
    connect(&m_heartbeat, &QTimer::timeout, this, [this]() {
        // Each cycle: pull the authoritative status (the faster read-only
        // m_statusPoll below carries cross-device changes; this one is the
        // read-before-write for the presence heartbeat) and keep our
        // online presence alive — read-before-write so we never re-assert a
        // stale local "online" over an Away/DND/custom another device just set.
        refreshFromServer(/*keepAliveOnline=*/true);
    });

    // Cross-device status sync, much faster than the heartbeat above and READ-ONLY
    // (no presence write: the heartbeat keeps its own 60 s cadence). A slow server
    // must not make these pile up, hence the in-flight guard; doRefresh runs its
    // continuation on every path, including a failed or cancelled read.
    m_statusPoll.setInterval(kStatusPollMs);
    connect(&m_statusPoll, &QTimer::timeout, this, [this]() {
        if (m_statusPollInFlight)
            return;
        // Every third tick lands on the heartbeat's own read, and a window
        // activation reads too: skip a poll when the status was read a moment ago.
        if (m_sinceLastRead.isValid() && m_sinceLastRead.elapsed() < kStatusPollMs / 2)
            return;
        m_statusPollInFlight = true;
        doRefresh(/*keepAliveOnline=*/false, [this]() { m_statusPollInFlight = false; });
    });

    // Idle-poll wakeup. 30 s cadence is the upstream NC Talk web idle
    // tick; on a 5 min threshold that means worst-case 5:00..5:30 before
    // the auto-away flips. Started in onLoggedIn, stopped in onLoggedOut.
    m_idlePoll.setInterval(30000);
    connect(&m_idlePoll, &QTimer::timeout, this, &UserStatusManager::onIdleTick);

}

// One per account (core/Accounts.h): what the last run knew of one is nothing about another.
QString UserStatusManager::own(const QString &key) const
{
    const QString slot = m_auth ? m_auth->slot() : QString();
    return slot.isEmpty() ? key : key + QLatin1Char('-') + slot;
}

QString UserStatusManager::statusKey(Status s)
{
    switch (s) {
    case Status::Online:    return QStringLiteral("online");
    case Status::Away:      return QStringLiteral("away");
    case Status::Busy:      return QStringLiteral("busy");
    case Status::Dnd:       return QStringLiteral("dnd");
    case Status::Invisible: return QStringLiteral("invisible");
    case Status::Offline:   return QStringLiteral("offline");
    }
    return QStringLiteral("offline");
}

UserStatusManager::Status UserStatusManager::statusFromKey(const QString &k)
{
    if (k == QLatin1String("online"))    return Status::Online;
    if (k == QLatin1String("away"))      return Status::Away;
    // Set by a call, a calendar meeting or another app; without it the user's own bar said "Offline".
    if (k == QLatin1String("busy"))      return Status::Busy;
    if (k == QLatin1String("dnd"))       return Status::Dnd;
    if (k == QLatin1String("invisible")) return Status::Invisible;
    return Status::Offline;
}

QString UserStatusManager::label(Status s)
{
    switch (s) {
    case Status::Online:    return tr("Online");
    case Status::Away:      return tr("Away");
    case Status::Busy:      return tr("Busy");
    case Status::Dnd:       return tr("Do not disturb");
    case Status::Invisible: return tr("Invisible");
    case Status::Offline:   return tr("Offline");
    }
    return tr("Offline");
}

QColor UserStatusManager::colorFor(Status s)
{
    // Was a fixed 5-hex palette, identical across all four themes, so it
    // silently diverged from the SAME contact's presence dot drawn by
    // SidebarPainter (m_theme.online/amber/danger, per-theme) -- e.g. on
    // Paper this returned a green/amber/clay that matched none of Paper's
    // actual tokens. Route through PainterTheme instead: MainWindow's
    // applyDarkPalette() (re-run on every theme switch, not just at start-up)
    // publishes online/amber/danger into three otherwise-unused QPalette
    // roles as a theme-token bag, so this stays a plain static function with
    // no PainterTheme/theme-id plumbing threaded through its two call sites,
    // while still tracking all four themes live from one source of truth.
    // Invisible/Offline keep the original neutral (textMuted -- same warm
    // "faintest" tone the old #8a8680 approximated, but per-theme correct).
    const QPalette p = QGuiApplication::palette();
    switch (s) {
    case Status::Online:    return p.color(QPalette::Link);         // theme.online
    case Status::Away:      return p.color(QPalette::LinkVisited);  // theme.amber
    case Status::Busy:      return p.color(QPalette::BrightText);   // theme.danger, as others see it
    case Status::Dnd:       return p.color(QPalette::BrightText);   // theme.danger
    case Status::Invisible: return p.color(QPalette::PlaceholderText); // theme.textMuted
    case Status::Offline:   return p.color(QPalette::PlaceholderText);
    }
    return p.color(QPalette::PlaceholderText);
}

void UserStatusManager::onLoggedIn()
{
    fetchPredefined();
    // revertStuckCall() now fetches + applies the current status first, then
    // undoes ONLY a stuck Talk "in a call" status (messageId=="call"). It
    // doubles as the initial status load and can never clobber a user-chosen
    // status, so no separate fetchCurrent() is needed here (it would just be a
    // redundant second GET).
    revertStuckCall();
    m_heartbeat.start();
    m_statusPoll.start();
    m_idlePoll.start();
}

void UserStatusManager::onLoggedOut()
{
    m_heartbeat.stop();
    m_statusPoll.stop();
    m_statusPollInFlight = false;
    m_idlePoll.stop();
    m_autoAwayActive = false;
    m_sessionLocked  = false;
    m_remoteDisconnected = false;
    m_screenSaverRunning = false;
    m_callActive = false;
    m_inIdleTick     = false;
    // Logged out: the status is unknown again, and the next account must not
    // inherit this one's Do Not Disturb. Cleared BEFORE statusChanged below, so
    // the persist slot sees "not loaded" and leaves the cleared key alone.
    m_statusLoaded = false;
    m_lastKnownDnd = false;
    m_sinceLastRead.invalidate();
    m_sinceMeetingOnline.invalidate();
    m_onlineChosen = false;
    m_sinceOnlineSaid.invalidate();
    m_sinceMeetingCheck.invalidate();
    ++m_meetingCheck;
    QSettings().remove(own(kKnownDndKey));
    m_status = Status::Offline;
    m_message.clear();
    m_icon.clear();
    m_messageId.clear();
    m_clearAt = 0;
    m_userDefined = false;
    emit statusChanged();
}

void UserStatusManager::onIdleTick()
{
    // Reentrancy guard: a synchronous statusChanged listener could pump
    // a nested event loop (modal dialog), and the next QTimer firing on
    // that nested loop would re-enter onIdleTick with mid-transition
    // state. The guard returns early in that case; the outer call's
    // remaining logic finishes the transition.
    if (m_inIdleTick) return;
    m_inIdleTick = true;
    auto resetGuard = qScopeGuard([this]{ m_inIdleTick = false; });

    // Only auto-flip if the user is currently Online (we never touch a
    // user-set Away/Dnd/Invisible/Offline - that would override an
    // intentional choice). We also need to check m_autoAwayActive for
    // the restore-on-return branch.
    if (m_status != Status::Online && !m_autoAwayActive) return;

#ifdef Q_OS_WIN
    BOOL screenSaver = FALSE;
    if (SystemParametersInfoW(SPI_GETSCREENSAVERRUNNING, 0, &screenSaver, 0))
        m_screenSaverRunning = screenSaver != FALSE;
    LASTINPUTINFO lii{};
    lii.cbSize = sizeof(lii);
    if (!GetLastInputInfo(&lii)) return;
    const DWORD nowTicks  = GetTickCount();
    const DWORD idleTicks = nowTicks - lii.dwTime;   // modular unsigned, handles 49.7-d wrap
    const qint64 idleMs   = qint64(idleTicks);
#else
    // Non-Windows: no idle source plumbed today. Explicit return so the
    // dead comparisons below never run.
    return;
#endif

#ifdef Q_OS_WIN
    if (!m_autoAwayActive && (idleMs >= kIdleAwayThresholdMs || sessionUnavailable())) {
        setAutomaticAway(m_screenSaverRunning ? "screensaver" :
                         m_sessionLocked ? "session locked" :
                         m_remoteDisconnected ? "remote session disconnected" : "idle");
    } else if (m_autoAwayActive && idleMs < kIdleAwayThresholdMs
               && !sessionUnavailable()) {
        // OS-wide idle dropped below threshold — the user is back. (bug 13:
        // this is also reached IMMEDIATELY via tryRestoreFromAutoAway() on
        // TalQ window activation / local input, so the restore no longer waits
        // up to 30 s for this poll tick.)
        tryRestoreFromAutoAway();
    }
#endif
}

void UserStatusManager::tryRestoreFromAutoAway()
{
    // bug 13 — restore an AUTO-set Away back to Online the moment the user is
    // demonstrably back (TalQ window activated or local input). No-op unless
    // WE auto-flipped to Away: a user-chosen Away/DND/Invisible never sets
    // m_autoAwayActive (setStatusType clears it), so this never overrides an
    // intentional status. Cross-platform: the caller's activity is the
    // "user is back" signal, so no OS idle query is needed here.
    if (sessionUnavailable() || m_callActive) return;
    // Talk's own "in a call" status (messageId "call") is on top of ours for the
    // moment; Talk puts the earlier status back when the call ends, so keep the
    // marker and decide then.
    if (m_messageId == QLatin1String("call")) return;
    // Only an Away can be restored. If the status has moved on without us -- most
    // importantly Do Not Disturb set on another device while TalQ held its
    // auto-Away -- the marker is stale, and writing Online here would silently
    // end the user's DND on every device. Drop the marker and leave the status.
    if (m_status != Status::Away || !m_messageId.isEmpty() || !m_message.isEmpty()) {
        if (m_autoAwayActive) {
            m_autoAwayActive = false;
            persistAutoAway(false);
        }
        return;
    }
    // Restore only the Away this client set. Another device's automatic Away
    // does not belong to this marker.
    const bool autoAway = m_autoAwayActive;
    if (!autoAway)
        return;   // no-op (the common case) — log NOTHING: this runs on every
                  // mouse/key/wheel input, so the old unconditional [BUG13]
                  // trace flooded the debug log (2026-06-04).
    const Status priorStatus = m_status;
    // Same as the auto-Away flip: our own write must not be undone by a status
    // read that left before it landed.
    m_lastUserChangeMs = QDateTime::currentMSecsSinceEpoch();
    m_status         = Status::Online;
    m_autoAwayActive = false;
    emit statusChanged();
    qInfo() << "[STATUS] auto-Away -> Online";

    QJsonObject body;
    body["statusType"] = "online";
    m_api->put(statusPath(QStringLiteral("/status")), body,
               [this, priorStatus](bool ok, const QJsonObject &, int) {
        if (!ok) {
            m_status         = priorStatus;
            m_autoAwayActive = true;
            emit statusChanged();
            qWarning() << "UserStatusManager: auto-Away restore PUT failed — "
                          "reverting local state, will retry on next activity/tick";
            return;
        }
        persistAutoAway(m_autoAwayActive);
    });
}

bool UserStatusManager::sessionUnavailable() const
{
    return m_sessionLocked || m_remoteDisconnected || m_screenSaverRunning;
}

void UserStatusManager::setAutomaticAway(const char *reason)
{
    // Only a plain Online: a status message counts as a status the user chose
    // (Talk's "call" one included), and it is the same rule the restore uses, so
    // an Away set here can always be undone.
    if (m_callActive || !m_messageId.isEmpty() || !m_message.isEmpty()
        || m_autoAwayActive || m_status != Status::Online) return;
    const Status priorStatus = m_status;
    const bool   priorAuto   = m_autoAwayActive;
    m_lastUserChangeMs = QDateTime::currentMSecsSinceEpoch();   // our own write: see onIdleTick
    m_status         = Status::Away;
    m_autoAwayActive = true;
    emit statusChanged();
    qInfo() << "[STATUS] auto-Away:" << reason;
    QJsonObject body;
    body["statusType"] = "away";
    m_api->put(statusPath(QStringLiteral("/status")), body,
               [this, priorStatus, priorAuto](bool ok, const QJsonObject &, int) {
        if (!ok) {
            m_status         = priorStatus;
            m_autoAwayActive = priorAuto;
            emit statusChanged();
            qWarning() << "[STATUS] auto-Away update failed";
            return;
        }
        persistAutoAway(m_autoAwayActive);
    });
}

void UserStatusManager::setSessionLocked(bool locked)
{
    m_sessionLocked = locked;
    if (locked) setAutomaticAway("session locked");
    else if (!sessionUnavailable()) tryRestoreFromAutoAway();
}

void UserStatusManager::setRemoteSessionDisconnected(bool disconnected)
{
    m_remoteDisconnected = disconnected;
    if (disconnected) setAutomaticAway("remote session disconnected");
    else if (!sessionUnavailable()) tryRestoreFromAutoAway();
}

void UserStatusManager::setCallActive(bool active)
{
    m_callActive = active;
}

void UserStatusManager::fetchPredefined()
{
    m_api->getArray(kPredefined, [this](bool ok, const QJsonArray &arr, int) {
        if (!ok) return;  // non-fatal: popover just won't show presets
        m_predefined.clear();
        for (const QJsonValue &v : arr) {
            const QJsonObject o = v.toObject();
            Predefined p;
            p.id      = o.value(QStringLiteral("id")).toString();
            p.icon    = o.value(QStringLiteral("icon")).toString();
            p.message = o.value(QStringLiteral("message")).toString();
            if (!p.id.isEmpty()) m_predefined.push_back(p);
        }
        emit predefinedLoaded();
    });
}

void UserStatusManager::fetchCurrent()
{
    m_api->get(statusPath(), [this](bool ok, const QJsonObject &d, int) {
        if (!ok) return;  // keep whatever we had; non-fatal
        applyFromJson(d);
        emit statusChanged();
    });
}

void UserStatusManager::refreshFromServer(bool keepAliveOnline)
{
    doRefresh(keepAliveOnline, {});
}

void UserStatusManager::refreshThen(std::function<void()> done)
{
    // Read a few seconds ago is read enough: no extra round trip for a burst of
    // calls, or right after the poll or a window activation already asked.
    // (Monotonic clock: a wall-clock step must not make an old read look fresh.)
    if (m_sinceLastRead.isValid() && m_sinceLastRead.elapsed() < kFreshEnoughMs) {
        done();
        return;
    }
    // `done` must run exactly once even though two things race to run it: the
    // answer, and the cap that stops a slow or dead connection from holding up
    // the caller for long.
    auto fired = std::make_shared<bool>(false);
    auto once = [fired, done]() {
        if (*fired) return;
        *fired = true;
        done();
    };
    QTimer::singleShot(kStatusReadCapMs, this, once);
    doRefresh(/*keepAliveOnline=*/false, once);
}

void UserStatusManager::doRefresh(bool keepAliveOnline, std::function<void()> done)
{
    m_api->get(statusPath(), [this, keepAliveOnline, done](bool ok, const QJsonObject &d, int) {
        // `done` runs on every way out of this handler, after the answer (if any)
        // has been applied - including the grace-window early return below.
        auto finish = qScopeGuard([&done]() { if (done) done(); });
        if (!ok) return;   // transient; try again next cycle
        // Don't let a stale read revert a status the user JUST changed on this
        // device: closing the status popover re-activates the window (and the
        // 60 s tick can land) and fires a GET whose response can predate our own
        // PUT propagating. Within the grace window, trust the local optimistic
        // state + the in-flight PUT; cross-device sync resumes right after.
        if (QDateTime::currentMSecsSinceEpoch() - m_lastUserChangeMs < 10000) {
            if (TalqLog::g_verbose)
                qDebug() << "UserStatus: refresh skipped (recent local change)";
            return;
        }
        const Status  prevStatus    = m_status;
        const QString prevMessage   = m_message;
        const QString prevIcon      = m_icon;
        const QString prevMessageId = m_messageId;
        const bool    wasLoaded     = m_statusLoaded;
        applyFromJson(d);
        // Multi-instance sync: NC user_status is per-USER, so this GET returns
        // whatever the newest write (this device or another) left. Repaint only
        // on a real change to avoid needless churn - except the FIRST real answer
        // after startup/logout, which must always be announced: the status was
        // only a placeholder before, and isDoNotDisturb() changes meaning with it
        // (a remembered DND must not outlive a first answer that merely equals
        // the Offline placeholder).
        if (!wasLoaded || m_status != prevStatus || m_message != prevMessage
            || m_icon != prevIcon || m_messageId != prevMessageId) {
            emit statusChanged();
            qInfo() << "UserStatus: refreshed from server (status now"
                    << statusKey(m_status) << "msg=" << m_message << ")";
        }
        // Presence: every cycle, whatever the status we just read. The old
        // keep-alive re-PUT "online" only while the server already said
        // Online — but the server's cleanup job turns every status not
        // refreshed for 15 minutes to Offline (any sleep, closed lid, restart
        // or network gap), and from then on that guard never fired again:
        // the user showed Offline to everyone, all day, while using TalQ.
        // The heartbeat is the server's own presence call and is safe to
        // send unconditionally: it never overrides an Away / Busy / DND /
        // Invisible the user chose (UserLiveStatusListener, PERSISTENT_STATUSES).
        if (keepAliveOnline)
            sendPresenceHeartbeat();
        checkMeeting();
    });
}

void UserStatusManager::sendPresenceHeartbeat()
{
    // A status the user chose themselves (not TalQ's auto-Away) is never
    // changed by a heartbeat; the server answers 204 with no body, which the
    // API layer logs as invalid JSON once a minute. Nothing to say: skip it.
    if (m_userDefined && !m_autoAwayActive && m_status != Status::Online
        && m_status != Status::Offline)
        return;
    if (keepChosenOnline())
        return;
    QJsonObject body;
    // "away" only while TalQ holds its own Away: a locked session with a status
    // the user chose, or during a call, must not change the status.
    body["status"] = m_autoAwayActive ? "away" : "online";
    m_api->put(kHeartbeat, body, [this](bool ok, const QJsonObject &d, int) {
        // 204 = nothing changed; 200 carries the resulting status.
        if (!ok || !d.contains(QStringLiteral("status")))
            return;
        if (QDateTime::currentMSecsSinceEpoch() - m_lastUserChangeMs < 10000)
            return;   // a local change is in flight; same grace as the refresh
        const Status prev      = m_status;
        const bool   wasLoaded = m_statusLoaded;
        m_status = statusFromKey(d.value(QStringLiteral("status")).toString());
        m_statusLoaded = true;   // the server just told us what it is
        if (m_status == Status::Online)
            m_autoAwayActive = false;
        // `!wasLoaded` is defence in depth: the heartbeat normally follows a
        // successful status read, so the status is already loaded here.
        if (!wasLoaded || m_status != prev) {
            emit statusChanged();
            qInfo() << "UserStatus: presence heartbeat ->" << statusKey(m_status);
        }
        if (d.value(QStringLiteral("messageId")).toString() == QLatin1String("meeting")
            && (m_status == Status::Offline || m_status == Status::Online))
            assertOnlineInMeeting();
    });
}

// A status somebody chose must win over a calendar event that began before they chose it (an all-day holiday
// made them "Busy, in a meeting"). The server compares the two times, but forgets the choice when an Online
// older than 7 minutes gets a heartbeat. So an Online with the user's own message, or picked by hand, is said
// again as a choice before that. An event that starts later still wins: it is newer than the last time we said it.
bool UserStatusManager::keepChosenOnline()
{
    if (m_callActive || m_autoAwayActive || (m_status != Status::Online && m_status != Status::Offline))
        return false;
    // Set by the server itself, not by the user.
    for (const char *id : { "call", "meeting", "availability", "out-of-office" })
        if (m_messageId == QLatin1String(id)) return false;
    if (!m_onlineChosen && m_message.isEmpty() && m_icon.isEmpty() && m_messageId.isEmpty())
        return false;
    constexpr qint64 kRepeatMs = 4 * 60 * 1000;
    if (m_status == Status::Online && m_userDefined && m_sinceOnlineSaid.isValid()
        && m_sinceOnlineSaid.elapsed() < kRepeatMs)
        return true;
    putOnlineThen(true, [this](bool ok) {
        // Not over a status the user picked, here or elsewhere, in the meantime.
        if (!ok || QDateTime::currentMSecsSinceEpoch() - m_lastUserChangeMs < 10000)
            return;
        if (m_status == Status::Online) m_userDefined = true;
        if (m_status != Status::Offline) return;
        m_status = Status::Online;
        m_userDefined = true;
        emit statusChanged();
        qInfo() << "UserStatus: Online again, with the user's own message";
    });
    return true;
}

// Whether a new message must come with "Online, chosen by the user": they are there, or only the calendar's
// Busy says otherwise. A Busy, Away, Do not disturb or Invisible they chose stays.
bool UserStatusManager::onlineGoesFirst() const
{
    if (!m_statusLoaded || m_callActive || m_messageId == QLatin1String("call"))
        return false;
    return m_status == Status::Online || m_status == Status::Offline || m_autoAwayActive
        || (m_status == Status::Busy && m_messageId == QLatin1String("meeting"));
}

void UserStatusManager::putOnlineThen(bool needed, std::function<void(bool ok)> next)
{
    if (!needed) { next(true); return; }
    m_sinceOnlineSaid.start();
    QJsonObject body;
    body["statusType"] = "online";
    m_api->put(statusPath(QStringLiteral("/status")), body, [this, next](bool ok, const QJsonObject &, int) {
        if (!ok) m_sinceOnlineSaid.invalidate();
        next(ok);
    });
}

// "Busy, in a meeting" from the calendar, although nothing but an all-day entry (a public holiday) is in it: the
// server takes that for a meeting, also at midnight when the next holiday begins, and nobody is in a meeting all day.
// The calendars are asked, and when no event with a time is on, the user's own status comes back. Any doubt (a
// request that fails, an answer that cannot be read) leaves the status alone.
void UserStatusManager::checkMeeting()
{
    if (m_status != Status::Busy || m_messageId != QLatin1String("meeting") || m_callActive || !m_api->davUserKnown())
        return;
    // The server looks 5 minutes ahead, so a status brought back before the holiday begins is replaced once more:
    // the next check comes after that. It also finds the end of a real meeting on such a day.
    constexpr qint64 kRepeatMs = 310 * 1000;
    if (m_sinceMeetingCheck.isValid() && m_sinceMeetingCheck.elapsed() < kRepeatMs)
        return;
    m_sinceMeetingCheck.start();
    const quint64 run = ++m_meetingCheck;
    QNetworkReply *reply = m_api->davRequest("PROPFIND",
        talq::calendarbusy::kCalendars + ApiClient::encodeDavPath(m_api->davUser()) + QLatin1Char('/'),
        talq::calendarbusy::calendarsQuery(),
        {{"Depth", "1"}, {"Content-Type", "application/xml; charset=utf-8"}}, 15000, false);
    ApiClient::bindReplyLifetime(reply, this);
    connect(reply, &QNetworkReply::finished, this, [this, reply, run]() {
        QStringList calendars;
        if (run != m_meetingCheck || ApiClient::httpStatusOf(reply) != 207
            || !talq::calendarbusy::busyCalendars(reply->readAll(), &calendars))
            return;
        askNextCalendar(run, calendars, {});
    });
}

void UserStatusManager::askNextCalendar(quint64 run, QStringList calendars, talq::calendarbusy::Events found)
{
    if (found.timed)
        return;   // a real meeting
    if (calendars.isEmpty()) {
        if (found.allDay) endHolidayMeeting();
        return;
    }
    const QString path = calendars.takeFirst();
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const QString format = QStringLiteral("yyyyMMdd'T'HHmmss'Z'");
    QNetworkReply *reply = m_api->davRequest("REPORT", path,
        talq::calendarbusy::eventsQuery(now.toString(format).toLatin1(), now.addSecs(5 * 60).toString(format).toLatin1()),
        {{"Depth", "1"}, {"Content-Type", "application/xml; charset=utf-8"}}, 15000, false);
    ApiClient::bindReplyLifetime(reply, this);
    connect(reply, &QNetworkReply::finished, this, [this, reply, run, calendars, found]() {
        talq::calendarbusy::Events all = found;
        if (run != m_meetingCheck || ApiClient::httpStatusOf(reply) != 207
            || !talq::calendarbusy::addEventsOf(reply->readAll(), &all))
            return;
        askNextCalendar(run, calendars, all);
    });
}

void UserStatusManager::endHolidayMeeting()
{
    // Not over a status the user picked, here or elsewhere, in the meantime.
    if (m_status != Status::Busy || m_messageId != QLatin1String("meeting") || m_callActive
        || QDateTime::currentMSecsSinceEpoch() - m_lastUserChangeMs < 10000)
        return;
    const quint64 run = m_meetingCheck;
    // Brings back what the server set aside, and answers with it. An "In a meeting" the user picked themselves has
    // nothing set aside: the answer is empty and it stays.
    m_api->del(statusPath(QStringLiteral("/revert/meeting")), QJsonObject(), [this, run](bool ok, const QJsonObject &d, int) {
        if (!ok || run != m_meetingCheck || !d.contains(QStringLiteral("status")))
            return;
        applyFromJson(d);
        emit statusChanged();
        qInfo() << "UserStatus: only an all-day event in the calendar, back to" << statusKey(m_status);
        if (m_status != Status::Online)
            return;
        // As the user's choice, or the same entry would replace it again.
        m_onlineChosen = true;
        putOnlineThen(true, [this](bool said) { if (said && m_status == Status::Online) m_userDefined = true; });
    });
}

void UserStatusManager::assertOnlineInMeeting()
{
    // While the message "In a meeting" is set the server takes no heartbeat (it takes the message for a
    // calendar's), so somebody who picked it and forgot it went Offline after 15 minutes and stayed so
    // for months. Say Online outright then, and again before the 15 minutes are over; the message stays.
    // A real calendar meeting reads Busy and is left alone.
    constexpr qint64 kRepeatMs = 9 * 60 * 1000;
    if (m_status == Status::Online && m_sinceMeetingOnline.isValid() && m_sinceMeetingOnline.elapsed() < kRepeatMs)
        return;
    // Only for somebody who is there: the automatic Away leaves a status with a message alone.
    if (sessionUnavailable())
        return;
#ifdef Q_OS_WIN
    LASTINPUTINFO lii{};
    lii.cbSize = sizeof(lii);
    if (GetLastInputInfo(&lii) && qint64(DWORD(GetTickCount() - lii.dwTime)) >= kIdleAwayThresholdMs)
        return;
#endif
    m_sinceMeetingOnline.start();
    QJsonObject body;
    body["statusType"] = "online";
    m_api->put(statusPath(QStringLiteral("/status")), body, [this](bool ok, const QJsonObject &, int) {
        if (!ok) {
            m_sinceMeetingOnline.invalidate();
            return;
        }
        // Not over a status the user picked, here or elsewhere, in the meantime.
        if (m_status != Status::Offline || QDateTime::currentMSecsSinceEpoch() - m_lastUserChangeMs < 10000)
            return;
        m_status = Status::Online;
        emit statusChanged();
        qInfo() << "UserStatus: Online, although \"In a meeting\" is set";
    });
}

void UserStatusManager::persistKnownDnd()
{
    // Only a status we really know. While it is a placeholder (startup, logout)
    // the stored answer from the last run must be left alone - that is its job.
    if (!m_statusLoaded)
        return;
    const bool dnd = (m_status == Status::Dnd);
    if (dnd == m_lastKnownDnd)
        return;
    m_lastKnownDnd = dnd;
    QSettings s;
    if (dnd) s.setValue(own(kKnownDndKey), true);
    else     s.remove(own(kKnownDndKey));
}

void UserStatusManager::persistAutoAway(bool on)
{
    if (on == m_autoAwayPersisted) return;
    m_autoAwayPersisted = on;
    QSettings s;
    if (on) s.setValue(own(kAutoAwayKey), true);
    else    s.remove(own(kAutoAwayKey));
}

void UserStatusManager::revertStuckCall()
{
    // Undo ONLY Talk's stuck "in a call" automation. Talk sets the user_status
    // with messageId "call" (the /revert/call endpoint reverts exactly that id;
    // NO user-selectable predefined — meeting/remote-work/sick-leave/etc — uses
    // it). We MUST gate on that marker: the /message DELETE fallback below
    // clears ANY custom message, so running it unconditionally wiped the user's
    // real status (e.g. "Working remotely") to plain "Online" on every login
    // AND every call-end — the field bug (2026-06-04). So: fetch the current
    // status first; if it isn't the stuck call status, do nothing at all.
    m_api->get(statusPath(), [this](bool ok, const QJsonObject &d, int) {
        if (ok) {
            applyFromJson(d);   // also the initial load
            // An Away that THIS install set automatically before it quit (or
            // restarted to update) is still ours: the server keeps it as a
            // user-defined Away forever. Take it back as auto-Away so the
            // first activity restores Online. Only a plain Away with no
            // message qualifies — anything else was set by a person.
            m_autoAwayPersisted = QSettings().value(own(kAutoAwayKey), false).toBool();
            if (m_autoAwayPersisted && m_status == Status::Away && m_messageId.isEmpty()
                && m_message.isEmpty()) {
                m_autoAwayActive = true;
                qInfo() << "UserStatus: reclaiming the auto-Away a previous run left";
            } else {
                persistAutoAway(false);
            }
            emit statusChanged();
            // Report presence right away instead of after the first minute.
            sendPresenceHeartbeat();
        }
        if (!ok || m_messageId != QLatin1String("call")) {
            if (TalqLog::g_verbose)
                qDebug().nospace() << "UserStatus: no stuck 'call' status (ok=" << ok
                                   << " messageId=" << m_messageId
                                   << ") — leaving the user's status untouched";
            return;
        }
        qInfo() << "UserStatus: detected stuck 'call' status — reverting";

        // 0.41.4-beta — two-stage clear for the stuck "In a call" status that
        // survives hangup on servers that don't fire the /revert/call hook.
        //   Stage 1: the Talk-specific revert endpoint (restores the pre-call
        //    snapshot on the user_status app side). Works on most NC builds.
        //   Stage 2 (fallback): standard /message DELETE — clears the custom
        //    status Talk set. Field report (one production NC build): /revert/call 404s
        //    on that server and the "In a call" message stays sticky. Now safe
        //    to chain because we've confirmed messageId=="call" above.
        m_api->delMustComplete(statusPath(QStringLiteral("/revert/call")), {}, this,
            [this](bool okR, int statusCode) {
                if (okR)
                    qInfo() << "UserStatus: reverted stuck 'call' via /revert/call";
                else
                    qInfo() << "UserStatus: /revert/call did not clear (status"
                            << statusCode << ") — falling back to /message DELETE";
                m_api->delMustComplete(statusPath(QStringLiteral("/message")), {}, this,
                    [this](bool ok2, int statusCode2) {
                        if (ok2)
                            qInfo() << "UserStatus: cleared stuck status via /message DELETE";
                        else
                            qInfo() << "UserStatus: /message DELETE did not clear (status"
                                    << statusCode2 << ") — server state may still be stuck";
                        fetchCurrent();
                    });
            });
    });
}

void UserStatusManager::applyFromJson(const QJsonObject &d)
{
    m_status      = statusFromKey(d.value(QStringLiteral("status")).toString());
    // A real server answer: the status is no longer a placeholder (see
    // isDoNotDisturb), and this is the moment of the freshest read.
    m_statusLoaded = true;
    m_sinceLastRead.restart();
    m_message     = d.value(QStringLiteral("message")).toString();
    m_icon        = d.value(QStringLiteral("icon")).toString();
    m_messageId   = d.value(QStringLiteral("messageId")).toString();
    m_clearAt     = d.value(QStringLiteral("clearAt")).toVariant().toLongLong();
    m_userDefined = d.value(QStringLiteral("statusIsUserDefined")).toBool();
    // bug 13 — keep the auto-away tracker consistent with the server truth: if
    // the server says we're anything but Away (Online, or Do Not Disturb / Busy /
    // Invisible set on another device), we're no longer in an auto-flipped Away,
    // so clear the flag (otherwise a stale m_autoAwayActive could confuse the
    // next restore/idle decision -- and restore OVER a status the user chose).
    if (m_status != Status::Away) {
        m_autoAwayActive = false;
        persistAutoAway(false);
    }
    // Another status was chosen elsewhere. A call or a meeting passes, and Online comes back after it.
    if (m_status != Status::Online && m_status != Status::Offline && !m_autoAwayActive
        && m_messageId != QLatin1String("call") && m_messageId != QLatin1String("meeting"))
        m_onlineChosen = false;
}

void UserStatusManager::takeSnapshot()
{
    m_snapStatus      = m_status;
    m_snapMessage     = m_message;
    m_snapIcon        = m_icon;
    m_snapMessageId   = m_messageId;
    m_snapClearAt     = m_clearAt;
    m_snapUserDefined = m_userDefined;
    m_snapStatusLoaded = m_statusLoaded;
    m_snapLastKnownDnd = m_lastKnownDnd;
}

void UserStatusManager::rollback()
{
    m_status      = m_snapStatus;
    m_message     = m_snapMessage;
    m_icon        = m_snapIcon;
    m_messageId   = m_snapMessageId;
    m_clearAt     = m_snapClearAt;
    m_userDefined = m_snapUserDefined;
    m_statusLoaded = m_snapStatusLoaded;   // a write made before the first answer must not leave a placeholder "loaded"
    if (!m_statusLoaded && m_lastKnownDnd != m_snapLastKnownDnd) {
        // The optimistic write moved the remembered DND (persistKnownDnd) while
        // the real status was still unknown. The write failed: put it back.
        m_lastKnownDnd = m_snapLastKnownDnd;
        QSettings s;
        if (m_lastKnownDnd) s.setValue(own(kKnownDndKey), true);
        else                s.remove(own(kKnownDndKey));
    }
    emit statusChanged();
}

void UserStatusManager::setStatusType(Status s)
{
    // A user-driven status change always wins over the auto-away
    // tracker; clear the auto flag so the next idle tick doesn't try
    // to "restore" their intentional choice to Online.
    m_autoAwayActive = false;
    persistAutoAway(false);
    takeSnapshot();
    const bool leaveMeeting = s == Status::Online && m_status == Status::Busy
        && m_messageId == QLatin1String("meeting");
    m_onlineChosen = s == Status::Online;
    m_lastUserChangeMs = QDateTime::currentMSecsSinceEpoch();
    m_status = s;
    m_statusLoaded = true;   // the user just told us what it is
    m_userDefined = true;
    emit statusChanged();  // optimistic

    if (leaveMeeting) {
        // "Online" while the calendar says "In a meeting": the user's own message, which the server set aside,
        // comes back first (nothing happens when there is none), then Online as their choice.
        m_api->delMustComplete(statusPath(QStringLiteral("/revert/meeting")), {}, this, [this](bool, int) {
            putOnlineThen(true, [this](bool ok) {
                if (!ok) { rollback(); emit error(tr("Couldn't update status — try again")); return; }
                fetchCurrent();
            });
        });
        return;
    }
    if (s == Status::Online) m_sinceOnlineSaid.start();
    QJsonObject body;
    body["statusType"] = statusKey(s);
    m_api->put(statusPath(QStringLiteral("/status")), body,
        [this](bool ok, const QJsonObject &, int) {
            if (!ok) { rollback(); emit error(tr("Couldn't update status — try again")); }
        });
}

void UserStatusManager::setPredefined(const QString &messageId, qint64 clearAt)
{
    const bool online = messageId != QLatin1String("meeting") && onlineGoesFirst();
    m_autoAwayActive = false;
    persistAutoAway(false);
    takeSnapshot();
    m_lastUserChangeMs = QDateTime::currentMSecsSinceEpoch();
    m_messageId = messageId;
    for (const auto &p : m_predefined) {
        if (p.id == messageId) { m_message = p.message; m_icon = p.icon; break; }
    }
    m_clearAt = clearAt;
    m_userDefined = true;
    if (online) { m_status = Status::Online; m_onlineChosen = true; }
    emit statusChanged();

    QJsonObject body;
    body["messageId"] = messageId;
    body["clearAt"]   = clearAt > 0 ? QJsonValue(static_cast<double>(clearAt))
                                     : QJsonValue();
    putOnlineThen(online, [this, body](bool ok) {
        if (!ok) { rollback(); emit error(tr("Couldn't set status message — try again")); return; }
        m_api->put(statusPath(QStringLiteral("/message/predefined")), body,
            [this](bool ok, const QJsonObject &, int) {
                if (!ok) { rollback(); emit error(tr("Couldn't set status message — try again")); }
            });
    });
}

void UserStatusManager::setCustom(const QString &icon, const QString &text, qint64 clearAt)
{
    const bool online = onlineGoesFirst();
    m_autoAwayActive = false;
    persistAutoAway(false);
    takeSnapshot();
    m_lastUserChangeMs = QDateTime::currentMSecsSinceEpoch();
    m_icon = icon;
    m_message = text;
    m_messageId.clear();
    m_clearAt = clearAt;
    m_userDefined = true;
    if (online) { m_status = Status::Online; m_onlineChosen = true; }
    emit statusChanged();

    QJsonObject body;
    if (!icon.isEmpty()) body["statusIcon"] = icon;
    body["message"] = text;
    body["clearAt"] = clearAt > 0 ? QJsonValue(static_cast<double>(clearAt))
                                   : QJsonValue();
    putOnlineThen(online, [this, body](bool ok) {
        if (!ok) { rollback(); emit error(tr("Couldn't set status message — try again")); return; }
        m_api->put(statusPath(QStringLiteral("/message/custom")), body,
            [this](bool ok, const QJsonObject &, int) {
                if (!ok) { rollback(); emit error(tr("Couldn't set status message — try again")); }
            });
    });
}

void UserStatusManager::clearStatusMessage()
{
    // An automatic Away stays one: clearing old words does not say "I am here".
    const bool online = !m_autoAwayActive && onlineGoesFirst();
    takeSnapshot();
    m_lastUserChangeMs = QDateTime::currentMSecsSinceEpoch();
    m_message.clear();
    m_icon.clear();
    m_messageId.clear();
    m_clearAt = 0;
    if (online) { m_status = Status::Online; m_onlineChosen = true; }
    emit statusChanged();

    putOnlineThen(online, [this](bool ok) {
        if (!ok) { rollback(); emit error(tr("Couldn't clear status — try again")); return; }
        m_api->del(statusPath(QStringLiteral("/message")),
            [this](bool ok, const QJsonObject &, int) {
                if (!ok) { rollback(); emit error(tr("Couldn't clear status — try again")); }
            });
    });
}
