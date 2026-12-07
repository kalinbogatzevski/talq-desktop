#pragma once

// EntryPointPolicy -- one account, several ways in (#185).
//
// Some networks cannot reach the organisation's Nextcloud for a while (an ISP
// routing fault, a transit filter, a site firewall) while our other POPs are
// reachable from them. Each such POP can run a "door": a reverse proxy that
// forwards to the SAME Nextcloud. This header holds the pure rules for choosing
// which address the app's Nextcloud requests go to: the account's own server
// ("home", always entry 0) or one of the doors the organisation's signed brand
// file lists ("entries", entries 1..n, in list order).
//
// Spec: docs/superpowers/specs/2026-12-07-server-entry-failover-design.md,
// sections 5.3 (the health check), 5.4 (reading what comes back), 5.5 (the
// choice) and 5.8 (URL rules). TalQ for Android follows the same rules; the
// constants, the timings and the [ENTRY] log lines below are the reference for
// both apps, so change them in both or not at all.
//
// The account's server URL never changes: it stays the identity (every key,
// cache, credential, the HPB hello). The active entry is transport only.
//
// With home alone (no "entries", no test override) nothing here runs or
// changes anything: no checks are due, a 502/503/504 is read as today, the
// start race never starts.
//
// Qt Core only, no network, time injected (monotonic milliseconds).
// Test: tests/entry_point_policy_test.cpp (entry-point-policy-test).

#include "core/RestReachabilityPolicy.h"   // talq::ReplyKind

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QtGlobal>

#include <algorithm>
#include <cstddef>
#include <vector>

namespace talq::entry {

// ---- numbers (spec section 10 item 8: change them in both apps)

// GET /status.php through an entry, start to end.
inline constexpr qint64 kHealthCheckTimeoutMs = 5000;
// At start, home's first request runs alone this long before the doors are
// checked beside it (Android's NearestHpb waits the same 1.5 s).
inline constexpr qint64 kStartWaitMs = 1500;
// Among healthy doors the fastest wins, but a door earlier in the list wins when
// it is at most this much slower: list order is the organisation's preference.
inline constexpr qint64 kListOrderPreferenceMs = 100;
// An entry found dead is not chosen for 60 s, doubling with each failure up to 15 min.
inline constexpr qint64 kHoldDownFirstMs = 60 * 1000;
inline constexpr qint64 kHoldDownMaxMs = 15 * 60 * 1000;
// While on a door, home is checked at these times after the app left home (1, 2, 5
// and 10 min), then every kHomeCheckEveryMs after the last of them (25, 40, ... min).
// Times on one clock from leaving home, not gaps: a check made early (askNow) or a
// late result does not move the ones after it.
inline constexpr int kHomeCheckSteps = 4;
inline constexpr qint64 kHomeCheckAtMs[kHomeCheckSteps] = {1 * 60 * 1000, 2 * 60 * 1000, 5 * 60 * 1000,
                                                           10 * 60 * 1000};
inline constexpr qint64 kHomeCheckEveryMs = 15 * 60 * 1000;
// Going home needs this many healthy checks in a row, at least kHomeHealthyGapMs
// apart: one good answer from a path that just failed proves little.
inline constexpr int kHomeHealthyNeeded = 2;
inline constexpr qint64 kHomeHealthyGapMs = 30 * 1000;
// No planned switch (going home) within this of the last planned one. A start-up
// switch and a failover are not planned and start no cooldown.
inline constexpr qint64 kPlannedSwitchCooldownMs = 10 * 60 * 1000;
// status.php answers about 250 bytes; anything far bigger is not that answer.
inline constexpr qsizetype kHealthBodyMax = 64 * 1024;
// status.php is one flat object. A body that nests objects or arrays deeper than this
// is not that answer; TalQ for Android's parser refuses the same, so both apps read a
// hostile body alike (spec 5.15 rule 6).
inline constexpr int kHealthJsonDepthMax = 4;

// ---- the health check (5.3): GET <entry>/status.php, no credentials, no cookies

enum class Health {
    Healthy,      // 200, a JSON object, installed true, maintenance false
    Maintenance,  // 200, installed true, maintenance true: the server answered; never a switch
    Dead,         // anything else: no answer, a timeout, a door's 502, a 200 that is not
                  // that JSON (a captive portal)
};

struct HealthReading {
    Health health = Health::Dead;
    // 400 {"error": "Trusted domain error.", "code": 15}: Nextcloud refused the Host the
    // door sent (lib/OC.php, v35.0.3). Only a misconfigured door gets it in Mode A; it is
    // dead like any other, this only names why in the log.
    bool trustedDomain = false;
};

namespace detail {
// Whether v nests objects and arrays deeper than limit levels: a plain value is 0
// levels, {} or [] is 1. Stops as soon as the limit is passed.
inline bool nestsDeeperThan(const QJsonValue &v, int limit)
{
    if (!v.isObject() && !v.isArray())
        return false;
    if (limit <= 0)
        return true;
    if (v.isObject()) {
        const QJsonObject o = v.toObject();
        for (auto it = o.constBegin(); it != o.constEnd(); ++it) {
            const QJsonValue child = it.value();
            if (nestsDeeperThan(child, limit - 1))
                return true;
        }
        return false;
    }
    const QJsonArray a = v.toArray();
    for (qsizetype i = 0; i < a.size(); ++i) {
        if (nestsDeeperThan(a.at(i), limit - 1))
            return true;
    }
    return false;
}
} // namespace detail

// httpStatus 0 = no HTTP answer (transport or TLS failure, the 5 s timeout).
// Only /status.php names the trusted-domain error (code 15). Every other request
// gets Nextcloud's 400 HTML page for it (lib/OC.php), so a door's 400 on an
// ordinary request is read as CheckEntry and this check names the cause.
inline HealthReading readHealthCheck(int httpStatus, const QByteArray &body)
{
    HealthReading r;
    if (body.size() > kHealthBodyMax)
        return r;
    if (httpStatus == 400) {
        const QJsonValue code = QJsonDocument::fromJson(body).object().value(QStringLiteral("code"));
        r.trustedDomain = code.isDouble() && code.toInt() == 15;
        return r;
    }
    if (httpStatus != 200)
        return r;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return r;
    const QJsonObject o = doc.object();
    if (detail::nestsDeeperThan(QJsonValue(o), kHealthJsonDepthMax))
        return r;
    const QJsonValue installed = o.value(QStringLiteral("installed"));
    const QJsonValue maintenance = o.value(QStringLiteral("maintenance"));
    // Real booleans only: a page that merely has these words is not Nextcloud's answer.
    if (!installed.isBool() || !maintenance.isBool() || !installed.toBool())
        return r;
    r.health = maintenance.toBool() ? Health::Maintenance : Health::Healthy;
    return r;
}

// ---- reading an ordinary reply on the active entry (5.4)

enum class Reading {
    Ignore,            // cancelled by us: says nothing about any entry
    Reachable,         // the server answered (any other status): as today
    Miss,              // no answer at all: a miss as today; before "offline" the entry choice runs
    AskProbe,          // sent, then timed out (Talk holds some requests 90 s): never switches by
                       // itself; the /status.php probe decides, as today
    CheckEntry,        // 502/503/504 with doors listed: maybe the door's own answer. Or a 400 through
                       // a door: a door that sends its own Host gets Nextcloud's 400 on EVERY request
                       // (spec 5.4, "Trusted domain"). Health-check this entry at once: healthy = the
                       // server's own answer, nothing changes; dead = hold it down (holdReasonOf) and
                       // fail over. A real 400 from Talk also asks for a check, so the caller keeps
                       // at most one check in flight per entry.
    Unauthorized,      // 401 through home: as today
    DoorUnauthorized,  // 401 through a door: maybe the door dropped Authorization. No sign-out, no
                       // wipe; hold the door down and confirm elsewhere first (DoorAuthCheck, D10)
};

// kind: the reply as ApiClient maps it for RestReachabilityPolicy. viaDoor: it was
// sent through an entry other than home. hasDoors: the entry list has more than
// home. Without doors a 502/503/504 stays "reachable", exactly as today, and so
// does a 400 through home (home always gets its own Host).
inline Reading readReply(ReplyKind kind, int httpStatus, bool viaDoor, bool hasDoors)
{
    switch (kind) {
    case ReplyKind::Cancelled:
        return Reading::Ignore;
    case ReplyKind::TransportFailure:
        return Reading::Miss;
    case ReplyKind::TransferTimeout:
        return Reading::AskProbe;
    case ReplyKind::HttpAnswered:
        break;
    }
    if (httpStatus == 401)
        return viaDoor ? Reading::DoorUnauthorized : Reading::Unauthorized;
    if (viaDoor && httpStatus == 400)
        return Reading::CheckEntry;
    if ((hasDoors || viaDoor) && (httpStatus == 502 || httpStatus == 503 || httpStatus == 504))
        return Reading::CheckEntry;
    return Reading::Reachable;
}

// ---- hold-down (5.5)

enum class HoldReason {
    Dead,           // its health check said dead
    TrustedDomain,  // its status.php said "Trusted domain error" (a misconfigured door)
    Door401,        // a 401 came back through it (D10); only an authenticated success ends it
};

// Why a health check that said Dead holds the entry down, for the [ENTRY] held line.
inline HoldReason holdReasonOf(const HealthReading &r)
{
    return r.trustedDomain ? HoldReason::TrustedDomain : HoldReason::Dead;
}

inline const char *holdReasonText(HoldReason r)
{
    switch (r) {
    case HoldReason::Dead:          return "dead";
    case HoldReason::TrustedDomain: return "trusted-domain";
    case HoldReason::Door401:       return "door401";
    }
    return "?";
}

// Per entry (index as in the entry list). Kept in memory only (D12); reset it when
// the entry list changes or the network changes.
class HoldDowns {
public:
    explicit HoldDowns(int entries = 0) { reset(entries); }

