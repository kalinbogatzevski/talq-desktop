#pragma once

#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>

class ApiClient;
class ConversationListModel;

namespace talq {

class CallLog;

/**
 * Reads the account's calls out of the chats into the CallLog (core/CallHistoryLogic.h has the how). A room whose last
 * entry is about a call, or whose call has just ended, is read at once; all others only when the list of calls is opened.
 * Each room from where the last reading stopped. Reading moves no read marker and takes no notification down.
 */
class CallHistory : public QObject
{
    Q_OBJECT
public:
    CallHistory(ApiClient *api, ConversationListModel *chats, CallLog *log, QObject *parent = nullptr);

    void setUser(const QString &userId);   // empty: signed out
    // The list of calls is opened: everything that is not read yet.
    void catchUp();
    bool reading() const { return m_running > 0 || !m_queue.isEmpty(); }

signals:
    void readingChanged();

private:
    void onListRefreshed();
    void queue(const QString &token);
    void next();
    void read(const QString &token);

    ApiClient *m_api;
    ConversationListModel *m_chats;
    CallLog *m_log;
    QString m_user;
    QStringList m_queue;
    QSet<QString> m_reading;
    QSet<QString> m_withCall;      // rooms a call ran in at the last look
    QHash<QString, int> m_askedAt; // the last entry a room was read for: a call without an end is not asked for again and again
    int m_running = 0;
    int m_generation = 0;          // another account: answers on their way are not ours
    bool m_catchUpWanted = false;  // opened before the conversation list was there
};

} // namespace talq
