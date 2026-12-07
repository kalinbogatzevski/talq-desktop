#include "SettingsSyncController.h"

#include "core/ApiClient.h"
#include "core/DavSyncPolicy.h"
#include "core/SettingsSyncNative.h"
#include "core/TalqLog.h"

#include <QDateTime>
#include <QMap>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QSet>
#include <QSettings>
#include <QTimer>
#include <QVariant>

#include <cmath>
#include <limits>
#include <utility>

using talq::DavOutcome;
using talq::FolderSyncPause;
using talq::FolderSyncState;
namespace ss = talq::settingssync;

namespace {

// The store the seven settings live in, shared by every install of TalQ on this PC (S21).
const QString kOrg = QStringLiteral("TalQ");
const QString kApp = QStringLiteral("TalQ");

// Any failure count past the end of the ladder is its slowest step (15 min): what Paused(QuotaFull)
// waits before it tries again.
constexpr int kPastTheLadder = 1000;

// A QTimer takes an int: every interval is clamped into [0, INT_MAX] ms first.
int timerMs(qint64 ms)
{
    constexpr qint64 kZero = 0;
    constexpr qint64 kMax = std::numeric_limits<int>::max();
    return static_cast<int>(qBound(kZero, ms, kMax));
}

const char *pauseName(FolderSyncPause p)
{
    switch (p) {
    case FolderSyncPause::None: return "none";
    case FolderSyncPause::AuthRefused: return "AuthRefused";
    case FolderSyncPause::RemoteNewer: return "RemoteNewer";
    case FolderSyncPause::RemoteUnreadable: return "RemoteUnreadable";
    case FolderSyncPause::TooLarge: return "TooLarge";
    case FolderSyncPause::ServerSizeLimit: return "ServerSizeLimit";
    case FolderSyncPause::ServerUnsupported: return "ServerUnsupported";
    case FolderSyncPause::QuotaFull: return "QuotaFull";
    case FolderSyncPause::StoreUnavailable: return "StoreUnavailable";
    case FolderSyncPause::RemoteShrank: return "RemoteShrank";
    case FolderSyncPause::Fatal: return "Fatal";
    }
    return "?";
}

const char *triggerName(SettingsSyncController::Trigger t)
{
    using T = SettingsSyncController::Trigger;
    switch (t) {
    case T::Login: return "login";
    case T::Activation: return "activation";
    case T::Deactivation: return "deactivation";
    case T::Edit: return "edit";
    case T::Reachability: return "reachability";
    case T::Poll: return "poll";
    case T::Backoff: return "backoff";
    case T::SlowStep: return "slow-step";
    }
    return "?";
}

// The class of the cycle's last HTTP answer: "-" when none arrived, net-error for no HTTP status.
QString httpClass(int status)
{
    if (status < 0)
        return QStringLiteral("-");
    if (status == 0)
        return QStringLiteral("net-error");
    if (status < 100 || status > 599)
        return QStringLiteral("other");
    return QString::number(status / 100) + QStringLiteral("xx");
}

// The status of a finished reply as classifyDav reads it. A 2xx whose transfer did not complete is
// NOT a success: a body cut short (or cut to nothing) would read as "nobody wrote yet", and the
// If-Match PUT that follows would wipe every other device's entries. It is transient. (The same
// rule as the folder controller's own reading; that one is private to its .cpp.)
DavOutcome outcomeOf(const QNetworkReply *reply, int *statusOut)
{
    // A 401 through one of the organisation's other ways in, while it is being
    // confirmed, reads as no answer (#185, spec 5.15 rule 8): it never turns the switch off.
    const int status = ApiClient::httpStatusOf(reply);
    if (statusOut)
        *statusOut = status;
    DavOutcome o = talq::classifyDav(status, false);
    if ((o == DavOutcome::Ok || o == DavOutcome::Created) && reply->error() != QNetworkReply::NoError)
        o = DavOutcome::Transient;
    return o;
}

std::optional<ss::SettingValue> valueIn(const ss::LocalMap &m, const QString &key)
{
    const auto it = m.constFind(key);
    if (it == m.constEnd())
        return std::nullopt;
    return it.value();
}

// QSettings::sync() only where it does something. QSettings("TalQ", "TalQ") is the registry on
// Windows (NativeFormat, which setDefaultFormat cannot change for this constructor). There every read
// is live and every write reaches the registry at once, for every process, so sync() adds only
// RegFlushKey: a synchronous write of the whole user hive to disk, on the GUI thread, several times
// a cycle. Any other format (macOS's plist, an INI file) keeps it: there it is how another install's
// writes are seen and this one's reach the disk.
void syncStore(QSettings &s)
{
#ifdef Q_OS_WIN
    if (s.format() == QSettings::NativeFormat)
        return;
#endif
    s.sync();
}

} // namespace

SettingsSyncController::SettingsSyncController(ApiClient *api, QObject *parent)
    : QObject(parent), m_api(api)
{
    m_loginTimer.setSingleShot(true);
    m_editTimer.setSingleShot(true);
    m_backoffTimer.setSingleShot(true);
    m_slowStepTimer.setSingleShot(true);
    connect(&m_loginTimer, &QTimer::timeout, this, [this] { startFromTrigger(Trigger::Login); });
    connect(&m_pollTimer, &QTimer::timeout, this, [this] { startFromTrigger(Trigger::Poll); });
    connect(&m_editTimer, &QTimer::timeout, this, [this] { startFromTrigger(Trigger::Edit); });
    connect(&m_backoffTimer, &QTimer::timeout, this, [this] { startFromTrigger(Trigger::Backoff); });
    connect(&m_slowStepTimer, &QTimer::timeout, this, [this] { startFromTrigger(Trigger::SlowStep); });
}

