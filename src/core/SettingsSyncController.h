#pragma once

// SettingsSyncController -- keeps this account's eight synced settings (theme, chat background, list
// sort and filter, message sound, call ringtone, "Count muted chats", the call background)
// in step with ONE small file in the user's own Nextcloud Files (/.talq-settings.json in the DAV
// home), over WebDAV. Opt-in, off by default. GUI thread only; a child of MainWindow, created next to the folder sync controller and
// independent of it (they never share a request, a timer or a state). It never shows anything.
// Spec: docs/superpowers/specs/2026-12-07-settings-sync-design.md ("The cycle", "Triggers",
// "Turning it on, off, signing out"). The pure rules are core/SettingsSyncLogic.h.
//
// ONE CYCLE (the order is the safety argument):
//   1. guards: on, attached, nothing in flight, the canonical uid known (else Waiting, "account not
//      ready", nothing sent; the next trigger looks again);
//   2. snapshot: a fresh QSettings("TalQ", "TalQ") (after sync() where the store is a file; the
//      Windows registry is read live), so another install of TalQ on this PC is seen; the eight native values, the sidecar and the nudge times; the claims (M1) are
//      stamped ONCE here and kept through every re-GET of the cycle;
//   3. GET (20 s, no redirect followed), decode strictly; a newer or an unreadable file pauses and
//      is never written over. A 2xx body past 65536 bytes is aborted and Unreadable; any other answer
//      is judged by its status alone (its body is not read past 65536 bytes either), and one whose
//      status is not known yet when it passes the cap is a transient retry (readOverCapAnswer);
//   4. merge (per-key last writer wins);
//   5. upload only when the merge says so, always conditional: If-None-Match: * for a 404,
//      If-Match with the GET's ETag byte for byte otherwise (a zero-byte file included), and a
//      replacing PUT no sooner than replaceGapMs after the GET's answer. 412 (or 404 on the PUT):
//      re-GET after 200 to 800 ms, at most 3 PUTs, then Waiting; the folder controller's
//      self-inconsistent-412 count applies; three creates all refused while every GET said 404
//      pause as ServerUnsupported (that server refuses to create a file that does not exist);
//   6. apply through MainWindow's setters (the applier), skipping a HELD key: one whose stored value
//      changed since the snapshot because the user changed it meanwhile (M8). A stored value that
//      already is the one to apply (the other install of TalQ on this PC applied it) is applied
//      again, never held;
//   7. record: the sidecar, re-read just before it is written, with only the keys this cycle changed
//      replaced (a held key: M8 (a) or (b); SettingsSyncLogic.h sidecarToRecord), "last synced", one
//      log line.
// Write order: PUT, native apply, sidecar (S22). A crash anywhere repeats an idempotent cycle.
//
// No capability probe (S13), no notices (S17), no network call at quit, no poll unless a TalQ window
// is active (S15; MainWindow judges that for the whole application, not for its own window).
// syncNow() is the user's button only: it overrides every pause but AuthRefused.
// Every automatic trigger goes through startFromTrigger(), which obeys every pause (QuotaFull's
// slow step excepted) and the backoff. enable() clears every pause.
//
// LOGGING. One qInfo line per cycle, counts only (never a value, a path, the account or the server):
//   SettingsSync: cycle outcome=<o> origin=<trigger> http=<class> requests=<n> ms=<n> applied=<n> held=<n>

#include "core/FolderSyncPolicy.h"
#include "core/SettingsSyncLogic.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

#include <functional>
#include <optional>

class ApiClient;
class QNetworkReply;
class QSettings;

class SettingsSyncController : public QObject
{
    Q_OBJECT
public:
    // What started an automatic cycle.
    enum class Trigger {
        Login,          // loginDelayMs after attach with the switch on
        Activation,     // a TalQ window became active (at most every activationGapMs)
        Deactivation,   // no TalQ window active any more, or hidden: a push, when one is pending
        Edit,           // the local-change debounce
        Reachability,   // the server answers again
        Poll,           // every pollMs, only while a TalQ window is active
        Backoff,        // the ladder's timer after a transient failure
        SlowStep,       // Paused(QuotaFull)'s retry on the slowest step
    };