    void reset(int entries) { m_e.assign(size_t(std::max(entries, 0)), Entry{}); }
    int size() const { return int(m_e.size()); }

    // Entry i failed again. Returns how long it is held, for the [ENTRY] held line.
    qint64 hold(int i, qint64 nowMs, HoldReason why)
    {
        if (!valid(i))
            return 0;
        Entry &e = m_e[size_t(i)];
        qint64 ms = kHoldDownFirstMs;
        for (int k = 0; k < e.failures && ms < kHoldDownMaxMs; ++k)
            ms *= 2;
        ms = std::min(ms, kHoldDownMaxMs);
        // A door that answered 401 stays a door-401 case until credentials pass it,
        // even when it later also looks dead.
        if (!(e.failures > 0 && e.reason == HoldReason::Door401))
            e.reason = why;
        if (e.failures < 64)
            ++e.failures;
        e.until = nowMs + ms;
        return ms;
    }

    // A healthy /status.php through i ends its hold and its doubling. Not for a
    // door-401 hold: status.php carries no credentials, so it cannot show that the
    // door passes them.
    void onHealthy(int i)
    {
        if (!valid(i))
            return;
        Entry &e = m_e[size_t(i)];
        if (e.failures > 0 && e.reason == HoldReason::Door401)
            return;
        e = Entry{};
    }

    // An authenticated request through i got a real answer: every hold on it ends.
    void onAuthenticatedOk(int i)
    {
        if (valid(i))
            m_e[size_t(i)] = Entry{};
    }

    bool isHeld(int i, qint64 nowMs) const
    {
        return valid(i) && m_e[size_t(i)].failures > 0 && nowMs < m_e[size_t(i)].until;
    }
    bool heldFor401(int i) const
    {
        return valid(i) && m_e[size_t(i)].failures > 0 && m_e[size_t(i)].reason == HoldReason::Door401;
    }
    // Held, for choosing where to go (spec 5.15 rules 11 and 12): held down now, or a door
    // that answered 401 and has let no authenticated request through since. That second
    // hold outlives its hold-down time, because only an authenticated 2xx through the door
    // ends it: until then the door may still strip the password, and each authenticated
    // request through it costs a failed login. So the failover pick takes it only when no
    // other entry is healthy, a race never takes it, and the 401 probe passes it over.
    bool heldForChoice(int i, qint64 nowMs) const { return isHeld(i, nowMs) || heldFor401(i); }