SettingsSyncController::~SettingsSyncController()
{
    logCycleEnd("cancelled");
    ++m_gen;   // a callback still in flight answers to nobody
    abortReply();
}

void SettingsSyncController::setTiming(const talq::FolderSyncTiming &t)
{
    m_timing = t;
}

void SettingsSyncController::setApplier(Applier applier)
{
    m_applier = std::move(applier);
}

// ---------------------------------------------------------------------------------------------
// attach / detach / the switch

void SettingsSyncController::abortReply()
{
    if (QNetworkReply *r = m_reply) {
        m_reply = nullptr;   // FIRST: abort() can emit finished() synchronously
        r->abort();
    }
}

// Everything that could start a cycle later. A nudge made while off is not "unsent": the switch's
// own first contact takes the file's values.
void SettingsSyncController::stopTimers()
{
    m_loginTimer.stop();
    m_pollTimer.stop();
    m_editTimer.stop();
    m_backoffTimer.stop();
    m_slowStepTimer.stop();
    m_backoff = false;
    m_editClock.invalidate();
    m_editDuringFlight = false;
}

// Everything an attach knows is forgotten and whatever is in flight is dropped: m_gen moves first,
// so the abort's own finished() is ignored. The window's activeness stays; the device id is the
// account's and is read again at the next snapshot.
void SettingsSyncController::resetSession()
{
    logCycleEnd("cancelled");
    ++m_gen;
    abortReply();
    stopTimers();
    m_lastAttempt.invalidate();
    m_getOverCap = false;
    m_getOverCapStatus = 0;
    m_getRedirected = false;
    m_inFlight = false;
    m_applying = false;
    m_firstAfterToggle = false;
    m_cycle = Cycle();
    m_attached = false;
    m_enabled = false;
    m_scope.clear();
    m_deviceId.clear();
    m_lastSyncedMs = 0;
    m_failures = 0;
    m_412.reset();
    m_nudges.clear();
}

void SettingsSyncController::attach(const QString &scopeKey, bool enabledAtAttach, bool windowActive)
{
    m_windowActive = windowActive;
    if (m_attached && m_scope == scopeKey)
        return;   // already this account's
    if (m_attached)
        detach(true);   // another account without a sign-out in between: as a sign-out (S12)
    resetSession();
    if (ss::sidecarKey(scopeKey).isEmpty()) {
        TWARN("SettingsSync: attach() without an account scope; settings sync stays off");
        setState(FolderSyncState::Off);
        return;
    }
    m_attached = true;
    m_enabled = enabledAtAttach;
    m_scope = scopeKey;
    if (!m_enabled) {
        setState(FolderSyncState::Off);
        return;
    }
    // The session's first pull loginDelayMs from now (every cycle GETs before it PUTs), and the poll
    // while a TalQ window is active. Armed before the state is announced, so a slot that detaches
    // right there stops them.
    m_loginTimer.start(timerMs(m_timing.loginDelayMs));
    if (m_windowActive)
        m_pollTimer.start(timerMs(m_timing.pollMs));
    setState(FolderSyncState::Idle);
}

void SettingsSyncController::detach(bool forgetTheSidecar)
{
    const QString scope = m_scope;
    resetSession();   // no network call
    if (forgetTheSidecar && !scope.isEmpty())
        removeSidecar(scope);   // sign-out: the next sign-in is a first contact, where the file wins
    setState(FolderSyncState::Off);
}

void SettingsSyncController::enable()
{
    if (m_attached && m_enabled)
        return;   // already on
    if (!m_attached || !m_api) {
        // The Settings row is disabled in this case; this is the defensive answer.
        TWARN("SettingsSync: the switch cannot be turned on: no account is attached");
        emit enableFinished(false, talq::enableRefusalText(talq::EnableRefusal::CouldNotReach));
        return;
    }
    ++m_gen;
    m_enabled = true;
    m_firstAfterToggle = true;
    m_412.reset();
    m_nudges.clear();
    // S11: any old sidecar goes, and the account's device id with it, so every enable is a FIRST
    // CONTACT where the file wins (S10). The new id is made after the forget, never before it.
    removeSidecar(m_scope);
    {
        QSettings s(kOrg, kApp);
        ensureDeviceId(s);
    }
    if (m_windowActive)
        m_pollTimer.start(timerMs(m_timing.pollMs));
    startCycle(CycleOrigin::SwitchOn);
}

void SettingsSyncController::disable()
{
    turnOff();
    setState(FolderSyncState::Off);
}

// The switch's half of a reset: the account stays attached. Nothing more is sent and the file
// stays on the server; the sidecar goes, so a later enable is a first contact again (S11).
void SettingsSyncController::turnOff()
{
    logCycleEnd("cancelled");
    ++m_gen;   // a late answer, a conflict wait or the replace gap answers to nobody
    abortReply();
    stopTimers();
    m_getOverCap = false;
    m_getOverCapStatus = 0;
    m_getRedirected = false;
    m_inFlight = false;
    m_applying = false;
    m_cycle = Cycle();
    m_enabled = false;
    m_firstAfterToggle = false;
    m_412.reset();
    m_failures = 0;
    m_nudges.clear();
    removeSidecar(m_scope);
}