    // Applies synced values through the app's own setters (MainWindow). Called synchronously from
    // the cycle; every value in the map is one this app can show. Nudges that the setters fire
    // while it runs are ignored.
    using Applier = std::function<void(const talq::settingssync::LocalMap &values)>;

    explicit SettingsSyncController(ApiClient *api, QObject *parent = nullptr);
    ~SettingsSyncController() override;

    // The gaps and timeouts (folder sync's FolderSyncTiming numbers, S15/S16).
    void setTiming(const talq::FolderSyncTiming &t);
    void setApplier(Applier applier);

    // Sign-in (or start-up with a saved session). enabledAtAttach is the switch as MainWindow read
    // it; windowActive says whether a TalQ window is active now (the poll runs only then). Never
    // writes the switch, never sends a request by itself: with the switch on it arms the sign-in
    // pull. Attaching the scope already held does nothing; another scope first detaches the old one
    // and forgets its sidecar and device id (an account switch).
    void attach(const QString &scopeKey, bool enabledAtAttach, bool windowActive);

    // Sign-out (forgetSidecar true: the sidecar and the account's device id go, so the next sign-in is
    // a first contact with a new id, S12) or quit (false: both kept, so a change made in the last
    // seconds is found by the diff at the next start). No network call.
    void detach(bool forgetSidecar);

    // The user turned the switch ON (MainWindow has written enabled=true). Deletes any old sidecar and
    // the account's device id with it (S11), makes a new id, clears every pause and runs a FIRST
    // CONTACT at once.
    // A 401/403 in that first cycle turns the switch back off: enableFinished(false, reason).
    void enable();
    // The user turned the switch OFF (MainWindow has written enabled=false). Aborts what is in
    // flight, stops every timer, deletes the sidecar. Nothing more is sent; the file stays.
    void disable();
    // "Sync now".
    void syncNow();

    // MainWindow's hooks; each is judged here (gaps, pauses, backoff, in-flight guard). The window
    // ones are the APPLICATION's edges: a TalQ window became active when none was, or none is active
    // any more. Moving between TalQ's own windows is neither.
    void onWindowActivated();
    // mayPush false: only the poll stops. For a deactivation while a quit may be under way (a real
    // close of the main window, which the call window can outlive): no network call at quit (S15).
    void onWindowDeactivated(bool mayPush = true);
    // Whether a TalQ window was active at the last edge (or at attach): MainWindow compares with it.
    bool windowActive() const { return m_windowActive; }
    void onReachabilityRestored();
    // A writer of one of the eight settings fired. Ignored while an apply runs and when the key's
    // value equals the one recorded at the last agreement; otherwise its time is kept (in memory) and
    // the debounce armed.
    void noteLocalChange(const QString &key);

    talq::FolderSyncState state() const { return m_state; }
    talq::FolderSyncPause pause() const { return m_pause; }
    bool accountNotReady() const { return m_accountNotReady; }
    qint64 lastSyncedMs() const { return m_lastSyncedMs; }   // wall clock, display only; 0 = never
    bool isAttached() const { return m_attached; }
    bool isEnabled() const { return m_attached && m_enabled; }

signals:
    void stateChanged();
    // The first cycle after the switch was turned on ended: ok, or refused with 401/403 (then the
    // controller is off again and MainWindow writes enabled=false and puts the switch back).
    void enableFinished(bool ok, const QString &reasonText);

private:
    enum class Remote { Absent, ZeroBytes, Present };
    enum class CycleOrigin { Button, Automatic, SwitchOn };

    struct Nudge {
        qint64 wallMs = 0;    // the time of the change, stamped into "t" (M1)
        quint64 seq = 0;      // the order of nudges, to tell one made during a cycle from one before
    };

