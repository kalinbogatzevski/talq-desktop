#pragma once

#include "core/CallHistoryLogic.h"

#include <QHash>
#include <QObject>

namespace talq {

/**
 * The account's calls, newest first, as CallHistory reads them from the chats, kept for the next start. No name is kept:
 * who it was comes from the conversation list. Gone with the sign-out.
 */
class CallLog : public QObject
{
    Q_OBJECT
public:
    explicit CallLog(QObject *parent = nullptr) : QObject(parent) {}

    // The account whose calls these are (accountScopeKey); empty: nobody's, and nothing is kept.
    void setAccount(const QString &scope);
    // Signed out: nothing of the account stays.
    void forget();
    bool active() const { return !m_scope.isEmpty(); }

    const QVector<CallEntry> &entries() const { return m_entries; }
    // Up to which message a room was read; 0 = never.
    qint64 readUpTo(const QString &token) const { return m_readUpTo.value(token); }
    void take(const QString &token, const CallScan &scan);
    // Declined here just now: only this computer knows, the server tells of a missed call.
    void declined(const QString &token);

    // Missed calls that began after this (unix seconds) are new.
    qint64 lookedAt() const { return m_lookedAt; }
    void looked();

signals:
    void changed();

private:
    void save() const;

    QString m_scope;
    QVector<CallEntry> m_entries;
    QHash<QString, qint64> m_readUpTo;
    qint64 m_lookedAt = 0;
    QHash<QString, qint64> m_declinedAt;   // the last one of a room, unix seconds, until its call is read
};

} // namespace talq
