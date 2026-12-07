#pragma once

// EntryController -- which way in to the account's Nextcloud the app uses (#185).
// ApiClient does the transport (the entry list, the active entry, the one request
// hook and the cookie jar: core/EntryTransport.h); this runs the pure rules of
// core/EntryPointPolicy.h on top of it: the /status.php checks, the start race of a
// restore, failover, going back home, and a 401 through a door.
// Spec: docs/superpowers/specs/2026-12-07-server-entry-failover-design.md, 5.2 to 5.6
// and the [ENTRY] log lines of 5.12.
//
// The entry list is home plus the doors the organisation's signed brand file lists
// AND the user has accepted, and only while signed in to that organisation's server
// (TalQEntry::organisationEntryList). With home alone nothing here runs: no checks,
// no timers, one log line. Nothing about the choice is written to disk (D12).
//
// A network change (QNetworkInformation, loaded only once the account has doors)
// clears the dead hold-downs learnt on the old network and starts again from home:
// the app goes home at once and the start race runs again with home's status.php
// (spec 5.15 rule 20, why=network), held back while a call rings or runs. A failover
// round or an earlier network change's race still running then is dropped first: it
// was checking the old network. The restore's own race is left to finish. Without a
// backend for it, coming to the front still checks home, and the back-home schedule
// does the rest.
//
// What the user sees (5.12): nothing on a switch. Settings > Account says "Connected
// through <host>" while on a door (activeDoorHost), and the diagnostics (the Home
// screen's SERVER tile, "Collect diagnostics") list every entry with its last check
// (statusLines). A Debug build also takes the test override of 5.14 (TALQ_TEST_ENTRIES,
// TALQ_TEST_ENTRY_PIN; EntryController.cpp, EntryPointPolicy.h).

#include "core/EntryPointPolicy.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <vector>

class ApiClient;

class EntryController : public QObject
{
    Q_OBJECT
public:
    explicit EntryController(ApiClient *api, QObject *parent = nullptr);
    ~EntryController() override;

    // What holds a switch (a call, D9) and going home (a transfer as well), read at
    // the moment of asking. Unset = nothing holds.
    void setSwitchGates(std::function<talq::entry::SwitchGates()> gates);

    // The restore's first request (cloud/user) has just gone to home: start the
    // 1.5 s race (spec 5.5). Nothing happens when there are no doors.
    void beginStartRace();
    // The race may still put the app on a door: a failed restore waits for it.
    bool startRaceRunning() const { return m_race.running(); }
    // True only while a switch caused by an answer is being made (home answered while
    // a door was provisional, or a door's 401 cleared through another entry). Read by
    // AuthManager's activeEntryChanged handler: that answer settles cloud/user, so no
    // second copy is sent (spec 5.15 rule 19).
    bool switchFollowsAnAnswer() const { return m_switchOnAnswer; }

    // The door the app reaches the server through now (its host, and port when not
    // 443); empty on home and for an account without doors.
    QString activeDoorHost() const;
    // Diagnostics (spec 5.12): one line per entry, home first, with its last health
    // check (result, round trip, clock time), whether it is held down, and which one
    // is active. Empty for an account without doors, so nothing new shows there.
    QStringList statusLines() const;

public slots:
    // A call or a transfer may have ended: a failover or a race a call held runs now,
    // and going home is checked again.
    void onGatesChanged();

signals:
    // The start race has ended, whatever its outcome.
    void startRaceEnded();
    // A door's 401 is settled (D10). confirmed: home or a second entry refused the
    // password too, so it is refused (as a 401 through home is today). false: an
    // authenticated cloud/user got a 2xx (the server answers again, spec 5.15 rule 8),
    // or the entry list dropped the door (no verdict).
    void doorAuthSettled(bool confirmed);
    // What activeDoorHost() and statusLines() say may have changed: a check landed,
    // the active entry or the list changed. Never with home alone from the start.
    void statusChanged();

private:
    using Health = talq::entry::Health;
    using HealthReading = talq::entry::HealthReading;
    using ProbeWhy = talq::entry::ProbeWhy;
    using SwitchReason = talq::entry::SwitchReason;
    using HoldReason = talq::entry::HoldReason;

    qint64 now() const { return m_clock.elapsed(); }
    // False while the test override pins an entry (5.14): then nothing is chosen
    // automatically (no start race, failover, going home or switch of any kind).
    // Always true in a release build.
    bool automaticChoice() const { return m_pin < 0; }
    int entryCount() const;
    QString hostOf(int entry) const;
    talq::entry::SwitchGates gates() const;
    bool callHolds() const;