    // The entry list changed (spec 5.15 rule 3): holds are kept by host, not by list
    // position. oldToNew[i] is entry i's index in the new list, -1 when it is gone; a
    // gone entry's hold goes with it, and a new entry starts unheld.
    void remap(const std::vector<int> &oldToNew, int newCount)
    {
        std::vector<Entry> next(size_t(std::max(newCount, 0)));
        for (size_t i = 0; i < m_e.size() && i < oldToNew.size(); ++i) {
            const int to = oldToNew[i];
            if (to >= 0 && to < newCount)
                next[size_t(to)] = m_e[i];
        }
        m_e = std::move(next);
    }

private:
    struct Entry {
        int failures = 0;   // since the last healthy check; 0 = no hold
        qint64 until = 0;
        HoldReason reason = HoldReason::Dead;
    };
    bool valid(int i) const { return i >= 0 && i < int(m_e.size()); }

    std::vector<Entry> m_e;
};

// ---- gates

// What the caller reads at the moment of asking.
struct SwitchGates {
    bool callBusy = false;            // a call of ours rings, connects or runs
    bool joinBeforeCallJoin = false;  // a room join is waiting for its call join
    bool transferInFlight = false;    // an upload or a download is running
};

// D9: Talk ties a call to the PHP session that joined the room, so no switch of any
// kind while a call rings or runs, or between a room join and its call join. The
// call itself runs on HPB and media, which fail over by themselves.
inline bool callAllowsSwitch(const SwitchGates &g) { return !g.callBusy && !g.joinBeforeCallJoin; }

// A failover away from a dead entry: the call gate only. No cooldown, and a
// transfer on a dead entry is failing anyway. A failover the gate refuses runs when
// the call ends.
inline bool mayFailover(const SwitchGates &g) { return callAllowsSwitch(g); }

// ---- failover during a session (5.5)

// Which entries a failover checks (spec 5.15 rule 11): every entry but the active
// (dead) one, held ones too, listed after the others. A held entry that checks healthy
// loses a dead or trusted-domain hold before the pick, so a home that has recovered
// wins the round even while its hold-down runs; pickFailover takes an entry that is
// still held only when no other one is healthy. Home alone: nothing.
inline std::vector<int> failoverCandidates(int entryCount, int active, const HoldDowns &holds, qint64 nowMs)
{
    std::vector<int> unheld, held;
    for (int i = 0; i < entryCount; ++i) {
        if (i == active)
            continue;
        (holds.heldForChoice(i, nowMs) ? held : unheld).push_back(i);
    }
    unheld.insert(unheld.end(), held.begin(), held.end());
    return unheld;
}

// The doors a race checks, at start and after a network change (spec 5.15 rules 11, 18
// and 20): every door, held ones too (a healthy check ends a dead or trusted-domain
// hold), but never one still held for a 401, nor the door whose 401 is being confirmed
// now (authDoor, -1 when none; a check can be open with no hold, as none is made while
// the device has no network at all). A race never takes such a door: it would carry the
// password to a door that may strip it.
inline std::vector<int> raceDoors(int entryCount, const HoldDowns &holds, int authDoor)
{
    std::vector<int> out;
    for (int i = 1; i < entryCount; ++i) {
        if (i != authDoor && !holds.heldFor401(i))
            out.push_back(i);
    }
    return out;
}

// One entry's checks during a failover: two samples, the second right after the
// first answers.
struct EntrySample {
    Health health = Health::Dead;  // the worst landed sample
    qint64 bestMs = -1;            // the lowest healthy round trip, -1 = none
    int samples = 0;               // checks landed; 0 = not checked (the dead active entry)
    bool heldDown = false;         // HoldDowns::heldForChoice, read AFTER this round's healthy
                                   // results went to HoldDowns::onHealthy (else a home that
                                   // just recovered still counts as held and loses to a door)
};

inline void addSample(EntrySample &s, Health h, qint64 ms)
{
    auto badness = [](Health x) { return x == Health::Healthy ? 0 : x == Health::Maintenance ? 1 : 2; };
    if (s.samples == 0 || badness(h) > badness(s.health))
        s.health = h;
    if (h == Health::Healthy && ms >= 0 && (s.bestMs < 0 || ms < s.bestMs))
        s.bestMs = ms;
    ++s.samples;
}

struct FailoverPick {
    int index = -1;   // the entry to go on with; -1 = none healthy (offline, as today)
    qint64 ms = -1;
};

// samples[i] is entry i (0 = home). Home wins whenever it is healthy. Among healthy
// doors the lowest end-to-end time wins (the /status.php round trip, which includes
// the door's own leg to the server: a near door is not a fast way in when its leg
// is long), and the EARLIEST listed door within kListOrderPreferenceMs of that time
// is taken. Held-down entries count only when no other entry is healthy.
// Every entry gets two samples, home too (spec 5.15 rule 14): the caller may end the
// round on home once both of home's samples are healthy; a door is taken only once
// every check has ended.
inline FailoverPick pickFailover(const EntrySample *s, int n)
{
    auto timeOf = [](const EntrySample &e) { return e.bestMs >= 0 ? e.bestMs : kHealthCheckTimeoutMs; };
    for (int pass = 0; pass < 2; ++pass) {
        const bool held = pass == 1;
        auto eligible = [&](int i) {
            return s[i].samples > 0 && s[i].health == Health::Healthy && s[i].heldDown == held;
        };
        if (n > 0 && eligible(0))
            return {0, s[0].bestMs};
        bool any = false;
        qint64 fastest = 0;
        for (int i = 1; i < n; ++i) {
            if (eligible(i) && (!any || timeOf(s[i]) < fastest)) {
                fastest = timeOf(s[i]);
                any = true;
            }
        }
        if (!any)
            continue;
        for (int i = 1; i < n; ++i) {
            if (eligible(i) && timeOf(s[i]) <= fastest + kListOrderPreferenceMs)
                return {i, s[i].bestMs};
        }
    }
    return {};
}

// ---- the start race (5.5): at start (restore) and after a network change

// Home's first request goes out as today; no extra round trip on a healthy network.
// When it has no answer after kStartWaitMs the doors are checked beside it (home's
// request is NOT cancelled). A healthy door that answers first is used
// PROVISIONALLY: home's request stays in flight, and home takes over the moment it
// answers. Waiting for home to fail instead would cost the whole timeout on exactly
// the networks this is for: a filtered path times out, it is not refused.
// A start-up switch is not planned: it starts no cooldown.
//
// The provisional door gets the restore's request again, and its answer counts (spec
// 5.15 rule 18): no answer, a dead gateway answer or a 403 means that door cannot be
// used from here, and the next healthy door is tried (failover order, pickFailover);
// a 401 is a door 401 (DoorAuthCheck), and then no door is taken by the race at all:
// the D10 probe decides, so a door whose 401 is unconfirmed is never confirmed here.
// After a network change (5.15 rule 20) the same race runs with home's status.php as
// home's request.
class StartRace {
public:
    enum class Step {
        Nothing,      // keep waiting
        CheckDoors,   // start every door's health check now; home's request stays in flight
        UseDoor,      // door() is to be used PROVISIONALLY (the first healthy door, or the next
                      // one after the provisional door failed): send home's GET again through
                      // it. Log: switch reason=startup
        ConfirmDoor,  // home failed: door() is the active entry; failover and back-home rules from here
        KeepDoor,     // home answered, but a call holds us on the provisional door: it stays,
                      // and the back-home rules apply from here
        BackHome,     // home answered while the door was provisional: home at once, no checks, no
                      // cooldown. Log: switch reason=provisional-home
        StayHome,     // home answered first: nothing changes (if a door that failed left the app
                      // on it, the caller goes home, reason=provisional-home)
        NoEntry,      // home failed and no door can be taken: offline, as today
    };

