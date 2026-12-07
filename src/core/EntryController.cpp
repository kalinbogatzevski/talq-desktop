#include "core/EntryController.h"

#include "core/ApiClient.h"
#include "core/OrgEntries.h"

#include <QCoreApplication>
#include <QDebug>
#include <QGuiApplication>
#include <QNetworkInformation>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QStringList>

using namespace talq::entry;

#ifdef QT_DEBUG
namespace {
// The test override of spec 5.14, in a Debug build only: the whole read sits inside
// this #ifdef, so a release talq.exe neither reads the variables nor carries their
// names (a runtime switch would still ship the strings). Read once: a process's
// environment does not change. Never QSettings: every install on a PC shares it.
struct TestOverride {
    bool entriesSet = false;   // TALQ_TEST_ENTRIES is set, even to nothing: it decides the list
    QString entries;
    QString pin;               // TALQ_TEST_ENTRY_PIN; empty = no pin
};

const TestOverride &testOverride()
{
    static const TestOverride t{qEnvironmentVariableIsSet("TALQ_TEST_ENTRIES"),
                                qEnvironmentVariable("TALQ_TEST_ENTRIES"),
                                qEnvironmentVariable("TALQ_TEST_ENTRY_PIN").trimmed()};
    return t;
}
} // namespace
#endif

namespace {
// Put on the door-401 probe's reply when its 5 s run out (sendDoorAuthProbe): that abort
// is no answer from the target, unlike the cancel of a sign-out, which settles nothing.
constexpr char kProbeTimedOutProperty[] = "talqProbeTimedOut";
} // namespace

EntryController::EntryController(ApiClient *api, QObject *parent)
    : QObject(parent)
    , m_api(api)
{
    m_clock.start();
    m_wake.setSingleShot(true);
    connect(&m_wake, &QTimer::timeout, this, &EntryController::onWake);
    // A change of network comes as a burst (disconnected, local, online, the medium):
    // acted on once, when it has settled.
    m_netSettle.setSingleShot(true);
    m_netSettle.setInterval(3000);
    connect(&m_netSettle, &QTimer::timeout, this, &EntryController::onNetworkChanged);
    if (!m_api)
        return;

    connect(m_api, &ApiClient::serverUrlChanged, this, &EntryController::applyEntries);
    connect(m_api, &ApiClient::authenticatedChanged, this, &EntryController::applyEntries);
    connect(m_api, &ApiClient::entryReplyRead, this, &EntryController::onReplyRead);
    // Settings' "Connected through" line and the diagnostics follow the active entry.
    connect(m_api, &ApiClient::activeEntryChanged, this, &EntryController::statusChanged);
    // A refreshed brand file, or the user accepting a door the file added.
    TalQOrg::onChanged(this, [this]() { applyEntries(); });
    // While on a door, coming to the front checks home at once (5.5).
    if (auto *app = qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
        connect(app, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
            if (state == Qt::ApplicationActive && m_back.onDoor()) {
                m_back.askNow(now());
                schedule();
            }
        });
    }
    m_api->setEntryHooks({[this]() { return beforeOffline(); }, [this]() { return offlineRecheck(); }});
    applyEntries();
}

EntryController::~EntryController()
{
    // ApiClient outlives this object: its hooks must never call into it again.
    if (m_api)
        m_api->setEntryHooks({});
}

void EntryController::setSwitchGates(std::function<SwitchGates()> gates)
{
    m_gates = std::move(gates);
    m_lastGates = this->gates();
}

int EntryController::entryCount() const
{
    return m_api ? int(m_api->entries().size()) : 0;
}

QString EntryController::hostOf(int entry) const
{
    if (entry < 0 || entry >= entryCount())
        return QStringLiteral("?");
    return logHost(m_api->entries().at(entry));
}

QString EntryController::activeDoorHost() const
{
    if (!m_api || !m_api->hasDoors() || m_api->activeEntry() <= 0)
        return {};
    return hostOf(m_api->activeEntry());
}