void SettingsSyncController::syncNow()
{
    startCycle(CycleOrigin::Button);
}

void SettingsSyncController::onWindowActivated()
{
    m_windowActive = true;
    if (m_attached && m_enabled && !m_pollTimer.isActive())
        m_pollTimer.start(timerMs(m_timing.pollMs));
    startFromTrigger(Trigger::Activation);
}

void SettingsSyncController::onWindowDeactivated(bool mayPush)
{
    // S15: no poll while no TalQ window is active; a change from another device arrives at the next
    // activation instead.
    m_windowActive = false;
    m_pollTimer.stop();
    if (mayPush)
        startFromTrigger(Trigger::Deactivation);   // a push, only if one is pending
}

void SettingsSyncController::onReachabilityRestored()
{
    startFromTrigger(Trigger::Reachability);
}

void SettingsSyncController::noteLocalChange(const QString &key)
{
    if (m_applying || !m_attached || !m_enabled || !ss::isKnownKey(key))
        return;
    QSettings s(kOrg, kApp);
    // Every writer only NUDGES (S9); what counts is the stored value against the one recorded at
    // the last agreement, so this app's own applies and a pick of the value already recorded are
    // not changes.
    if (!ss::nudgeCounts(readSidecar(s), key, ss::readNativeKey(s, key)))
        return;
    Nudge n;
    n.wallMs = QDateTime::currentMSecsSinceEpoch();
    n.seq = ++m_nudgeSeq;
    m_nudges.insert(key, n);
    if (!m_editClock.isValid())
        m_editClock.start();
    if (m_inFlight) {
        m_editDuringFlight = true;   // the debounce starts when that cycle ends
        return;
    }
    armEditDebounce();
}

// ---------------------------------------------------------------------------------------------
// the triggers

bool SettingsSyncController::lastAttemptOlderThan(qint64 ms) const
{
    return !m_lastAttempt.isValid() || m_lastAttempt.elapsed() > ms;
}

bool SettingsSyncController::pushPending() const
{
    QSettings s(kOrg, kApp);
    return ss::pushPending(readSidecar(s), ss::desktopOwnedKeys(), ss::readNative(s));
}

void SettingsSyncController::armEditDebounce()
{
    const qint64 sinceFirst = m_editClock.isValid() ? m_editClock.elapsed() : 0;
    m_editTimer.start(timerMs(qMin(m_timing.editDebounceMs, m_timing.editMaxWaitMs - sinceFirst)));
}

qint64 SettingsSyncController::ladderWaitMs(int failures) const
{
    const double ms = static_cast<double>(talq::nextBackoffMs(failures, QRandomGenerator::global()->generateDouble()))
                      * m_timing.backoffScale;
    if (!(ms >= 1.0))   // also NaN
        return 1;
    if (ms >= static_cast<double>(std::numeric_limits<int>::max()))
        return std::numeric_limits<int>::max();
    return static_cast<qint64>(std::llround(ms));
}

void SettingsSyncController::endFlight()
{
    m_inFlight = false;
    if (m_editDuringFlight) {
        m_editDuringFlight = false;
        armEditDebounce();
    }
}

// The ONE place an automatic trigger is judged: the backoff and the gaps here; the in-flight guard
// and the pause rule in startCycle, which the button and the switch share.
void SettingsSyncController::startFromTrigger(Trigger trigger)
{
    if (!m_attached || !m_enabled)
        return;
    if (m_state != FolderSyncState::Paused) {   // a pause is judged by startCycle's rule alone
        if (m_backoff) {
            switch (trigger) {
            case Trigger::Backoff:
            case Trigger::Reachability:
                break;
            case Trigger::Activation:
                if (!lastAttemptOlderThan(m_timing.backoffOverrideGapMs))
                    return;
                break;
            case Trigger::Login:
            case Trigger::Deactivation:
            case Trigger::Edit:
            case Trigger::Poll:
            case Trigger::SlowStep:
                return;   // the ladder's own timer carries a pending change
            }
        } else {
            switch (trigger) {
            case Trigger::Activation:
                if (!lastAttemptOlderThan(m_timing.activationGapMs))
                    return;
                break;
            case Trigger::Deactivation:
                if (!lastAttemptOlderThan(m_timing.pushGapMs) || !pushPending())
                    return;
                break;
            case Trigger::Reachability:
                if (m_state != FolderSyncState::Waiting && !pushPending())
                    return;
                break;
            case Trigger::Backoff:
            case Trigger::SlowStep:
                return;
            case Trigger::Login:
            case Trigger::Edit:
            case Trigger::Poll:
                break;
            }
        }
    }
    startCycle(CycleOrigin::Automatic, trigger);
}

// ---------------------------------------------------------------------------------------------
// one cycle