    // Home's first request just left. doorCount: the doors the caller will check.
    // With none the race never starts and every step is Nothing, as today.
    void begin(qint64 nowMs, int doorCount)
    {
        *this = StartRace();
        if (doorCount <= 0)
            return;
        m_state = State::Waiting;
        m_startedAt = nowMs;
        m_pending = doorCount;
    }

    bool running() const
    {
        return m_state == State::Waiting || m_state == State::Checking || m_state == State::Provisional;
    }
    bool provisional() const { return m_state == State::Provisional; }
    int door() const { return m_door; }
    // When tick() starts the door checks; -1 when it will not (for the caller's timer).
    qint64 checkDoorsAtMs() const { return m_state == State::Waiting ? m_startedAt + kStartWaitMs : -1; }

    Step tick(qint64 nowMs)
    {
        if (m_state != State::Waiting || nowMs - m_startedAt < kStartWaitMs)
            return Step::Nothing;
        m_state = State::Checking;
        return Step::CheckDoors;
    }

    // Home answered: any HTTP status but 502/503/504, or one of those whose health
    // check then said Healthy or Maintenance. callHolds: a call rings or runs, or a
    // room join waits for its call join (callAllowsSwitch false).
    Step onHomeAnswered(bool callHolds)
    {
        switch (m_state) {
        case State::Waiting:
        case State::Checking:
            m_state = State::DoneHome;
            return Step::StayHome;
        case State::Provisional:
            if (callHolds) {
                m_state = State::DoneDoor;
                return Step::KeepDoor;
            }
            m_state = State::DoneHome;
            return Step::BackHome;
        default:
            return Step::Nothing;
        }
    }

    // Home's request failed: a transport failure, its own timeout, or a 502/503/504
    // whose health check said Dead.
    Step onHomeFailed()
    {
        switch (m_state) {
        case State::Waiting:
            // Home has failed: no reason to wait out the 1.5 s.
            m_homeFailed = true;
            m_state = State::Checking;
            return Step::CheckDoors;
        case State::Checking:
            m_homeFailed = true;
            // Doors still being checked may yet answer, unless a door's 401 stopped the
            // race taking any door.
            if (m_pending <= 0 || m_doorsBlocked) {
                m_state = State::DoneNone;
                return Step::NoEntry;
            }
            return Step::Nothing;
        case State::Provisional:
            m_state = State::DoneDoor;
            return Step::ConfirmDoor;
        default:
            return Step::Nothing;
        }
    }

    // A door's health check ended (each door reports once). The first healthy door
    // wins; a healthy result that lands while another door is provisional is kept,
    // for when that door fails. Nothing changes once the race is decided.
    // ms: the check's round trip, for the order among several healthy doors.
    Step onDoorChecked(int doorIndex, Health h, qint64 ms = -1)
    {
        if (m_state != State::Checking && m_state != State::Provisional)
            return Step::Nothing;
        if (m_pending > 0)
            --m_pending;
        if (h == Health::Healthy)
            m_healthy.push_back({doorIndex, ms});
        if (m_state == State::Provisional)
            return Step::Nothing;
        if (h == Health::Healthy && !m_doorsBlocked) {
            m_door = doorIndex;
            if (m_homeFailed) {
                m_state = State::DoneDoor;
                return Step::ConfirmDoor;
            }
            m_state = State::Provisional;
            return Step::UseDoor;
        }
        if (m_pending <= 0 && m_homeFailed) {
            m_state = State::DoneNone;
            return Step::NoEntry;
        }
        return Step::Nothing;
    }

    // The provisional door's own answer to the re-sent request says it cannot be used:
    // no answer, a 502/503/504 whose check said dead, or a 403 (refused401 false); or a
    // 401 (refused401 true). The caller holds that door. After a 401 no door is taken
    // by the race (the D10 probe decides); otherwise the next healthy door is used, and
    // with none left the race waits for home.
    Step onDoorFailed(bool refused401)
    {
        if (m_state != State::Provisional)
            return Step::Nothing;
        for (size_t i = 0; i < m_healthy.size(); ++i) {
            if (m_healthy[i].door == m_door) {
                m_healthy.erase(m_healthy.begin() + std::ptrdiff_t(i));
                break;
            }
        }
        m_door = -1;
        m_state = State::Checking;
        if (refused401) {
            m_doorsBlocked = true;
            return Step::Nothing;
        }
        const int next = nextHealthyDoor();
        if (next < 0)
            return Step::Nothing;
        m_door = next;
        m_state = State::Provisional;
        return Step::UseDoor;
    }

private:
    enum class State { Idle, Waiting, Checking, Provisional, DoneHome, DoneDoor, DoneNone };
    struct HealthyDoor {
        int door = -1;
        qint64 ms = -1;
    };

