#pragma once
// Keeps this device's per-topic seen points (ThreadListModel) in step with the user's other
// devices through the server app `talq_thread_read`. Rules: core/TopicSeenSyncLogic.h.
//
// Off unless the server advertises the app (setEnabled from the capabilities): without it nothing
// is sent or asked and every device keeps its own points, as before.
//
//  - A local seen point rose (ThreadListModel::seenSaved): the buckets of that room above what the
//    server is known to hold are POSTed, ~2 s later and once per room for all changes in between.
//    A failure is retried on the room's next change or the next room-list refresh. Nothing waits
//    for an answer.
//  - GET /seen (all rooms) when the app is found (start, sign-in) and on room-list refreshes at most
//    every 30 s; GET /seen/{token} on the push `talq_thread_read {"token":...}`. Each answer is merged
//    into the local points by max (never lowering one), and the room's topic strip and its grey
//    number are counted again.
#include "core/ApiClient.h"
#include "core/ChatSyncLogic.h"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QTimer>

class ThreadListModel;
class ConversationListModel;

class TopicSeenSync : public QObject
{
    Q_OBJECT
public:
    TopicSeenSync(ApiClient *api, ThreadListModel *threads, ConversationListModel *conversations,
                  QObject *parent = nullptr);

    // On when the signed-in account's server has the app. Turning it off (sign-out, another server)
    // forgets everything and drops the answers still out.
    void setEnabled(bool on);
    bool isEnabled() const { return m_enabled; }

    // A notify_push text message. True when it is this app's (`talq_thread_read ...`): the caller then
    // needs no general refresh for it. Handled only while enabled.
    bool handlePush(const QString &message);

    // The room list was refreshed: retry failed sends, and ask for all rooms (at most every 30 s).
    void onListRefreshed();

    // A room's local seen points were written.
    void onSeenSaved(const QString &token);

private:
    void fetchAll(bool force);
    void fetchRoom(const QString &token);
    void flush();
    void send(const QString &token);
    // A server map for `token`: remembered as what the server holds, merged into the local points.
    void applyServer(const QString &token, const talq::SeenFloors &server);
    void schedule(const QString &token);

    ApiClient *m_api;
    QPointer<ThreadListModel> m_threads;
    QPointer<ConversationListModel> m_conversations;
    bool m_enabled = false;
    int m_gen = 0;                              // bumped when turned off: older answers are dropped
    QTimer m_debounce;
    QHash<QString, talq::SeenFloors> m_serverKnown;   // what the server holds, as far as known
    QSet<QString> m_pending;                    // rooms to send at the next flush
    QSet<QString> m_sending;                    // a POST is out
    QSet<QString> m_sendAgain;                  // changed while its POST was out
    QSet<QString> m_failed;                     // retried on the next room-list refresh
    QSet<QString> m_fetching;                   // a GET /seen/{token} is out
    QSet<QString> m_fetchAgain;                 // pushed again while it was out
    bool m_fetchingAll = false;
    qint64 m_lastFetchAllMs = 0;
};