void SettingsSyncController::startCycle(CycleOrigin origin, Trigger trigger)
{
    if (!m_attached || !m_enabled || m_inFlight || !m_api)
        return;
    if (m_state == FolderSyncState::Paused) {
        switch (origin) {
        case CycleOrigin::Automatic:
            // While paused only QuotaFull's own slow step starts a cycle.
            if (!(trigger == Trigger::SlowStep && m_pause == FolderSyncPause::QuotaFull))
                return;
            break;
        case CycleOrigin::Button:
            if (m_pause == FolderSyncPause::AuthRefused)
                return;   // only a new sign-in or the switch clears it
            if (m_pause == FolderSyncPause::ServerUnsupported)
                m_412.reset();
            break;
        case CycleOrigin::SwitchOn:
            break;   // the switch clears every pause
        }
    }
    m_backoff = false;
    m_backoffTimer.stop();
    m_slowStepTimer.stop();
    m_loginTimer.stop();
    m_cycle = Cycle();
    m_inFlight = true;
    m_cycleLog = CycleLog();
    m_cycleLog.open = true;
    m_cycleLog.origin = origin;
    m_cycleLog.trigger = trigger;
    m_cycleLog.clock.start();
    m_cycleLog.requestsAtStart = m_requestsSent;

    // davUser() would fall back to the login name and address somebody else's home: nothing is
    // sent, no retry loop (the next trigger looks again), status line only. Not an attempt.
    if (!m_api->davUserKnown()) {
        endFlight();
        if (m_state == FolderSyncState::Waiting && m_accountNotReady)
            m_cycleLog.open = false;   // one line for a run of these
        else
            logCycleEnd("account-not-ready");
        setState(FolderSyncState::Waiting, FolderSyncPause::None, /*accountNotReady*/ true);
        return;
    }
    const QString path = m_api->davFilePath(QString::fromLatin1(ss::kSettingsRemoteName));
    if (path.isEmpty()) {
        endQuietly("the account's file path is not known; nothing is sent");
        return;
    }
    m_lastAttempt.start();
    m_cycle.path = path;
    const quint64 gen = m_gen;
    setState(origin == CycleOrigin::SwitchOn ? FolderSyncState::SettingUp : FolderSyncState::Syncing);
    if (gen != m_gen)
        return;   // a stateChanged slot turned the switch off or signed out: nothing is sent
    takeSnapshot();
    sendGet();
}

void SettingsSyncController::ensureDeviceId(QSettings &s)
{
    // An earlier build kept one id for the whole store, so it may already sit in another account's
    // file; it is dropped, never reused (settings sync was not released with it).
    const QString legacyKey = QStringLiteral("SettingsSync/deviceId");
    if (s.contains(legacyKey))
        s.remove(legacyKey);
    const QString key = ss::deviceIdKey(m_scope);
    if (key.isEmpty()) {
        m_deviceId.clear();
        return;   // no account: no cycle runs
    }
    const QString stored = s.value(key).toString();
    if (ss::isDeviceId(stored)) {
        m_deviceId = stored;
        return;
    }
    // S14: 8 bytes from the system's cryptographic source, never derived from anything about the PC.
    const quint64 r = QRandomGenerator::system()->generate64();
    QByteArray bytes(8, '\0');
    for (int i = 0; i < 8; ++i)
        bytes[i] = static_cast<char>((r >> (8 * i)) & 0xff);
    m_deviceId = ss::newDeviceId(bytes);
    s.setValue(key, m_deviceId);
}

std::optional<ss::SidecarMap> SettingsSyncController::readSidecar(QSettings &s) const
{
    const QString key = ss::sidecarKey(m_scope);
    if (key.isEmpty() || !s.contains(key))
        return std::nullopt;
    return ss::decodeSidecar(s.value(key).toString().toUtf8(), m_scope);
}

void SettingsSyncController::writeSidecar(const ss::SidecarMap &entries)
{
    const QString key = ss::sidecarKey(m_scope);
    if (key.isEmpty())
        return;
    QSettings s(kOrg, kApp);
    s.setValue(key, QString::fromUtf8(ss::encodeSidecar(entries, m_scope)));
    syncStore(s);
}

void SettingsSyncController::removeSidecar(const QString &scopeKey)
{
    const QString key = ss::sidecarKey(scopeKey);
    if (key.isEmpty())
        return;
    QSettings s(kOrg, kApp);
    s.remove(key);
    // The account's device id goes with its sidecar, so an id this install wrote into one account's
    // file is never written into another's: the next cycle is a first contact with a new id.
    const QString idKey = ss::deviceIdKey(scopeKey);
    if (!idKey.isEmpty())   // never remove(""): that would empty the whole shared store
        s.remove(idKey);
    syncStore(s);
}

// Step 2. The claims are stamped here, once, and kept through every re-GET of the cycle.
void SettingsSyncController::takeSnapshot()
{
    m_editTimer.stop();
    m_editClock.invalidate();
    m_editDuringFlight = false;
    QSettings s(kOrg, kApp);
    syncStore(s);   // another install of TalQ on this PC may have written meanwhile
    ensureDeviceId(s);
    m_cycle.local = ss::readNative(s);
    m_cycle.sidecar = readSidecar(s);
    m_cycle.snapshotSeq = m_nudgeSeq;
    QMap<QString, qint64> changedAt;
    for (auto it = m_nudges.constBegin(); it != m_nudges.constEnd(); ++it)
        changedAt.insert(it.key(), it.value().wallMs);
    m_cycle.claims = ss::localClaims(m_cycle.sidecar, ss::desktopOwnedKeys(), m_cycle.local, changedAt, m_deviceId,
                                     QDateTime::currentMSecsSinceEpoch());
}