    // The healthy doors not tried yet, in failover order (pickFailover: the fastest,
    // or an earlier-listed one within kListOrderPreferenceMs of it). -1 when none.
    int nextHealthyDoor() const
    {
        int n = 0;
        for (const HealthyDoor &d : m_healthy)
            n = std::max(n, d.door + 1);
        if (n <= 1)
            return -1;
        std::vector<EntrySample> s(static_cast<size_t>(n));
        for (const HealthyDoor &d : m_healthy) {
            if (d.door > 0)
                addSample(s[size_t(d.door)], Health::Healthy, d.ms);
        }
        return pickFailover(s.data(), n).index;
    }

    State m_state = State::Idle;
    qint64 m_startedAt = 0;
    int m_pending = 0;
    int m_door = -1;
    bool m_homeFailed = false;
    bool m_doorsBlocked = false;           // a door's 401 came first: the race takes no door
    std::vector<HealthyDoor> m_healthy;    // doors that checked healthy and have not failed
};

// ---- back home (5.5): while on a door after a confirmed start-up switch or a failover

// Home is checked 1, 2, 5 and 10 min after the app left home, then every 15 min (25,
// 40, ... min); askNow() checks at once (the app came to the front, or a gate
// that held a wanted switch opened). After a healthy check the next one follows
// kHomeHealthyGapMs later, and two healthy checks in a row at least that far apart
// send the app home, but only when no call rings or runs, no room join waits for its
// call join, no transfer is in flight and the last planned switch (a previous
// GoHome) is at least 10 min ago. A dead check restarts the count; the next check is
// the next time on the schedule.
class BackHome {
public:
    enum class Verdict { Stay, GoHome };

    // Now on a door: home's first check in 1 min.
    void onLeftHome(qint64 nowMs)
    {
        m_onDoor = true;
        m_inFlight = false;
        m_streak = 0;
        m_leftAt = nowMs;
        m_nextAt = nextMarkAfter(nowMs);
    }

    // Back on home. planned: this policy's GoHome was carried out (starts the 10 min
    // cooldown). Giving up a provisional door at start is not planned.
    void onWentHome(qint64 nowMs, bool planned)
    {
        m_onDoor = false;
        m_inFlight = false;
        m_streak = 0;
        if (planned) {
            m_lastPlannedAt = nowMs;
            m_havePlanned = true;
        }
    }

    bool onDoor() const { return m_onDoor; }
    bool checkDue(qint64 nowMs) const { return m_onDoor && !m_inFlight && nowMs >= m_nextAt; }
    // For the caller's timer; -1 when not on a door.
    qint64 nextCheckAtMs() const { return m_onDoor ? m_nextAt : -1; }

    void askNow(qint64 nowMs)
    {
        if (m_onDoor)
            m_nextAt = std::min(m_nextAt, nowMs);
    }
    void onCheckStarted() { m_inFlight = m_onDoor; }

    Verdict onCheckResult(qint64 nowMs, Health h, const SwitchGates &g)
    {
        if (!m_onDoor)
            return Verdict::Stay;
        m_inFlight = false;
        if (h != Health::Healthy) {
            m_streak = 0;
            m_nextAt = nextMarkAfter(nowMs);
            return Verdict::Stay;
        }
        // A healthy check sooner than kHomeHealthyGapMs after the last counted one does
        // not count again (it keeps the streak, it is no new evidence).
        if (m_streak == 0 || nowMs - m_lastHealthyAt >= kHomeHealthyGapMs) {
            ++m_streak;
            m_lastHealthyAt = nowMs;
        }
        if (m_streak < kHomeHealthyNeeded) {
            m_nextAt = m_lastHealthyAt + kHomeHealthyGapMs;
            return Verdict::Stay;
        }
        if (mayGoHome(nowMs, g))
            return Verdict::GoHome;
        if (callAllowsSwitch(g) && !g.transferInFlight)
            m_nextAt = m_lastPlannedAt + kPlannedSwitchCooldownMs;   // only the cooldown holds it
        else
            m_nextAt = nextMarkAfter(nowMs);   // and askNow() when the call or the transfer ends
        return Verdict::Stay;
    }

    bool mayGoHome(qint64 nowMs, const SwitchGates &g) const
    {
        return callAllowsSwitch(g) && !g.transferInFlight && !inCooldown(nowMs);
    }
    bool inCooldown(qint64 nowMs) const
    {
        return m_havePlanned && nowMs - m_lastPlannedAt < kPlannedSwitchCooldownMs;
    }

private:
    // The first scheduled check strictly after nowMs, on the clock from leaving home.
    qint64 nextMarkAfter(qint64 nowMs) const
    {
        for (const qint64 at : kHomeCheckAtMs) {
            if (m_leftAt + at > nowMs)
                return m_leftAt + at;
        }
        const qint64 last = m_leftAt + kHomeCheckAtMs[kHomeCheckSteps - 1];
        return last + ((nowMs - last) / kHomeCheckEveryMs + 1) * kHomeCheckEveryMs;
    }

    bool m_onDoor = false;
    bool m_inFlight = false;
    qint64 m_leftAt = 0;
    int m_streak = 0;
    qint64 m_nextAt = 0;
    qint64 m_lastHealthyAt = 0;
    qint64 m_lastPlannedAt = 0;
    bool m_havePlanned = false;
};

// ---- a 401 through a door (D10)

// A door that drops the Authorization header gets Nextcloud's real 401, and TalQ for
// Android signs out and wipes on a 401 at restore. So a door's 401 never signs out
// or deletes anything until home or a SECOND entry confirms it; a 401 through the
// same door never does. Until then the app sends no authenticated request on any
// entry except ONE probe (GET cloud/user) per hold-down: every 401 also counts as a
// failed login against the user's IP (behind a shared NAT, against the whole office).
class DoorAuthCheck {
public:
    enum class Outcome {
        Unknown,    // nothing settled: authenticated traffic keeps waiting
        Confirmed,  // a 401 from home or a second entry: the password is refused; as today
        Cleared,    // an authenticated request got a real answer: the password works
    };