QStringList EntryController::statusLines() const
{
    QStringList out;
    if (!m_api || !m_api->hasDoors())
        return out;   // home alone: nothing new to show
    const int n = entryCount();
    const int active = m_api->activeEntry();
    const qint64 t = now();
    const QDate today = QDate::currentDate();
    for (int i = 0; i < n; ++i) {
        EntryStatus s;
        s.host = hostOf(i);
        s.home = i == 0;
        s.active = i == active;
        s.pinned = i == m_pin;
        if (i < int(m_lastCheck.size()) && m_lastCheck[size_t(i)].done) {
            const LastCheck &c = m_lastCheck[size_t(i)];
            s.checked = true;
            s.last = c.reading;
            s.ms = c.ms;
            // The date only when it is not today: the app may run for days.
            s.at = c.at.toString(c.at.date() == today ? QStringLiteral("HH:mm:ss")
                                                      : QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        }
        s.heldDown = m_holds.isHeld(i, t);
        s.heldFor401 = s.heldDown && m_holds.heldFor401(i);
        out << statusLine(s);
    }
#ifdef QT_DEBUG
    if (m_fromOverride)
        out << QStringLiteral("(the doors come from the test override, not the organisation's brand file)");
#endif
    return out;
}

SwitchGates EntryController::gates() const
{
    return m_gates ? m_gates() : SwitchGates{};
}

bool EntryController::callHolds() const
{
    return !callAllowsSwitch(gates());
}

// ---- the entry list (5.2)

void EntryController::applyEntries()
{
    if (!m_api)
        return;
    // Signed in only: every door receives the app password, and with nobody signed in
    // nothing has to run.
    QStringList list;
    bool fromOverride = false;
    if (m_api->isAuthenticated()) {
#ifdef QT_DEBUG
        // TALQ_TEST_ENTRIES replaces the brand file's doors (5.14). Each use is logged,
        // with every value it leaves out and why.
        if (const TestOverride &t = testOverride(); t.entriesSet) {
            const TestEntries e = testEntryList(m_api->serverUrl(), t.entries);
            for (const QString &line : e.ignored)
                qInfo().noquote() << line;
            QStringList doors;
            for (qsizetype i = 1; i < e.list.size(); ++i)
                doors << logHost(QUrl(e.list.at(i)));
            const TestAddress pin = readTestAddress(t.pin);
            qInfo().noquote() << overrideLine(doors, pin.refused ? QString() : logHost(QUrl(pin.url)));
            list = e.list;
            fromOverride = true;
        }
#endif
        if (!fromOverride)
            list = TalQEntry::organisationEntryList(m_api->serverUrl());
    }
    const QList<QUrl> before = m_api->entries();
    const int activeBefore = m_api->activeEntry();
    m_api->setEntries(list);
    const QList<QUrl> &after = m_api->entries();
    if (after == before) {
        if (!m_loggedHomeOnly && after.isEmpty() && m_api->isAuthenticated()) {
            m_loggedHomeOnly = true;
            qInfo().noquote() << "Entry points: home only";
            applyTestPin();
        }
        return;
    }
    // Spec 5.15 rule 3: a door the new list no longer names stops at once. When it was
    // the active one, ApiClient::setEntries has already moved the app home, whatever
    // runs, a call included: the cookie jar stays, so the Talk session and the call go
    // on. Not planned, so no cooldown. Not logged at sign-out: nobody is left to switch.
    if (activeBefore > 0 && activeBefore < before.size() && m_api->activeEntry() == 0
        && m_api->isAuthenticated())
        qInfo().noquote() << switchLine(logHost(before.at(activeBefore)), logHost(before.first()),
                                        SwitchReason::Startup);
    newList(before);
    m_fromOverride = fromOverride && after.size() > 1;
    if (after.size() > 1) {
        watchNetwork();
        QStringList doors;
        for (qsizetype i = 1; i < after.size(); ++i)
            doors << logHost(after.at(i));
        qInfo().noquote() << "Entry points: home" << logHost(after.first()) << "and"
                          << doors.size() << "door(s):" << doors.join(QStringLiteral(", "));
    } else {
        qInfo().noquote() << "Entry points: home only";
        // Said once: a later run that leaves the list as it is must not say it (and the
        // pin's line) again.
        m_loggedHomeOnly = m_loggedHomeOnly || m_api->isAuthenticated();
    }
    applyTestPin();
    // Still on a door the new list keeps: the back-home schedule goes on, counted from
    // when the app left home (rule 21). A door the app is on without one (the pin
    // ended) starts it. Not while pinned: nothing is chosen then.
    if (automaticChoice() && m_api->activeEntry() > 0 && !m_back.onDoor())
        m_back.onLeftHome(now());
    schedule();
    emit statusChanged();
}

// TALQ_TEST_ENTRY_PIN (5.14): one listed entry, home included, takes every request and
// nothing is chosen automatically. Judged against the list in force, each time a list
// is first applied. A value that names no entry is logged and left out: the automatic
// choice then runs as usual. With home alone ApiClient keeps no list, so the pin is
// judged against home: a pin of a door is logged as left out (dropped without a word,
// a tester could believe the run went through the door), and a pin of home is logged
// as pinned but changes nothing, as every request goes home already.
void EntryController::applyTestPin()
{
    m_pin = -1;
#ifdef QT_DEBUG
    const QString &raw = testOverride().pin;
    if (raw.isEmpty() || !m_api || !m_api->isAuthenticated())
        return;   // signed out: there is no list to pin an entry of
    const QList<QUrl> &listed = m_api->entries();
    const QList<QUrl> entries = listed.isEmpty() ? QList<QUrl>{QUrl(m_api->serverUrl())} : listed;
    const TestAddress a = readTestAddress(raw);
    const int pin = a.refused ? -1 : entryIndexOf(QUrl(a.url), entries);
    if (pin < 0) {
        qInfo().noquote() << overrideIgnoredLine(testValueHost(raw), a.refused ? a.refused : "not-listed");
        return;
    }
    qInfo().noquote() << overridePinnedLine(logHost(entries.at(pin)));
    if (listed.isEmpty())
        return;   // home alone: nothing is chosen anyway, so m_pin stays -1 as today
    m_pin = pin;
    m_api->setActiveEntry(pin);   // nothing when it is active already
#endif
}

void EntryController::newList(const QList<QUrl> &before)
{
    const QList<QUrl> after = m_api ? m_api->entries() : QList<QUrl>();
    // Both lists have doors: what was learnt about an entry still listed is kept by its
    // host, not its position (spec 5.15 rules 3, 11 and 21). Otherwise (the first
    // doors, home alone, sign-out) everything learnt goes (D12).
    const bool carry = before.size() > 1 && after.size() > 1;
    std::vector<int> moved(size_t(before.size()), -1);
    if (carry) {
        for (qsizetype i = 0; i < before.size(); ++i)
            moved[size_t(i)] = entryIndexOf(before.at(i), after);
    }
    auto movedIndex = [&moved](int i) { return i >= 0 && i < int(moved.size()) ? moved[size_t(i)] : -1; };

    ++m_gen;   // a check of the old list never reports: its index may now name another entry
    const bool raceWasRunning = m_race.running();
    const bool roundWasRunning = m_roundRunning;
    if (carry)
        m_holds.remap(moved, int(after.size()));
    else
        m_holds.reset(entryCount());
    m_race = StartRace();
    ++m_raceSeq;
    m_raceNetwork = false;
    m_raceDoors.clear();
    // A door's 401 check goes on while the list still names its door; its probe in
    // flight is read by address (sendDoorAuthProbe). A door taken off the list ends it
    // with no verdict, so nobody is signed out.
    bool authEnded = false;
    // A move held for a call kept the stop on (endDoorAuth); a list without doors
    // drops the move, so the stop goes with it.
    const bool moveDropped = !carry && m_moveWanted.isValid();
    if (m_auth.active()) {
        const int door = movedIndex(m_auth.door());
        if (door > 0) {
            m_auth.moveDoor(door);
        } else {
            m_auth = DoorAuthCheck();
            ++m_authSeq;
            authEnded = true;
        }
    } else {
        m_auth = DoorAuthCheck();
        ++m_authSeq;
    }
    m_authProbeMissed = movedIndex(m_authProbeMissed);
    m_roundRunning = false;
    ++m_round;
    m_roundPending = 0;
    m_samples.clear();
    if (!carry) {
        m_failoverWanted = false;
        m_netRaceWanted = false;
        m_moveWanted = QUrl();
    }
    m_gatewayCheck.assign(size_t(entryCount()), 0);
    std::vector<LastCheck> checks(static_cast<size_t>(entryCount()));
    for (size_t i = 0; carry && i < m_lastCheck.size(); ++i) {
        const int to = movedIndex(int(i));
        if (to >= 0 && to < int(checks.size()))
            checks[size_t(to)] = m_lastCheck[i];
    }
    m_lastCheck = std::move(checks);
    // Back home: the last planned switch survives a list change, so its 10 min cooldown
    // does too (rule 21). Leaving a removed door is not planned. Signed out: all goes.
    if (!m_api || !m_api->isAuthenticated())
        m_back = BackHome();
    else if (m_api->activeEntry() == 0 && m_back.onDoor())
        m_back.onWentHome(now(), false);
    m_wake.stop();
    if (!m_api)
        return;
    if (authEnded || (moveDropped && !m_auth.active() && m_api->doorAuthHold())) {
        m_api->setDoorAuthHold(false);
        emit doorAuthSettled(false);
    }
    // ApiClient waits for the round it asked for; the next miss asks again.
    if (roundWasRunning)
        m_api->entryChoiceDone(true);
    if (raceWasRunning)
        emit startRaceEnded();
}

// ---- reading what comes back (5.4)

void EntryController::onReplyRead(int entry, int reading, int httpStatus, bool userCheck)
{
    if (!m_api || entry < 0 || entry >= entryCount())
        return;
    const Reading r = Reading(reading);

    // An authenticated GET cloud/user got a 2xx through entry: the password works
    // there. Only that request counts (spec 5.15 rule 9): a door that drops the
    // Authorization header still gets a 200 on every route Nextcloud serves without a
    // login (cloud/capabilities, status.php, avatars), and that proves nothing.
    if (userCheck && r == Reading::Reachable && httpStatus >= 200 && httpStatus < 300) {
        m_holds.onAuthenticatedOk(entry);
        if (m_auth.active()) {
            const int door = m_auth.door();
            const int probes = m_auth.probes();
            if (m_auth.onAuthenticatedOk() == DoorAuthCheck::Outcome::Cleared)
                endDoorAuth(false, door, probes, entry);
        }
    }
    if (r == Reading::DoorUnauthorized || r == Reading::Unauthorized)
        onUnauthorized(entry);

    // The start race's provisional door answered the restore's request again (spec
    // 5.15 rule 18). No answer, or a 403 (a door may refuse a network with 403; it is
    // never read as the password refused): that door cannot be used from here, so it
    // is held and the next healthy door is tried. A 401 was handled just above, and a
    // 502/503/504 is checked first (checkGatewayAnswer).
    if (userCheck && entry > 0 && m_race.provisional() && entry == m_race.door()
        && (r == Reading::Miss || r == Reading::AskProbe || (r == Reading::Reachable && httpStatus == 403))) {
        if (!m_holds.isHeld(entry, now()))
            hold(entry, HoldReason::Dead);
        raceStep(m_race.onDoorFailed(false));
        return;
    }

    // The start race reads home's answers (5.5). The race after a network change reads
    // only home's own status.php (startNetworkRace): requests still out from the old
    // network say nothing about the new one.
    if (entry == 0 && m_race.running() && !m_raceNetwork) {
        switch (r) {
        case Reading::Reachable:
        case Reading::Unauthorized:
            raceStep(m_race.onHomeAnswered(callHolds()));
            return;
        case Reading::Miss:
        case Reading::AskProbe:
            // Home failed: held down, so neither a door's 401 probe nor a failover
            // goes back to it before its hold runs out. Once: several requests can
            // fail together, and each hold would double it.
            if (!m_holds.isHeld(0, now()))
                hold(0, HoldReason::Dead);
            raceStep(m_race.onHomeFailed());
            return;
        case Reading::CheckEntry:
            checkGatewayAnswer(0);
            return;
        default:
            return;
        }
    }
    if (r == Reading::CheckEntry)
        checkGatewayAnswer(entry);
}

// ---- the health check (5.3)

void EntryController::check(int entry, ProbeWhy why, std::function<void(const HealthReading &, qint64)> done)
{
    if (!m_api || entry < 0 || entry >= entryCount())
        return;
    QNetworkReply *reply = m_api->sendHealthCheck(entry);
    const int gen = m_gen;
    const QString host = hostOf(entry);
    QElapsedTimer took;
    took.start();
    // 5 s for the whole check: Qt's transfer timeout alone restarts with every byte.
    QTimer::singleShot(int(kHealthCheckTimeoutMs), reply, [reply]() { reply->abort(); });
    connect(reply, &QNetworkReply::finished, this, [this, reply, gen, entry, host, took, why, done]() {
        reply->deleteLater();
        const qint64 ms = took.elapsed();
        const bool cancelled = reply->error() == QNetworkReply::OperationCanceledError;
        const int status = cancelled ? 0 : reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const HealthReading r = readHealthCheck(status, status > 0 ? reply->readAll() : QByteArray());
        qInfo().noquote() << probeLine(host, r.health == Health::Healthy, ms, why);
        if (gen != m_gen)
            return;   // the entry list changed meanwhile
        // Kept for the diagnostics (statusLines); with the clock time, so a line read
        // later still says when.
        if (entry < int(m_lastCheck.size())) {
            LastCheck &c = m_lastCheck[size_t(entry)];
            c.done = true;
            c.reading = r;
            c.ms = ms;
            c.at = QDateTime::currentDateTime();
        }
        done(r, ms);
        // After done: the hold or the switch it caused is in what the diagnostics show.
        emit statusChanged();
    });
}

void EntryController::hold(int entry, HoldReason why)
{
    // While the device has no network at all nothing can be judged: every check fails,
    // and a hold made then would keep a working entry out afterwards (spec 5.15 rule
    // 25). Known only once the network backend is loaded (watchNetwork).
    if (QNetworkInformation *info = QNetworkInformation::instance();
        info && info->reachability() == QNetworkInformation::Reachability::Disconnected)
        return;
    const qint64 ms = m_holds.hold(entry, now(), why);
    if (ms > 0)
        qInfo().noquote() << heldLine(hostOf(entry), ms, m_holds.heldFor401(entry) ? HoldReason::Door401 : why);
}

void EntryController::switchTo(int entry, SwitchReason reason, bool provisional, bool afterAnswer)
{
    // Pinned by the test override: every switch is an automatic choice, and there is
    // none then (5.14).
    if (!m_api || !automaticChoice())
        return;
    const int from = m_api->activeEntry();
    if (entry == from || entry < 0 || entry >= entryCount())
        return;
    qInfo().noquote() << switchLine(hostOf(from), hostOf(entry), reason);
    const qint64 t = now();
    if (entry == 0)
        m_back.onWentHome(t, reason == SwitchReason::HomeBack);   // only a return home is planned
    else if (!provisional && !m_back.onDoor())
        m_back.onLeftHome(t);
    // Spec 5.15 rule 11: a door that answered 401 and has let no authenticated request
    // through since gets nothing authenticated but the probe, one per hold-down. The
    // stop goes on BEFORE the switch, so nothing the switch reloads reaches it first.
    if (entry > 0 && m_holds.heldFor401(entry) && !m_auth.active()) {
        m_auth.on401(entry, t);
        startDoorAuth();
    }
    // ApiClient closes the pooled connections and keeps the cookies (5.6 step 1);
    // activeEntryChanged reloads the lists and reconnects notify_push (step 2).
    m_switchOnAnswer = afterAnswer || reason == SwitchReason::ProvisionalHome || reason == SwitchReason::Door401;
    m_api->setActiveEntry(entry);
    m_switchOnAnswer = false;
    schedule();
}

void EntryController::checkGatewayAnswer(int entry)
{
    if (entry < 0 || entry >= int(m_gatewayCheck.size()) || m_gatewayCheck[size_t(entry)])
        return;   // one check per entry at a time; a real 400 from Talk must not start a storm
    m_gatewayCheck[size_t(entry)] = 1;
    // Spec 5.15 rule 25: a check while a race runs is that race's (startup or
    // network), home's after a 502/503/504 at start included; any other is failover.
    check(entry, m_race.running() ? raceWhy() : ProbeWhy::Failover, [this, entry](const HealthReading &r, qint64) {
        m_gatewayCheck[size_t(entry)] = 0;
        const bool dead = r.health == Health::Dead;
        if (r.health == Health::Healthy)
            m_holds.onHealthy(entry);
        else if (dead)
            hold(entry, holdReasonOf(r));
        if (m_race.running()) {
            if (entry == 0 && !m_raceNetwork) {
                raceStep(dead ? m_race.onHomeFailed() : m_race.onHomeAnswered(callHolds()));
                return;
            }
            // The provisional door's own gateway answer (rule 18): dead, try the next.
            if (entry > 0 && m_race.provisional() && entry == m_race.door()) {
                if (dead)
                    raceStep(m_race.onDoorFailed(false));
                return;
            }
        }
        // Healthy, or in maintenance: it was the server's own answer, nothing changes.
        if (dead && m_api && entry == m_api->activeEntry())
            failoverFromActive();
    });
}

// ---- failover and the offline re-check (5.5)

bool EntryController::beforeOffline()
{
    // The start race decides the entry while it runs; a door-401 check keeps the
    // app on "Connecting…" by itself. Pinned (5.14): offline as today.
    if (!m_api || !m_api->hasDoors() || !automaticChoice() || m_auth.active() || m_race.running())
        return false;
    if (m_roundRunning)
        return true;
    if (!mayFailover(gates())) {
        // D9: REST fails as it does today during a call; the failover runs after it.
        m_failoverWanted = true;
        return false;
    }
    hold(m_api->activeEntry(), HoldReason::Dead);
    startRound(failoverCandidates(entryCount(), m_api->activeEntry(), m_holds, now()));
    return true;
}

bool EntryController::offlineRecheck()
{
    // Pinned (5.14): the plain re-probe, which goes to the pinned entry.
    if (!m_api || !m_api->hasDoors() || !automaticChoice() || m_auth.active() || m_race.running())
        return false;
    if (m_roundRunning)
        return true;
    if (callHolds())
        return false;   // during a call: the plain re-probe of the active entry, as today
    // Every entry, the active one too, home first (pickFailover).
    startRound(failoverCandidates(entryCount(), -1, m_holds, now()));
    return true;
}

void EntryController::failoverFromActive()
{
    // A race decides the entry while it runs (its provisional door's failure included).
    if (!m_api || m_roundRunning || !automaticChoice() || m_race.running())
        return;
    if (!mayFailover(gates())) {
        m_failoverWanted = true;
        return;
    }
    startRound(failoverCandidates(entryCount(), m_api->activeEntry(), m_holds, now()));
}

void EntryController::startRound(const std::vector<int> &candidates)
{
    const int round = ++m_round;
    m_roundRunning = true;
    m_samples.assign(size_t(entryCount()), EntrySample{});
    m_roundPending = int(candidates.size());
    if (candidates.empty()) {
        endRound(-1);
        return;
    }
    for (const int entry : candidates)
        sampleRound(round, entry, 1);
}

void EntryController::sampleRound(int round, int entry, int sample)
{
    check(entry, ProbeWhy::Failover, [this, round, entry, sample](const HealthReading &r, qint64 ms) {
        if (round != m_round || !m_roundRunning)
            return;
        addSample(m_samples[size_t(entry)], r.health, ms);
        if (r.health == Health::Healthy) {
            m_holds.onHealthy(entry);
            // Every entry, home too, gets a second sample right after its first healthy
            // answer (spec 5.15 rule 14): its result is the worse of the two, its time the
            // better. One good answer from a path that is failing proves little.
            if (sample == 1) {
                sampleRound(round, entry, 2);
                return;
            }
            // Home wins whenever it is healthy: once both its samples are (the second is
            // sent only after a healthy first), nothing else needs to answer.
            if (entry == 0) {
                endRound(0);
                return;
            }
        } else if (r.health == Health::Dead) {
            hold(entry, holdReasonOf(r));
        }
        if (--m_roundPending <= 0)
            endRound(-1);
    });
}

void EntryController::endRound(int pick)
{
    m_roundRunning = false;
    ++m_round;   // anything of this round still out is dropped
    if (!m_api)
        return;
    const int n = entryCount();
    if (pick < 0 && n > 0 && int(m_samples.size()) == n) {
        // heldDown AFTER this round's healthy answers reached HoldDowns (EntrySample). A
        // door still held for a 401 counts as held after its hold-down time too (spec
        // 5.15 rule 11): it is taken only when no other entry is healthy.
        const qint64 t = now();
        for (int i = 0; i < n; ++i)
            m_samples[size_t(i)].heldDown = m_holds.heldForChoice(i, t);
        pick = pickFailover(m_samples.data(), n).index;
    }
    if (pick < 0) {
        m_api->entryChoiceDone(false);   // no healthy entry: offline, as today
        return;
    }
    if (pick != m_api->activeEntry()) {
        if (callHolds()) {
            // A call started while the entries were checked (D9).
            m_failoverWanted = true;
            m_api->entryChoiceDone(false);
            return;
        }
        switchTo(pick, SwitchReason::Dead);
    }
    m_api->entryChoiceDone(true);
}

// ---- the start race (5.5)

void EntryController::beginStartRace()
{
    // Pinned (5.14), home included: the restore goes where the pin says, no race.
    // On a door already (a re-open): through that door, with no race (rule 17).
    if (!m_api || !m_api->hasDoors() || !automaticChoice() || m_api->activeEntry() != 0)
        return;
    m_raceNetwork = false;
    ++m_raceSeq;
    m_raceDoors = raceDoors(entryCount(), m_holds, m_auth.door());
    m_race.begin(now(), int(m_raceDoors.size()));
    schedule();
}

void EntryController::raceStep(StartRace::Step step)
{
    if (!m_api || step == StartRace::Step::Nothing)
        return;
    const int active = m_api->activeEntry();
    // Spec 5.15 rule 15 (D9): a switch the race decided goes ahead only if the call gate
    // still allows it at this moment. A call may have been accepted while home or the
    // doors were being checked, and Talk ties the call to the session that joined it.
    // Then nothing switches: the race is dropped and runs again when the call ends
    // (onGatesChanged), from what is true then. A dropped start race comes back as a
    // failover round, which checks every entry too.
    int to = -1;
    switch (step) {
    case StartRace::Step::UseDoor:
    case StartRace::Step::ConfirmDoor:
        to = m_race.door();
        break;
    case StartRace::Step::BackHome:
    case StartRace::Step::StayHome:
        to = 0;
        break;
    case StartRace::Step::NoEntry:
        to = (!m_auth.active() && !m_back.onDoor()) ? 0 : -1;   // as the NoEntry case below
        break;
    default:
        break;
    }
    if (to >= 0 && to != active && callHolds()) {
        if (m_raceNetwork)
            m_netRaceWanted = true;
        else
            m_failoverWanted = true;
        m_race = StartRace();
        ++m_raceSeq;
        m_raceNetwork = false;
        emit startRaceEnded();
        schedule();
        return;
    }
    switch (step) {
    case StartRace::Step::Nothing:
        return;
    case StartRace::Step::CheckDoors: {
        const int seq = m_raceSeq;
        for (const int door : m_raceDoors) {
            check(door, raceWhy(), [this, door, seq](const HealthReading &r, qint64 ms) {
                if (seq != m_raceSeq)
                    return;   // a check of an earlier race
                if (r.health == Health::Healthy)
                    m_holds.onHealthy(door);
                else if (r.health == Health::Dead)
                    hold(door, holdReasonOf(r));
                raceStep(m_race.onDoorChecked(door, r.health, ms));
            });
        }
        break;
    }
    case StartRace::Step::UseDoor:
        // Provisional: home's first request stays in flight, and home takes over the
        // moment it answers. The restore sends its GET again through the door. Also the
        // next healthy door after the provisional one failed (rule 18).
        if (active != m_race.door())
            switchTo(m_race.door(), SwitchReason::Startup, /*provisional*/ true);
        break;
    case StartRace::Step::ConfirmDoor:
        if (active != m_race.door())
            switchTo(m_race.door(), SwitchReason::Startup);
        else if (!m_back.onDoor())
            m_back.onLeftHome(now());   // on the provisional door until now: the usual rules from here
        break;
    case StartRace::Step::KeepDoor:
        if (active != 0 && !m_back.onDoor())
            m_back.onLeftHome(now());   // a call holds the provisional door
        break;
    case StartRace::Step::BackHome:
        switchTo(0, SwitchReason::ProvisionalHome);   // at once, no checks, no cooldown
        break;
    case StartRace::Step::StayHome:
        // Home answered after the door the app was sent to failed (rule 18): home at once.
        if (active != 0)
            switchTo(0, SwitchReason::ProvisionalHome);
        break;
    case StartRace::Step::NoEntry:
        if (active != 0 && !m_auth.active() && !m_back.onDoor()) {
            // Left on a provisional door that failed, and home failed too: no door is
            // confirmed, so back to home, as when no door was ever tried. Caused by an
            // answer: the start's cloud/user is not asked again (rule 19). (A door whose
            // 401 cleared through itself is in use already: m_back is on it.)
            switchTo(0, SwitchReason::Startup, false, /*afterAnswer*/ true);
        } else if (active != 0 && !m_back.onDoor()) {
            // On a door whose 401 waits for its probe (rule 18): the probe decides, and
            // home is checked on the usual schedule meanwhile.
            m_back.onLeftHome(now());
        }
        break;
    }
    if (!m_race.running())
        emit startRaceEnded();
    schedule();
}

// ---- back home (5.5)

void EntryController::checkHome()
{
    if (!m_back.checkDue(now()))
        return;
    m_back.onCheckStarted();
    check(0, ProbeWhy::Home, [this](const HealthReading &r, qint64) {
        if (r.health == Health::Healthy)
            m_holds.onHealthy(0);
        if (m_back.onCheckResult(now(), r.health, gates()) == BackHome::Verdict::GoHome && m_api
            && m_api->activeEntry() != 0)
            switchTo(0, SwitchReason::HomeBack);
        schedule();
    });
}

// ---- a network change (5.5)

void EntryController::watchNetwork()
{
    if (m_netWatched)
        return;
    m_netWatched = true;
    // Loaded the first time the account has doors, never before: with home alone
    // nothing new runs. The platform's own backend (networklistmanager on Windows):
    // more than one is deployed, and a choice by feature may take another. Without
    // one, things stay as they were: coming to the front checks home, and the
    // back-home schedule does the rest.
    if (!QNetworkInformation::loadDefaultBackend() || !QNetworkInformation::instance()) {
        qInfo().noquote() << "Entry points: no network-change signal on this system";
        return;
    }
    QNetworkInformation *info = QNetworkInformation::instance();
    qInfo().noquote() << "Entry points: network changes from" << info->backendName();
    // Once loaded the backend stays for the life of the process, also after the doors
    // are gone (sign-out, another account): then its events start nothing.
    connect(info, &QNetworkInformation::reachabilityChanged, this, [this]() {
        if (m_api && m_api->hasDoors())
            m_netSettle.start();
    });
    connect(info, &QNetworkInformation::transportMediumChanged, this, [this]() {
        if (m_api && m_api->hasDoors())
            m_netSettle.start();
    });
}

void EntryController::onNetworkChanged()
{
    if (!m_api || !m_api->hasDoors())
        return;
    // No network at all: every check would fail and hold the entries down for nothing.
    if (QNetworkInformation *info = QNetworkInformation::instance();
        info && info->reachability() == QNetworkInformation::Reachability::Disconnected)
        return;
    qInfo().noquote() << "Entry points: the network changed";
    // A new network may reach what the old one could not: the dead and trusted-domain
    // holds learnt there go (D12). onHealthy leaves a door's 401 hold alone: that is
    // about the door, not the network, and only credentials getting through it end it.
    for (int i = 0; i < entryCount(); ++i)
        m_holds.onHealthy(i);
    // The restore's own race reads home's answer to the restore's cloud/user, and
    // AuthManager waits for it to end (spec 5.15 rules 17 and 19): it goes on and
    // decides by itself, as on Android, with the holds above already gone.
    if (m_race.running() && !m_raceNetwork)
        return;
    // A failover round, or the race of an earlier network change, that runs now was
    // checking the network left behind, and a network change is often what started that
    // round (the old network's misses, beforeOffline). Leaving the change to it kept the
    // old network's holds and ran no race here, so the app said "Connecting…" until the
    // 15 s re-check. Dropped, as Android cancels its round (spec 5.15 rule 20); this
    // network starts again from home below.
    const bool roundDropped = m_roundRunning;
    if (roundDropped) {
        m_roundRunning = false;
        ++m_round;   // anything of that round still out is dropped
        m_roundPending = 0;
    }
    const bool raceDropped = m_race.running();   // the race of an earlier network change
    if (raceDropped) {
        m_race = StartRace();
        ++m_raceSeq;   // its checks still out are dropped
        m_raceNetwork = false;
    }
    // A door's 401 being confirmed stays open and its door keeps its door401 hold (spec
    // 5.15 rule 20): the stop stays on and the probe goes on as before. The move home and
    // the race run all the same; the race never takes that door (raceDoors). Pinned:
    // nothing is chosen (and no round or race ran).
    if (!automaticChoice()) {
        schedule();
        return;
    }
    // D9: no switch while a call rings or runs; the race runs when it ends.
    if (callHolds())
        m_netRaceWanted = true;
    else
        startNetworkRace();
    // ApiClient waited for the dropped round's verdict before saying "offline", as in
    // newList: the next miss asks again. A race whose end someone waits for (AuthManager)
    // and that has no race after it (a call holds it, or no door may race) has ended.
    if (roundDropped)
        m_api->entryChoiceDone(true);
    if (raceDropped && !m_race.running())
        emit startRaceEnded();
    schedule();
}

// Spec 5.15 rule 20: a new network starts again from home. The app goes home at once
// (reason=startup, not planned: no checks, no cooldown), then home's status.php is
// checked at once and, without an answer after 1.5 s, the doors' beside it. A healthy
// door that answers first is used provisionally until home answers (provisional-home)
// or is found dead (the door is confirmed and home held), as in the start race.
// Runs on home too: the old network's verdicts say nothing about this one.
void EntryController::startNetworkRace()
{
    m_netRaceWanted = false;
    if (!m_api || !m_api->hasDoors() || !automaticChoice() || m_race.running() || m_roundRunning)
        return;
    switchTo(0, SwitchReason::Startup);
    m_raceNetwork = true;
    const int seq = ++m_raceSeq;
    m_raceDoors = raceDoors(entryCount(), m_holds, m_auth.door());
    m_race.begin(now(), int(m_raceDoors.size()));
    if (!m_race.running()) {
        // No door a race may take (each one is held for a 401): no race, but home's
        // status.php is still checked for the new network (rule 20). If home is dead,
        // the misses of ordinary requests then start a failover as usual.
        m_raceNetwork = false;
        check(0, ProbeWhy::Network, [this](const HealthReading &r, qint64) {
            if (r.health == Health::Healthy)
                m_holds.onHealthy(0);
            else if (r.health == Health::Dead && !m_holds.isHeld(0, now()))
                hold(0, holdReasonOf(r));
        });
        schedule();
        return;
    }
    check(0, ProbeWhy::Network, [this, seq](const HealthReading &r, qint64) {
        if (seq != m_raceSeq || !m_race.running())
            return;
        if (r.health == Health::Dead) {
            if (!m_holds.isHeld(0, now()))
                hold(0, holdReasonOf(r));
            raceStep(m_race.onHomeFailed());
            return;
        }
        // Healthy, or in maintenance (the server answered: no switch, 5.3).
        if (r.health == Health::Healthy)
            m_holds.onHealthy(0);
        raceStep(m_race.onHomeAnswered(callHolds()));
    });
    schedule();
}

// ---- a 401 through a door (D10)

void EntryController::onUnauthorized(int via)
{
    // A 401 through home with no door's 401 waiting: as today.
    if (via == 0 && !m_auth.active())
        return;
    const bool wasActive = m_auth.active();
    const int door = m_auth.door();
    const int probes = m_auth.probes();
    if (m_auth.on401(via, now()) == DoorAuthCheck::Outcome::Confirmed) {
        endDoorAuth(true, door, probes, via);
        return;
    }
    if (!wasActive && m_auth.active()) {
        // The door may have dropped the Authorization header. Nothing is signed out or
        // deleted: the door is held down, and nothing authenticated leaves but one
        // probe per hold-down until home or a second entry settles it.
        hold(via, HoldReason::Door401);
        startDoorAuth();
        // The start race never takes a door whose 401 is unconfirmed (rule 18).
        if (m_race.provisional() && via == m_race.door())
            raceStep(m_race.onDoorFailed(true));
    }
    schedule();
}

void EntryController::startDoorAuth()
{
    ++m_authSeq;
    m_authProbeMissed = -1;   // a miss of an earlier check says nothing about this one's first probe
    if (m_api)
        m_api->setDoorAuthHold(true);
}

void EntryController::sendDoorAuthProbe()
{
    if (!m_api || !m_auth.probeDue(now()))
        return;
    // An entry whose last probe got no HTTP answer is passed over once. Its hold and
    // the probe's back-off both start at 60 s and double, so they would run out
    // together, and every later probe would go to that same unreachable entry (home,
    // mostly) and never to the door, which may work again.
    HoldDowns holds = m_holds;
    if (m_authProbeMissed >= 0)
        holds.hold(m_authProbeMissed, now(), HoldReason::Dead);
    m_authProbeMissed = -1;
    // Pinned (5.14): the probe goes to the pinned entry only. A success through
    // another one could not move the app off the pin, and every round would send the
    // pinned door's refused requests again, each a failed login against the user's
    // address; this way it waits one hold-down per probe, and never signs out.
    const int target = automaticChoice() ? m_auth.probeTarget(holds, entryCount(), now()) : m_pin;
    m_auth.onProbeSent();
    QNetworkReply *reply = m_api->sendAuthProbe(target);
    // 5 s for the whole probe (spec 5.15 rule 12), as for a health check: Qt's transfer
    // timeout alone restarts with every byte, so a target that trickles its answer would
    // keep the probe, and the next one, waiting far longer. Marked, so this abort reads
    // as no answer (the target is held) and not as the cancel of a sign-out.
    QTimer::singleShot(int(kHealthCheckTimeoutMs), reply, [reply]() {
        reply->setProperty(kProbeTimedOutProperty, true);
        reply->abort();
    });
    const int seq = m_authSeq;
    // By address, not index: a new entry list that still names this entry keeps the
    // check open (newList), and the answer is then read at the entry's new index.
    const QUrl targetUrl = m_api->entries().value(target);
    connect(reply, &QNetworkReply::finished, this, [this, reply, seq, targetUrl]() {
        reply->deleteLater();
        if (!m_api || seq != m_authSeq || !m_auth.active())
            return;   // settled another way meanwhile
        const int via = entryIndexOf(targetUrl, m_api->entries());
        // Stopped at 5 s: no answer, even when its status line had already come.
        const bool timedOut = reply->property(kProbeTimedOutProperty).toBool();
        const bool cancelled = !timedOut && reply->error() == QNetworkReply::OperationCanceledError;
        int status = (cancelled || timedOut) ? 0 : reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        // No HTTP answer through that way in (its 5 s timeout included, spec 5.15 rule
        // 12): dead for now. Held down, and the next probe goes elsewhere (above).
        if (via >= 0 && !cancelled && status == 0) {
            hold(via, HoldReason::Dead);
            m_authProbeMissed = via;
        }
        // An entry the list no longer names settles nothing.
        if (via < 0)
            status = 0;
        const int door = m_auth.door();
        const int probes = m_auth.probes();
        switch (m_auth.onProbeResult(via, status, now())) {
        case DoorAuthCheck::Outcome::Confirmed:
            endDoorAuth(true, door, probes, via);
            break;
        case DoorAuthCheck::Outcome::Cleared:
            endDoorAuth(false, door, probes, via);
            break;
        case DoorAuthCheck::Outcome::Unknown:
            schedule();
            break;
        }
    });
}

void EntryController::liftHeldMove()
{
    // Only the stop a held move kept on: a door's 401 check open again owns it.
    if (!m_api || m_auth.active() || !m_api->doorAuthHold())
        return;
    m_api->setDoorAuthHold(false);
    emit doorAuthSettled(false);
}

void EntryController::endDoorAuth(bool confirmed, int door, int probes, int via)
{
    qInfo().noquote() << door401Line(hostOf(door), confirmed ? hostOf(via) : QString(), probes);
    if (!m_api)
        return;
    if (!confirmed) {
        m_holds.onAuthenticatedOk(via);
        // Spec 5.15 rule 13: the password works through via. When that is another entry
        // than the door that refused it, the app goes there at once, like a failover:
        // no two checks, no transfer gate, no cooldown, since every authenticated
        // request through that door costs a failed login. Only a call defers it (D9).
        // The door keeps its door401 hold. Cleared through the door itself: no switch,
        // and its hold has just ended.
        const int active = m_api->activeEntry();
        if (automaticChoice() && via != door && via != active) {
            if (callHolds()) {
                // The stop stays on until the move, at the call's end (onGatesChanged):
                // lifted now, the app's reload would send the password through the
                // door that refuses it, one failed login each, for the whole call.
                m_moveWanted = m_api->entries().value(via);
                schedule();
                return;
            }
            switchTo(via, SwitchReason::Door401);   // before the stop lifts: see switchTo
        } else if (automaticChoice() && active > 0 && !m_back.onDoor()) {
            m_back.onLeftHome(now());   // staying on a door no race confirmed: the usual rules from here
        }
    }
    // Lifting the stop makes the server reachable again (ApiClient::setDoorAuthHold),
    // the app's "server answers again" edge (rule 8): the outbox and the syncs are
    // kicked there, and main() reloads the lists on doorAuthSettled(false).
    m_api->setDoorAuthHold(false);
    emit doorAuthSettled(confirmed);
    schedule();
}

// ---- gates and the timer

void EntryController::onGatesChanged()
{
    if (!m_api || !m_api->hasDoors())
        return;
    const SwitchGates g = gates();
    const bool callEnded = !callAllowsSwitch(m_lastGates) && callAllowsSwitch(g);
    const bool transferEnded = m_lastGates.transferInFlight && !g.transferInFlight;
    m_lastGates = g;
    if (!callAllowsSwitch(g))
        return;
    // A failover also waits for a door's 401 check (its probe decides where the app
    // goes); the race after a network change does not (spec 5.15 rule 20).
    const bool raceIdle = automaticChoice() && !m_roundRunning && !m_race.running();
    const bool idle = raceIdle && !m_auth.active();
    if (m_netRaceWanted && raceIdle) {
        // A network change during the call: start again from home now (rule 20). That
        // race checks every entry, so a failover or a move held for the call is part of it.
        m_failoverWanted = false;
        const bool moveHeld = m_moveWanted.isValid();
        m_moveWanted = QUrl();
        startNetworkRace();
        if (moveHeld)
            liftHeldMove();
    } else if (m_moveWanted.isValid()) {
        // A door's 401 cleared through another entry during the call (rule 13): the
        // move, then the stop it kept on is lifted.
        const int to = entryIndexOf(m_moveWanted, m_api->entries());
        m_moveWanted = QUrl();
        if (to >= 0) {
            m_failoverWanted = false;   // the entry the password went through is where the app goes
            switchTo(to, SwitchReason::Door401);
        }
        liftHeldMove();
    } else if (m_failoverWanted && idle) {
        m_failoverWanted = false;
        // Held for the call: every entry is checked, the active one too (it may work again).
        startRound(failoverCandidates(entryCount(), -1, m_holds, now()));
    }
    if ((callEnded || transferEnded) && m_back.onDoor())
        m_back.askNow(now());
    schedule();
}

void EntryController::schedule()
{
    if (!m_api || !m_api->hasDoors()) {
        m_wake.stop();
        return;
    }
    const qint64 t = now();
    qint64 at = -1;
    auto earliest = [&at](qint64 x) {
        if (x >= 0 && (at < 0 || x < at))
            at = x;
    };
    earliest(m_race.checkDoorsAtMs());
    if (m_back.onDoor()) {
        const qint64 next = m_back.nextCheckAtMs();
        // A check in flight reports back by itself: never spin on its past due time.
        if (next > t || m_back.checkDue(t))
            earliest(next);
    }
    // The probe's back-off is the policy's own; looking every 2 s is cheap and only
    // while a door's 401 waits.
    if (m_auth.active())
        earliest(m_auth.probeDue(t) ? t : t + 2000);
    if (at < 0) {
        m_wake.stop();
        return;
    }
    m_wake.start(int(qBound<qint64>(0, at - t, 60LL * 60 * 1000)));
}

void EntryController::onWake()
{
    if (!m_api || !m_api->hasDoors())
        return;
    raceStep(m_race.tick(now()));
    if (m_back.checkDue(now()))
        checkHome();
    if (m_auth.probeDue(now()))
        sendDoorAuthProbe();
    schedule();
}