// Step 3. getAbsoluteUrl buffers the whole body, so the cap is enforced here: the reply is aborted
// the moment its declared length or the bytes received pass 65536, and that is RemoteUnreadable.
// Whatever an earlier GET of this cycle found is forgotten first: an old ETag must never reach an
// If-Match.
void SettingsSyncController::sendGet()
{
    m_cycle.remote = Remote::Absent;
    m_cycle.remoteEntries.clear();
    m_cycle.etag.clear();
    m_cycle.ifMatchSent.clear();
    m_cycle.merged = ss::MergeOutcome();
    // Never follow a redirect: Qt would copy this request, Basic credentials included, to wherever
    // it points. The 3xx comes back as the answer (Fatal).
    QNetworkReply *reply = m_api->getAbsoluteUrl(m_cycle.path, static_cast<int>(m_timing.getTimeoutMs),
                                                 /*followRedirects*/ false);
    ++m_requestsSent;
    ApiClient::bindReplyLifetime(reply, this);
    m_reply = reply;
    m_getOverCap = false;
    m_getOverCapStatus = 0;
    m_getRedirected = false;
    const quint64 gen = m_gen;

    const auto declaredLength = [reply]() -> qint64 {
        const QVariant v = reply->header(QNetworkRequest::ContentLengthHeader);
        return v.isValid() ? v.toLongLong() : -1;
    };
    const auto stopIfOverCap = [this, reply, gen](qint64 received, qint64 declared) {
        if (gen != m_gen || m_reply != reply)
            return;
        if (received <= ss::kMaxSettingsFileBytes && declared <= ss::kMaxSettingsFileBytes)
            return;
        // The cap is the settings FILE's, and only a 2xx body is the file: what an answer past it
        // means is ss::readOverCapAnswer's (a proxy's or a firewall's error page goes by its status).
        // Its body is not read further, and its status is kept here, not trusted to the reply after
        // abort(). Read by onGetFinished, which abort() may run right now.
        m_getOverCap = true;
        m_getOverCapStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        m_reply = nullptr;
        reply->abort();
    };
    connect(reply, &QNetworkReply::metaDataChanged, this,
            [reply, declaredLength, stopIfOverCap] { stopIfOverCap(reply->bytesAvailable(), declaredLength()); });
    connect(reply, &QNetworkReply::downloadProgress, this,
            [reply, declaredLength, stopIfOverCap](qint64 received, qint64 total) {
                stopIfOverCap(qMax(received, reply->bytesAvailable()), qMax(total, declaredLength()));
            });
    connect(reply, &QNetworkReply::readyRead, this,
            [reply, declaredLength, stopIfOverCap] { stopIfOverCap(reply->bytesAvailable(), declaredLength()); });
    // Defence in depth, as in the folder controller: a redirect that is followed anyway is stopped.
    connect(reply, &QNetworkReply::redirected, this, [this, reply, gen](const QUrl &) {
        if (gen != m_gen || m_reply != reply)
            return;
        m_getRedirected = true;
        m_reply = nullptr;
        reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, gen] { onGetFinished(reply, gen); });
}

void SettingsSyncController::onGetFinished(QNetworkReply *reply, quint64 gen)
{
    if (gen != m_gen)
        return;   // from before a detach, a disable or another attach
    m_cycle.getAnswered.start();   // the replace gap counts from THIS answer
    if (m_reply == reply)
        m_reply = nullptr;
    m_cycleLog.lastStatus = ApiClient::httpStatusOf(reply);
    if (m_getRedirected) {
        m_getRedirected = false;
        TWARN("SettingsSync: the server answered the download of the settings file with a redirect; nothing is used");
        endPaused(FolderSyncPause::Fatal);
        return;
    }

    int status = 0;
    DavOutcome outcome = DavOutcome::Fatal;
    if (m_getOverCap) {
        status = m_getOverCapStatus;
        m_getOverCap = false;
        m_getOverCapStatus = 0;
        m_cycleLog.lastStatus = status;
        const ss::OverCapAnswer overCap = ss::readOverCapAnswer(status);
        if (overCap.fileTooLarge) {
            TWARN("SettingsSync: the settings file is larger than" << ss::kMaxSettingsFileBytes
                  << "bytes; the download was stopped and nothing is written");
            endPaused(FolderSyncPause::RemoteUnreadable);
            return;
        }
        // Not the file, or not known to be: the status decides, as for any other answer (no status
        // yet is Transient: backoff, nothing written). The body is never read.
        outcome = overCap.outcome;
    } else {
        outcome = outcomeOf(reply, &status);
    }
    switch (outcome) {
    case DavOutcome::Ok:
    case DavOutcome::Created: {
        const QByteArray etag = ApiClient::davEtag(reply);   // byte for byte, never normalised
        m_412.nextGet(etag);
        if (m_412.shouldPause()) {
            TWARN("SettingsSync: the server refused the file version it had just handed out, twice; "
                  "syncing stops until Sync now");
            endPaused(FolderSyncPause::ServerUnsupported);
            return;
        }
        const ss::FileDecode d = ss::decodeSettingsFile(reply->readAll());
        switch (d.kind) {
        case ss::FileKind::Present:
            m_cycle.remote = Remote::Present;
            m_cycle.remoteEntries = d.entries;
            break;
        case ss::FileKind::Absent:
            m_cycle.remote = Remote::ZeroBytes;   // nobody wrote yet; a PUT replaces it with If-Match
            break;
        case ss::FileKind::Newer:
            TWARN("SettingsSync: the settings file was written by a newer TalQ; it is left alone");
            endPaused(FolderSyncPause::RemoteNewer);
            return;
        case ss::FileKind::Unreadable:
            TWARN("SettingsSync: the settings file cannot be read without changing it; it is left alone");
            endPaused(FolderSyncPause::RemoteUnreadable);
            return;
        }
        m_cycle.etag = etag;
        break;
    }
    case DavOutcome::NotFound:
        m_412.nextGet(QByteArray());       // the file went: a race, never a broken server
        m_cycle.remote = Remote::Absent;   // recreated from the sidecar and the local changes (M9)
        break;
    case DavOutcome::AuthRefused:
        endAuthRefused();
        return;
    case DavOutcome::Transient:
    case DavOutcome::Locked:
        endTransient("the download did not complete");
        return;
    case DavOutcome::QuotaFull:
        endPaused(FolderSyncPause::QuotaFull);
        return;
    case DavOutcome::PreconditionFailed:
    case DavOutcome::Conflict:
    case DavOutcome::PayloadTooLarge:
    case DavOutcome::Fatal:
    case DavOutcome::Cancelled:
        TWARN("SettingsSync: unexpected answer to the download, HTTP status" << status);
        endPaused(FolderSyncPause::Fatal);
        return;
    }
    mergeAndUpload();
}