    // Authenticated traffic waits (the probe aside) while this is true.
    bool active() const { return m_active; }
    int door() const { return m_door; }
    // The entry list changed and still lists the door, now at index door (spec 5.15
    // rule 3): the check goes on as it was.
    void moveDoor(int door)
    {
        if (m_active)
            m_door = door;
    }
    // Probes sent since the check began (for the [ENTRY] door401 line).
    int probes() const { return m_probes; }

    // A 401 came back through entry via (0 = home) on an ordinary request.
    Outcome on401(int via, qint64 nowMs)
    {
        if (via == 0) {
            end();
            return Outcome::Confirmed;   // through home: as today
        }
        if (!m_active) {
            m_active = true;
            m_door = via;
            m_probes = 0;
            m_probeInFlight = false;
            m_waitMs = kHoldDownFirstMs;
            m_nextProbeAt = nowMs;       // the first probe may go at once
            return Outcome::Unknown;
        }
        if (via != m_door) {
            end();
            return Outcome::Confirmed;   // a second entry says the same
        }
        return Outcome::Unknown;         // the same door again: requests already in flight
    }

    // An authenticated request through any entry got a 2xx answer. Only a 2xx shows
    // the password works: a 429 (the brute-force throttle), a 403, a 500 or a door's
    // 400 does not, and must not reopen authenticated traffic.
    Outcome onAuthenticatedOk()
    {
        if (!m_active)
            return Outcome::Unknown;
        end();
        return Outcome::Cleared;
    }

    bool probeDue(qint64 nowMs) const { return m_active && !m_probeInFlight && nowMs >= m_nextProbeAt; }

    // Where the probe goes: home unless it is held down, else another door that is not,
    // else the same door. A door still held for an earlier 401 (heldForChoice) is passed
    // over even once its hold-down time has run out: if it strips the password too, its
    // 401 would read as a second entry confirming this one, and sign the user out.
    int probeTarget(const HoldDowns &holds, int entryCount, qint64 nowMs) const
    {
        if (!holds.heldForChoice(0, nowMs))
            return 0;
        for (int i = 1; i < entryCount; ++i) {
            if (i != m_door && !holds.heldForChoice(i, nowMs))
                return i;
        }
        return m_door;
    }

    void onProbeSent()
    {
        if (!m_active)
            return;
        m_probeInFlight = true;
        ++m_probes;
    }

    // The probe through entry via ended. httpStatus 0 = no answer (or its timeout).
    Outcome onProbeResult(int via, int httpStatus, qint64 nowMs)
    {
        if (!m_active)
            return Outcome::Unknown;
        m_probeInFlight = false;
        if (httpStatus == 401) {
            const Outcome o = on401(via, nowMs);
            if (o == Outcome::Unknown)
                backOff(nowMs);   // the same door: never confirms; wait one more hold-down
            return o;
        }
        if (httpStatus >= 200 && httpStatus < 300)
            return onAuthenticatedOk();
        // No answer, a gateway status, or any other refusal (429, 403, 500): settles
        // nothing; wait one more hold-down.
        backOff(nowMs);
        return Outcome::Unknown;
    }

private:
    void end()
    {
        m_active = false;
        m_door = -1;
        m_probeInFlight = false;
    }
    void backOff(qint64 nowMs)
    {
        m_nextProbeAt = nowMs + m_waitMs;
        m_waitMs = std::min(m_waitMs * 2, kHoldDownMaxMs);
    }

    bool m_active = false;
    int m_door = -1;
    int m_probes = 0;
    bool m_probeInFlight = false;
    qint64 m_waitMs = kHoldDownFirstMs;
    qint64 m_nextProbeAt = 0;
};

// ---- URL rules (5.8). entries[0] is home (the canonical server), then the doors.

inline int defaultPortFor(const QString &scheme)
{
    if (scheme == QLatin1String("https") || scheme == QLatin1String("wss"))
        return 443;
    if (scheme == QLatin1String("http") || scheme == QLatin1String("ws"))
        return 80;
    return -1;
}

// Same scheme, host and port (the scheme's default when none is written). A URL with
// a user part never matches: it is neither rewritten nor given credentials.
inline bool sameOrigin(const QUrl &a, const QUrl &b)
{
    if (!a.isValid() || !b.isValid() || a.isRelative() || b.isRelative())
        return false;
    if (!a.userInfo().isEmpty() || !b.userInfo().isEmpty())
        return false;
    const QString scheme = a.scheme().toLower();
    if (scheme != b.scheme().toLower())
        return false;
    if (a.host().isEmpty() || a.host().compare(b.host(), Qt::CaseInsensitive) != 0)
        return false;
    const int port = defaultPortFor(scheme);
    return a.port(port) == b.port(port);
}

// The listed entry whose origin url has (0 = home), -1 when none.
inline int entryIndexOf(const QUrl &url, const QList<QUrl> &entries)
{
    for (qsizetype i = 0; i < entries.size(); ++i) {
        if (sameOrigin(url, entries.at(i)))
            return int(i);
    }
    return -1;
}

// C1/C2: the app password goes to home and the listed entries only (signed brand
// data), never to a host learned from an answer, a redirect, a link or typed text.
inline bool mayCarryCredentials(const QUrl &url, const QList<QUrl> &entries)
{
    return entryIndexOf(url, entries) >= 0;
}

namespace detail {
inline QUrl withOriginOf(const QUrl &url, const QUrl &origin)
{
    QUrl out(url);
    out.setScheme(origin.scheme());
    out.setHost(origin.host());
    out.setPort(origin.port());   // the entry's own port; -1 = the scheme's default
    return out;
}
} // namespace detail

// U1: a request aimed exactly at home's origin goes to the active entry's origin
// (path, query, headers and body stay). Anything else (HPB, TURN, ERP, CTI, update
// and brand sources, links for people) is left as it is.
inline QUrl toActive(const QUrl &url, const QList<QUrl> &entries, int active)
{
    if (entries.isEmpty() || active <= 0 || active >= entries.size())
        return url;
    if (!sameOrigin(url, entries.first()))
        return url;
    return detail::withOriginOf(url, entries.at(active));
}

// U3: an address on a listed door's origin, as home's. For every reply URL
// (reply->url() carries the entry after the rewrite) and any absolute URL a door
// put in an answer. Anything else is returned unchanged.
inline QUrl toCanonical(const QUrl &url, const QList<QUrl> &entries)
{
    const int i = entryIndexOf(url, entries);
    if (i <= 0)
        return url;
    return detail::withOriginOf(url, entries.first());
}

struct RedirectTarget {
    QUrl url;             // absolute; home's origin when it named home or a listed door
    bool listed = false;  // false: another host (or http), never followed with credentials
};

// U4: a Location answered to requestUrl (which carries the entry it was sent to),
// resolved against it, then mapped to home's origin when it names home or a listed
// door, so U1 sends it on to the active entry.
inline RedirectTarget mapRedirect(const QUrl &requestUrl, const QUrl &location, const QList<QUrl> &entries)
{
    const QUrl target = requestUrl.resolved(location);
    if (entryIndexOf(target, entries) < 0)
        return {target, false};
    return {toCanonical(target, entries), true};
}

// ---- the gate (5.2)

namespace detail {
inline QString pathWithoutTrailingSlash(QString path)
{
    while (path.endsWith(u'/'))
        path.chop(1);
    return path;
}

// https, the same host and port, and the same path.
inline bool sameServerAddress(const QString &a, const QString &b)
{
    const QUrl ua(a);
    const QUrl ub(b);
    if (ua.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) != 0)
        return false;
    return sameOrigin(ua, ub) && pathWithoutTrailingSlash(ua.path()) == pathWithoutTrailingSlash(ub.path());
}
} // namespace detail

