#pragma once

// Colleague shift status -- the network half.
//
// All of the reasoning lives in ShiftStatusLogic.h, which is pure and tested.
// This owns three things and nothing else: a cache keyed on the colleague's
// Nextcloud user id, one timer, and one HTTP call.
//
// The division of labour with the painters matters. Painters DECLARE what is
// on screen via observe(); this service decides what to fetch and when. A
// painter must never start a network request from inside a paint path -- paint
// runs on every scroll, resize and repaint, and a fetch there would be
// unbounded.
//
// Nothing here is brand-specific. The ERP address and the credential are
// settings shared with CtiService, so the generic build has the feature and
// any organisation can point it at their own implementation of the protocol.

#include "core/ShiftStatusLogic.h"

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

class QNetworkAccessManager;

class ShiftStatusService : public QObject
{
    Q_OBJECT

public:
    explicit ShiftStatusService(QObject *parent = nullptr);

    // Never blocks and never fetches -- safe to call from a paint path.
    // An absent colleague is Unknown, which draws nothing.
    talq::ShiftState stateFor(const QString &userId) const;
    QString          labelFor(const QString &userId) const;

    // `text` (the chip's words) with " until HH:MM" added to its first part while the colleague
    // is on a break the server gave an end time for and that end is still ahead; details after a
    // separator in the label follow as their own part ("On break until 14:08 · clocked in 07:02").
    // Otherwise `text` unchanged, which is all an answer without a time ever gets. The time is local, in the system's own 12/24 h
    // style. Sync and paint-safe, like the two above.
    QString          withBreakEnd(const QString &userId, const QString &text) const;

    // "These colleagues are on screen." Coalesced into the next batch; a
    // colleague who scrolls out simply stops being refreshed.
    void observe(const QStringList &userIds);

    // Idempotent, and safe to call again after settings change.
    void start();
    void stop();

    // The ERP refused the key this computer is paired with (twice in a row). Holds for that key
    // only: pairing again or unpairing ends it.
    static bool keyRefused();

signals:
    // Emitted once per applied batch, and only when something actually
    // changed -- a repaint of every surface is not free.
    void statusesChanged();
    void refused();

private:
    struct Entry {
        talq::ShiftState state = talq::ShiftState::Unknown;
        QString          label;
        talq::ShiftBreakTimes breakTimes;   // UTC seconds; only ever set for OnBreak
        qint64           fetchedAtMs = 0;
    };

    void fetchDue();
    void armBreakExpiry();
    void applyReply(const QByteArray &body, const QStringList &asked);

    QHash<QString, Entry> m_cache;      // Nextcloud user id -> entry
    QSet<QString>         m_observed;   // what the painters say is on screen
    QTimer                m_timer;
    // Fires when the nearest shown break end passes, so "until 12:30" goes away on its own: a
    // server that keeps answering on_break with the same end changes nothing else to repaint on.
    QTimer                m_breakExpiry;
    QNetworkAccessManager *m_net = nullptr;
    bool                  m_inFlight = false;

    // A key that got one 401/403. It is asked about once more a few seconds later, because a
    // database error in the ERP can look the same; the second one makes it refused, and then it
    // is not sent again.
    QString               m_doubtedKey;
};