// Steps 4 and 5.
void SettingsSyncController::mergeAndUpload()
{
    std::optional<ss::EntryMap> remote;
    if (m_cycle.remote == Remote::Present)
        remote = m_cycle.remoteEntries;   // a 404 and a zero-byte file are both "absent" to the merge
    m_cycle.merged = ss::mergeSettings(remote, !m_cycle.sidecar.has_value(), ss::desktopOwnedKeys(),
                                       m_cycle.local, m_cycle.claims, &ss::desktopCanShow);
    if (!m_cycle.merged.upload) {
        applyAndRecord();
        return;
    }
    if (!m_api) {
        endQuietly("the API client is gone");
        return;
    }
    // S23: never send more than 64 keys or 65536 bytes (only possible next to a hostile file full
    // of unknown keys).
    if (m_cycle.merged.output.size() > ss::kMaxSettingsKeys) {
        TWARN("SettingsSync: the settings file would have too many entries; nothing is applied or sent");
        endPaused(FolderSyncPause::TooLarge);
        return;
    }
    const QByteArray body = ss::encodeSettingsFile(m_cycle.merged.output);
    if (body.size() > ss::kMaxSettingsFileBytes) {
        TWARN("SettingsSync: the settings file would be too large; nothing is applied or sent");
        endPaused(FolderSyncPause::TooLarge);
        return;
    }
    if (m_cycle.remote != Remote::Absent && m_cycle.etag.isEmpty()) {
        // Never an unconditional write over a file someone else may have changed.
        TWARN("SettingsSync: the server sent no file version (ETag); nothing is sent");
        endPaused(FolderSyncPause::Fatal);
        return;
    }
    // The replace gap (folder sync D41): the server keeps a file's ETag for a write in the same
    // whole second, so a replacing PUT goes out more than a second after the GET's answer. A create
    // replaces nothing and never waits.
    const qint64 sinceAnswer = m_cycle.getAnswered.isValid() ? m_cycle.getAnswered.elapsed() : 0;
    const qint64 waitMs = m_cycle.remote == Remote::Absent ? 0 : m_timing.replaceGapMs - sinceAnswer;
    if (waitMs <= 0) {
        sendPut(body);
        return;
    }
    const quint64 gen = m_gen;
    QTimer::singleShot(timerMs(waitMs), this, [this, gen, body] {
        if (gen != m_gen)
            return;   // detached or turned off during the wait: nothing is sent
        if (!m_attached || !m_api) {
            endQuietly("the account left during the wait before the upload; nothing is sent");
            return;
        }
        sendPut(body);
    });
}

void SettingsSyncController::sendPut(const QByteArray &body)
{
    QMap<QByteArray, QByteArray> headers;
    headers.insert("Content-Type", "application/json");
    if (m_cycle.remote == Remote::Absent) {
        headers.insert("If-None-Match", "*");
        m_cycle.ifMatchSent.clear();   // a create: conditioned on no ETag at all
    } else {
        headers.insert("If-Match", m_cycle.etag);
        m_cycle.ifMatchSent = m_cycle.etag;
    }
    ++m_cycle.putAttempts;
    // Never follow a redirect of the PUT: a followed 3xx comes back as the 200 of a GET of the
    // target, which would read as this upload's success.
    QNetworkReply *reply = m_api->davRequest("PUT", m_cycle.path, body, headers,
                                             static_cast<int>(m_timing.putTimeoutMs), /*followRedirects*/ false);
    ++m_requestsSent;
    ApiClient::bindReplyLifetime(reply, this);
    m_reply = reply;
    const quint64 gen = m_gen;
    connect(reply, &QNetworkReply::finished, this, [this, reply, gen] { onPutFinished(reply, gen); });
}