    void applyEntries();
    // The test override's pin (5.14), against the list now in force; sets m_pin. In a
    // release build it only clears m_pin.
    void applyTestPin();
    // A new entry list replaced before. When both have doors, the hold-downs, a door's
    // 401 check, the last checks and the back-home schedule are kept by host (spec
    // 5.15 rules 3 and 21); otherwise everything learnt goes.
    void newList(const QList<QUrl> &before);
    // userCheck: the reply is an authenticated GET cloud/user (spec 5.15 rule 9).
    void onReplyRead(int entry, int reading, int httpStatus, bool userCheck);

    // One GET <entry>/status.php, ended at 5 s; done gets the reading and the round
    // trip. Logs the [ENTRY] probe line. The check of an older list never calls done.
    void check(int entry, ProbeWhy why, std::function<void(const HealthReading &, qint64)> done);
    void hold(int entry, HoldReason why);
    // provisional: the start race's door, which home takes back the moment it
    // answers; it does not start the back-home schedule. afterAnswer: an answer caused
    // it (switchFollowsAnAnswer), as provisional-home and door401 switches always are.
    void switchTo(int entry, SwitchReason reason, bool provisional = false, bool afterAnswer = false);

    // 5.4: a 502/503/504, or a door's 400, came back through entry.
    void checkGatewayAnswer(int entry);
    // Failover and the offline re-check (5.5): every candidate is checked, a healthy
    // one twice, then pickFailover. Each round ends in ApiClient::entryChoiceDone.
    bool beforeOffline();
    bool offlineRecheck();
    void failoverFromActive();
    void startRound(const std::vector<int> &candidates);
    void sampleRound(int round, int entry, int sample);
    void endRound(int pick);   // pick < 0: pickFailover over what came back

    void raceStep(talq::entry::StartRace::Step step);
    // startup for the restore's race, network for the race after a network change.
    ProbeWhy raceWhy() const { return m_raceNetwork ? ProbeWhy::Network : ProbeWhy::Startup; }
    void startNetworkRace();
    void checkHome();

    // 5.5: a new network may reach what the old one could not. The backend is loaded
    // the first time the list has doors; the burst of events a change brings is
    // settled first (m_netSettle).
    void watchNetwork();
    void onNetworkChanged();

    void onUnauthorized(int via);
    // A door's 401 check has just opened (or opened again for a door still held for a
    // 401, rule 11): authenticated traffic waits, and the probe may go at once.
    void startDoorAuth();
    void sendDoorAuthProbe();
    void endDoorAuth(bool confirmed, int door, int probes, int via);
    // The stop a move held for a call kept on (rule 13) is lifted: the server answers again.
    void liftHeldMove();

    void schedule();
    void onWake();

    QPointer<ApiClient> m_api;
    std::function<talq::entry::SwitchGates()> m_gates;
    QElapsedTimer m_clock;
    QTimer m_wake;
    int m_gen = 0;   // bumps with every new entry list: answers about an older list are dropped
    bool m_loggedHomeOnly = false;

    talq::entry::HoldDowns m_holds;
    talq::entry::StartRace m_race;
    std::vector<int> m_raceDoors;
    bool m_raceNetwork = false;   // the race running is the one after a network change (rule 20)
    int m_raceSeq = 0;            // bumps with every race: a late check of an earlier one is dropped
    bool m_switchOnAnswer = false;   // switchFollowsAnAnswer()
    talq::entry::BackHome m_back;
    talq::entry::DoorAuthCheck m_auth;
    int m_authSeq = 0;   // bumps when a door-401 check starts: a late probe answer of an earlier one is dropped
    int m_authProbeMissed = -1;   // the entry whose last door-401 probe got no HTTP answer: passed over once

    bool m_roundRunning = false;
    int m_round = 0;
    int m_roundPending = 0;
    std::vector<talq::entry::EntrySample> m_samples;
    bool m_failoverWanted = false;      // a call held a failover: it runs when the call ends (D9)
    bool m_netRaceWanted = false;       // a call held the network race: it runs when the call ends
    QUrl m_moveWanted;                  // a call held the move after a cleared door 401 (rule 13)
    std::vector<char> m_gatewayCheck;   // per entry: a check after a gateway answer is in flight
    talq::entry::SwitchGates m_lastGates;

    QTimer m_netSettle;
    bool m_netWatched = false;   // the network-change backend was asked for (once)

    // The last /status.php check of each entry, for statusLines(). Memory only (D12),
    // cleared with every new list.
    struct LastCheck {
        bool done = false;
        talq::entry::HealthReading reading;
        qint64 ms = 0;
        QDateTime at;
    };
    std::vector<LastCheck> m_lastCheck;

    // The test override (5.14). Set only in a Debug build; a release build keeps -1
    // and false. m_pin: the entry every request goes to, with no automatic choice.
    int m_pin = -1;
    bool m_fromOverride = false;   // the doors came from the override, not the brand file
};