    struct Cycle {
        QString path;
        bool uploaded = false;
        int putAttempts = 0;
        bool onlyRefusedCreates = true;   // every PUT so far was a create answered 412
        // The snapshot (step 2), kept through every re-GET of this cycle.
        talq::settingssync::LocalMap local;
        std::optional<talq::settingssync::SidecarMap> sidecar;
        talq::settingssync::EntryMap claims;
        quint64 snapshotSeq = 0;
        // The GET (step 3), done again after a 412.
        Remote remote = Remote::Absent;
        QElapsedTimer getAnswered;   // the replace gap's clock
        talq::settingssync::EntryMap remoteEntries;
        QByteArray etag;
        QByteArray ifMatchSent;      // empty for If-None-Match: *
        talq::settingssync::MergeOutcome merged;
    };

    struct CycleLog {
        bool open = false;
        CycleOrigin origin = CycleOrigin::Automatic;
        Trigger trigger = Trigger::Poll;
        QElapsedTimer clock;
        int requestsAtStart = 0;
        int lastStatus = -1;   // -1: no answer yet; 0: no HTTP status
    };

    void startFromTrigger(Trigger trigger);
    void startCycle(CycleOrigin origin, Trigger trigger = Trigger::Poll);
    bool lastAttemptOlderThan(qint64 ms) const;
    bool pushPending() const;
    void armEditDebounce();
    qint64 ladderWaitMs(int failures) const;
    void stopTimers();
    void endFlight();
    void resetSession();
    void abortReply();
    void ensureDeviceId(QSettings &s);
    std::optional<talq::settingssync::SidecarMap> readSidecar(QSettings &s) const;
    void writeSidecar(const talq::settingssync::SidecarMap &entries);
    void removeSidecar(const QString &scopeKey);
    void takeSnapshot();
    void sendGet();
    void onGetFinished(QNetworkReply *reply, quint64 gen);
    void mergeAndUpload();
    void sendPut(const QByteArray &body);
    void onPutFinished(QNetworkReply *reply, quint64 gen);
    void scheduleReGet();
    void applyAndRecord();
    void turnOff();
    void endAuthRefused();
    void endPaused(talq::FolderSyncPause reason);
    void endTransient(const char *why);
    void endQuietly(const char *why);
    void logCycleEnd(const char *outcome, const char *detail = nullptr, int applied = 0, int held = 0);
    void setState(talq::FolderSyncState state, talq::FolderSyncPause pause = talq::FolderSyncPause::None,
                  bool accountNotReady = false);

    QPointer<ApiClient> m_api;
    talq::FolderSyncTiming m_timing;
    Applier m_applier;

    bool m_attached = false;
    bool m_enabled = false;
    bool m_windowActive = false;
    QString m_scope;              // the account's scope key, captured at attach
    QString m_deviceId;
    quint64 m_gen = 0;            // bumped by attach, detach, enable and disable
    QPointer<QNetworkReply> m_reply;
    bool m_getOverCap = false;      // the GET's body passed the cap: readOverCapAnswer decides
    int m_getOverCapStatus = 0;     // the status it had then (0: not known yet)
    bool m_getRedirected = false;
    bool m_inFlight = false;
    bool m_applying = false;      // the applier is on the stack: its own nudges are not changes
    bool m_firstAfterToggle = false;   // the switch was turned on and no cycle has answered yet
    Cycle m_cycle;
    CycleLog m_cycleLog;
    int m_requestsSent = 0;

    talq::FolderSyncState m_state = talq::FolderSyncState::Off;
    talq::FolderSyncPause m_pause = talq::FolderSyncPause::None;
    bool m_accountNotReady = false;
    qint64 m_lastSyncedMs = 0;
    int m_failures = 0;
    talq::SelfInconsistent412Tracker m_412;

    QMap<QString, Nudge> m_nudges;   // in memory only: a restart stamps a pending change "now"
    quint64 m_nudgeSeq = 0;

    QTimer m_loginTimer;
    QTimer m_pollTimer;
    QTimer m_editTimer;
    QTimer m_backoffTimer;
    QTimer m_slowStepTimer;
    bool m_backoff = false;
    QElapsedTimer m_lastAttempt;
    QElapsedTimer m_editClock;        // started by the first nudge no snapshot has taken yet
    bool m_editDuringFlight = false;
};