// The account's entry list: home (the account's own server) first, then the
// organisation's doors, but ONLY while the account's server is the organisation's
// server (https, same host, port and path), as TalQHpb::organisationPool gates the
// HPB pool: the app password must never reach the doors of another server.
// orgEntries: ONLY the doors the user has accepted (TalQOrg::entries(), as
// TalQEntry::organisationEntryList passes them), never the brand file's raw
// "entries" list: a door the file adds is not used before the user's tap (D6).
// They are validated (talq::org::parseBrandPayload). An empty account gives an
// empty list.
inline QStringList entryList(const QString &accountServer, const QString &orgServer, const QStringList &orgEntries)
{
    if (accountServer.isEmpty())
        return {};
    QStringList out{accountServer};
    if (!orgEntries.isEmpty() && detail::sameServerAddress(accountServer, orgServer))
        out += orgEntries;
    return out;
}

// ---- log lines (5.12): greppable, the same text in both apps

enum class ProbeWhy { Startup, Failover, Home, Network };
// Door401: the move to the entry that carried the password after a door's 401
// cleared there (spec 5.15 rules 13 and 25).
enum class SwitchReason { Dead, HomeBack, Startup, ProvisionalHome, Door401 };

inline const char *probeWhyText(ProbeWhy w)
{
    switch (w) {
    case ProbeWhy::Startup:  return "startup";
    case ProbeWhy::Failover: return "failover";
    case ProbeWhy::Home:     return "home";
    case ProbeWhy::Network:  return "network";
    }
    return "?";
}

inline const char *switchReasonText(SwitchReason r)
{
    switch (r) {
    case SwitchReason::Dead:            return "dead";
    case SwitchReason::HomeBack:        return "home-back";
    case SwitchReason::Startup:         return "startup";
    case SwitchReason::ProvisionalHome: return "provisional-home";
    case SwitchReason::Door401:         return "door401";
    }
    return "?";
}

// An entry's host as the log names it: the host, and the port when it is not the
// scheme's default.
inline QString logHost(const QUrl &entry)
{
    const int port = entry.port(defaultPortFor(entry.scheme().toLower()));
    if (port < 0 || port == defaultPortFor(entry.scheme().toLower()))
        return entry.host();
    return entry.host() + QLatin1Char(':') + QString::number(port);
}

// [ENTRY] probe host=<h> ok=<0|1> ms=<n> why=<startup|failover|home|network>
inline QString probeLine(const QString &host, bool ok, qint64 ms, ProbeWhy why)
{
    return QStringLiteral("[ENTRY] probe host=%1 ok=%2 ms=%3 why=%4")
        .arg(host, QString::number(ok ? 1 : 0), QString::number(ms), QString::fromLatin1(probeWhyText(why)));
}

// [ENTRY] switch from=<h> to=<h> reason=<dead|home-back|startup|provisional-home|door401>
inline QString switchLine(const QString &from, const QString &to, SwitchReason reason)
{
    return QStringLiteral("[ENTRY] switch from=%1 to=%2 reason=%3")
        .arg(from, to, QString::fromLatin1(switchReasonText(reason)));
}

// [ENTRY] held host=<h> forMs=<n> reason=<dead|trusted-domain|door401>
inline QString heldLine(const QString &host, qint64 forMs, HoldReason reason)
{
    return QStringLiteral("[ENTRY] held host=%1 forMs=%2 reason=%3")
        .arg(host, QString::number(forMs), QString::fromLatin1(holdReasonText(reason)));
}

// [ENTRY] door401 host=<h> confirmedVia=<h|none> probes=<n>
inline QString door401Line(const QString &host, const QString &confirmedVia, int probes)
{
    return QStringLiteral("[ENTRY] door401 host=%1 confirmedVia=%2 probes=%3")
        .arg(host, confirmedVia.isEmpty() ? QStringLiteral("none") : confirmedVia, QString::number(probes));
}


// ---- diagnostics (5.12): one line per entry