void SettingsSyncController::onPutFinished(QNetworkReply *reply, quint64 gen)
{
    if (gen != m_gen)
        return;
    if (m_reply == reply)
        m_reply = nullptr;
    int status = 0;
    const DavOutcome outcome = outcomeOf(reply, &status);
    m_cycleLog.lastStatus = status;
    const bool wasCreate = m_cycle.ifMatchSent.isEmpty();
    switch (outcome) {
    case DavOutcome::Ok:
    case DavOutcome::Created:
        m_cycle.uploaded = true;
        m_412.reset();
        applyAndRecord();
        return;
    case DavOutcome::PreconditionFailed:
    case DavOutcome::NotFound:
        // The file changed (or went) between the GET and the PUT: back to step 3 with the SAME
        // snapshot and claims (the merge is idempotent, so a PUT whose answer was lost is never sent
        // twice in the same form). A 404 is no 412: it never feeds the 412 count.
        if (outcome == DavOutcome::PreconditionFailed)
            m_412.putFailed412(m_cycle.ifMatchSent);
        if (!(wasCreate && outcome == DavOutcome::PreconditionFailed))
            m_cycle.onlyRefusedCreates = false;
        if (m_cycle.putAttempts >= talq::kMaxPutAttempts) {
            if (m_cycle.onlyRefusedCreates) {
                // Every GET said 404 (a create follows only a 404) and every create was refused: this
                // server refuses to create a file that does not exist. Backing off would wait for
                // ever behind a line that says it could not be reached.
                TWARN("SettingsSync: the server refused to create the settings file it says does not exist; "
                      "syncing stops until Sync now");
                endPaused(FolderSyncPause::ServerUnsupported);
                return;
            }
            endTransient("the settings file kept changing on the server; the next cycle reads it again");
            return;
        }
        scheduleReGet();
        return;
    case DavOutcome::PayloadTooLarge:
        endPaused(FolderSyncPause::ServerSizeLimit);
        return;
    case DavOutcome::AuthRefused:
        endAuthRefused();
        return;
    case DavOutcome::Transient:
    case DavOutcome::Locked:
        endTransient("the upload did not complete");
        return;
    case DavOutcome::QuotaFull:
        endPaused(FolderSyncPause::QuotaFull);
        return;
    case DavOutcome::Conflict:
    case DavOutcome::Fatal:
    case DavOutcome::Cancelled:
        TWARN("SettingsSync: unexpected answer to the upload, HTTP status" << status);
        endPaused(FolderSyncPause::Fatal);
        return;
    }
}

// A random wait in [conflictRetryMinMs, conflictRetryMaxMs], so two devices that refused each other
// do not collide again in lockstep; then the GET again, with the same snapshot and claims.
void SettingsSyncController::scheduleReGet()
{
    constexpr qint64 kZero = 0;
    constexpr qint64 kCeiling = 60000;
    const qint64 lo = qBound(kZero, m_timing.conflictRetryMinMs, kCeiling);
    const qint64 hi = qBound(lo, m_timing.conflictRetryMaxMs, kCeiling);
    const int waitMs = QRandomGenerator::global()->bounded(static_cast<int>(lo), static_cast<int>(hi) + 1);
    const quint64 gen = m_gen;
    QTimer::singleShot(waitMs, this, [this, gen] {
        if (gen != m_gen)
            return;
        if (!m_attached || !m_api) {
            endQuietly("the account left during a conflict wait; nothing more is sent");
            return;
        }
        sendGet();
    });
}

// Steps 6 and 7: apply (after the upload, never before), then the sidecar (never before the native
// setting, S22).
void SettingsSyncController::applyAndRecord()
{
    const ss::LocalMap wanted = m_cycle.merged.apply;
    QSet<QString> held;
    int applied = 0;
    if (!wanted.isEmpty()) {
        QSettings s(kOrg, kApp);
        syncStore(s);
        ss::LocalMap go;
        for (auto it = wanted.constBegin(); it != wanted.constEnd(); ++it) {
            // M8: re-read just before the apply. A value that moved since the snapshot is the
            // user's own change made meanwhile: it is never overwritten by this cycle, and the next
            // cycle decides that key again. A value that already IS the one to apply (the other
            // install on this PC applied it) is no hold: applying it again stores nothing new.
            if (ss::applyHeld(valueIn(m_cycle.local, it.key()), ss::readNativeKey(s, it.key()), it.value()))
                held.insert(it.key());
            else
                go.insert(it.key(), it.value());
        }
        if (!go.isEmpty() && m_applier) {
            const quint64 gen = m_gen;
            m_applying = true;   // the setters' own nudges are not changes
            m_applier(go);
            m_applying = false;
            if (gen != m_gen)
                return;   // a slot turned the switch off or signed out during the apply
            if (!m_attached) {
                endQuietly("the account left during the apply; nothing is recorded");
                return;
            }
            // Only what really landed is recorded. A value that did not (a setter that refused it)
            // is held: recorded as the file's entry with the value here at the snapshot (M8 (a)), so
            // the old native value is never read as a change and pushed over the file next time.
            QSettings after(kOrg, kApp);
            for (auto it = go.constBegin(); it != go.constEnd(); ++it) {
                const std::optional<ss::SettingValue> stored = ss::readNativeKey(after, it.key());
                if (!stored || *stored != it.value())
                    held.insert(it.key());
                else
                    ++applied;
            }
        } else {
            for (auto it = go.constBegin(); it != go.constEnd(); ++it)
                held.insert(it.key());   // nothing can apply: held, M8 (a)
        }
    }

    {
        // Step 7 from the sidecar stored NOW, not the snapshot's: the other install on this PC may
        // have recorded a newer agreement since. Only the keys this cycle changed are replaced (M8, S21).
        QSettings store(kOrg, kApp);
        syncStore(store);
        writeSidecar(ss::sidecarToRecord(readSidecar(store), m_cycle.sidecar, ss::desktopOwnedKeys(),
                                         m_cycle.merged.sidecar, held, m_cycle.local, ss::readNative(store)));
    }
    // A change this snapshot took is spent; one made during the cycle keeps its real time.
    for (auto it = m_nudges.begin(); it != m_nudges.end();) {
        if (!held.contains(it.key()) && it.value().seq <= m_cycle.snapshotSeq)
            it = m_nudges.erase(it);
        else
            ++it;
    }
    m_lastSyncedMs = QDateTime::currentMSecsSinceEpoch();   // display only
    m_failures = 0;
    const bool uploaded = m_cycle.uploaded;
    logCycleEnd(uploaded && applied > 0 ? "uploaded+applied" : uploaded ? "uploaded" : applied > 0 ? "applied" : "no-change",
                nullptr, applied, static_cast<int>(held.size()));
    const bool first = m_firstAfterToggle;
    m_firstAfterToggle = false;
    endFlight();
    const quint64 gen = m_gen;
    setState(FolderSyncState::Idle);
    if (first && gen == m_gen)
        emit enableFinished(true, QString());
}

// ---------------------------------------------------------------------------------------------
// ends of a cycle

// 401/403. In the FIRST cycle after the switch was turned on it is the user's action failing: the
// switch goes back off (MainWindow writes enabled=false and shows the reason). Otherwise a pause for
// the session, never retried and never a sign-out.
void SettingsSyncController::endAuthRefused()
{
    if (m_firstAfterToggle) {
        TWARN("SettingsSync: the switch was not turned on: the saved sign-in was refused");
        logCycleEnd("switch-refused", "sign-in-refused");
        turnOff();
        const quint64 gen = m_gen;
        setState(FolderSyncState::Off);
        if (gen != m_gen)
            return;   // a slot turned the switch on again: that attempt answers for itself
        emit enableFinished(false, ss::switchRefusedText());
        return;
    }
    endPaused(FolderSyncPause::AuthRefused);
}

void SettingsSyncController::endPaused(FolderSyncPause reason)
{
    endFlight();
    m_firstAfterToggle = false;   // the switch stays on (only a 401/403 turns it back off)
    // QuotaFull retries on the ladder's slowest step. Armed before the state is announced, so a slot
    // that turns the switch off or signs out stops it.
    if (reason == FolderSyncPause::QuotaFull)
        m_slowStepTimer.start(timerMs(ladderWaitMs(kPastTheLadder)));
    TWARN("SettingsSync: paused:" << pauseName(reason));
    logCycleEnd("paused", pauseName(reason));
    setState(FolderSyncState::Paused, reason);
}

void SettingsSyncController::endTransient(const char *why)
{
    endFlight();
    m_firstAfterToggle = false;
    ++m_failures;
    TWARN("SettingsSync: attempt failed:" << why << "- failures in a row:" << m_failures);
    m_backoff = true;
    m_backoffTimer.start(timerMs(ladderWaitMs(m_failures)));
    logCycleEnd("failed");
    setState(FolderSyncState::Waiting);
}

// Not a success and not a failure: nothing was applied or recorded, and the next cycle starts over.
void SettingsSyncController::endQuietly(const char *why)
{
    endFlight();
    m_firstAfterToggle = false;
    TLOG("SettingsSync:" << why);
    logCycleEnd("cancelled");
    setState(FolderSyncState::Idle);
}

// The cycle's one summary line, once. Counts and enums only: never a value, a path, the scope or
// an ETag (they name the account), so the destructor may call it at any time.
void SettingsSyncController::logCycleEnd(const char *outcome, const char *detail, int applied, int held)
{
    if (!m_cycleLog.open)
        return;
    m_cycleLog.open = false;
    const char *origin = "?";
    switch (m_cycleLog.origin) {
    case CycleOrigin::Button: origin = "sync-now"; break;
    case CycleOrigin::SwitchOn: origin = "switch-on"; break;
    case CycleOrigin::Automatic: origin = triggerName(m_cycleLog.trigger); break;
    }
    QString o = QString::fromLatin1(outcome);
    if (detail)
        o += QLatin1Char(':') + QString::fromLatin1(detail);
    const qint64 ms = m_cycleLog.clock.isValid() ? m_cycleLog.clock.elapsed() : 0;
    const QString line =
        QStringLiteral("SettingsSync: cycle outcome=%1 origin=%2 http=%3 requests=%4 ms=%5 applied=%6 held=%7")
            .arg(o, QString::fromLatin1(origin), httpClass(m_cycleLog.lastStatus))
            .arg(m_requestsSent - m_cycleLog.requestsAtStart)
            .arg(ms)
            .arg(applied)
            .arg(held);
    qInfo().noquote() << "[TalQ]" << line;
}

void SettingsSyncController::setState(FolderSyncState state, FolderSyncPause pause, bool accountNotReady)
{
    if (state != FolderSyncState::Paused)
        pause = FolderSyncPause::None;
    if (state != FolderSyncState::Waiting)
        accountNotReady = false;
    if (state == m_state && pause == m_pause && accountNotReady == m_accountNotReady)
        return;
    m_state = state;
    m_pause = pause;
    m_accountNotReady = accountNotReady;
    emit stateChanged();
}