// What the app's diagnostics show about one entry (desktop: the Home screen's SERVER
// tile and "Collect diagnostics"; TalQ for Android: its Diagnostics screen). Only a
// check that has landed is shown: no check is ever started to fill this, so home,
// which is not checked while it answers, reads "not checked yet".
struct EntryStatus {
    QString host;               // logHost()
    bool home = false;          // entry 0, the account's own server
    bool active = false;        // the entry requests go to now
    bool pinned = false;        // the test override pinned it (5.14)
    bool checked = false;       // a /status.php check of it has landed since the list was set
    HealthReading last;         // that check's reading
    qint64 ms = 0;              // its round trip
    QString at;                 // its clock time, already formatted by the caller
    bool heldDown = false;      // HoldDowns::isHeld now
    bool heldFor401 = false;    // HoldDowns::heldFor401
};

// "door door-a.example.org (active): healthy, 182 ms, at 14:03:12". Plain ASCII: it
// also goes into the diagnostics text file a user sends.
inline QString statusLine(const EntryStatus &s)
{
    QString line = QString::fromLatin1(s.home ? "home " : "door ") + s.host;
    if (s.active)
        line += s.pinned ? QStringLiteral(" (active, pinned by the test override)") : QStringLiteral(" (active)");
    line += QStringLiteral(": ");
    if (!s.checked) {
        line += QStringLiteral("not checked yet");
    } else {
        const char *result = s.last.health == Health::Healthy       ? "healthy"
                             : s.last.health == Health::Maintenance ? "maintenance"
                             : s.last.trustedDomain                 ? "dead (trusted-domain error)"
                                                                    : "dead";
        line += QString::fromLatin1(result)
                + QStringLiteral(", %1 ms, at %2").arg(QString::number(s.ms), s.at);
    }
    if (s.heldDown)
        line += s.heldFor401 ? QStringLiteral(", held down (a 401 came through it)") : QStringLiteral(", held down");
    return line;
}

// ---- the test override (5.14)

// For the rig and the first production test, before the brand file carries "entries".
// TalQ for desktop reads two environment variables, and ONLY in a Debug build
// (EntryController.cpp, inside #ifdef QT_DEBUG, so a release talq.exe neither reads
// nor even names them): every entry receives the app password, and an unsigned host
// list must never reach a release install (C1). Never from QSettings: every install on
// a PC shares that store. TalQ for Android sets the same two values from Diagnostics,
// in a debug build only.
//   TALQ_TEST_ENTRIES    comma-separated https addresses, used INSTEAD of the brand
//                        file's doors (home stays entry 0).
//   TALQ_TEST_ENTRY_PIN  one https address of a listed entry, home included: every
//                        request goes there and nothing is chosen automatically.
// Each use writes an [ENTRY] override line (below). The rules here are pure so both
// apps refuse the same values for the same reasons.

// At most as many doors as "entries" in the brand file may list (5.2).
inline constexpr int kMaxTestEntries = 8;

struct TestAddress {
    QString url;                    // normalised: trimmed, no trailing slash; empty when refused
    const char *refused = nullptr;  // why, for the [ENTRY] override ignored line
};

// https only, with a host, no user part, no query or fragment.
inline TestAddress readTestAddress(const QString &raw)
{
    QString s = raw.trimmed();
    while (s.endsWith(u'/'))
        s.chop(1);
    const QUrl u(s, QUrl::StrictMode);
    TestAddress a;
    if (s.isEmpty() || !u.isValid() || u.isRelative() || u.host().isEmpty())
        a.refused = "not-an-address";
    else if (u.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) != 0)
        a.refused = "not-https";
    else if (!u.userInfo().isEmpty())
        a.refused = "user-info";
    else if (u.hasQuery() || u.hasFragment())
        a.refused = "query";
    else
        a.url = s;
    return a;
}

// A value's host for the log, never the value itself: a refused one may carry a
// password in its user part.
inline QString testValueHost(const QString &raw)
{
    const QString h = QUrl(raw.trimmed()).host();
    return h.isEmpty() ? QStringLiteral("?") : h;
}

// [ENTRY] override entries=<h,h|none> pin=<h|none>: the override supplied the list.
inline QString overrideLine(const QStringList &doorHosts, const QString &pinHost)
{
    return QStringLiteral("[ENTRY] override entries=%1 pin=%2")
        .arg(doorHosts.isEmpty() ? QStringLiteral("none") : doorHosts.join(u','),
             pinHost.isEmpty() ? QStringLiteral("none") : pinHost);
}

// [ENTRY] override ignored value=<h|?> reason=<not-an-address|not-https|user-info|query|home|repeat|other-path|too-many|not-listed>
inline QString overrideIgnoredLine(const QString &host, const char *reason)
{
    return QStringLiteral("[ENTRY] override ignored value=%1 reason=%2").arg(host, QString::fromLatin1(reason));
}

// [ENTRY] override pinned host=<h>: the pin is applied (no automatic choice).
inline QString overridePinnedLine(const QString &host)
{
    return QStringLiteral("[ENTRY] override pinned host=%1").arg(host);
}

struct TestEntries {
    QStringList list;      // home first, then the doors that passed; home alone when none did
    QStringList ignored;   // one [ENTRY] override ignored line per value left out
};

// home: the account's server (empty when signed out: no list). value: the variable as
// set. Like the brand file's doors (5.2), each must differ from home and from the
// others in host and port, and have home's path.
inline TestEntries testEntryList(const QString &home, const QString &value)
{
    TestEntries out;
    if (home.isEmpty())
        return out;
    out.list << home;
    QList<QUrl> seen{QUrl(home)};
    const QString homePath = detail::pathWithoutTrailingSlash(QUrl(home).path());
    for (const QString &part : value.split(u',', Qt::SkipEmptyParts)) {
        if (part.trimmed().isEmpty())
            continue;
        TestAddress a = readTestAddress(part);
        if (!a.refused) {
            const QUrl u(a.url);
            const int same = entryIndexOf(u, seen);
            if (same == 0)
                a.refused = "home";
            else if (same > 0)
                a.refused = "repeat";
            else if (detail::pathWithoutTrailingSlash(u.path()) != homePath)
                a.refused = "other-path";
            else if (out.list.size() > kMaxTestEntries)
                a.refused = "too-many";
        }
        if (a.refused) {
            out.ignored << overrideIgnoredLine(testValueHost(part), a.refused);
            continue;
        }
        out.list << a.url;
        seen << QUrl(a.url);
    }
    return out;
}

} // namespace talq::entry
