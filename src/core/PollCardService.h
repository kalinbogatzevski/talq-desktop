#pragma once

// What the poll cards in the chat say: the vote to give, the answer that leads, or who won.
//
// A poll's message holds only its question, so the rest is asked for once its card is on screen
// (observe(), which only queues: painting never opens a socket) and again when the server says
// that somebody voted or that the poll ended (touch(), from the room's own notices).

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>

class ApiClient;

namespace talq {

struct PollCard
{
    enum class Kind {
        Unknown,   // not asked yet, or not to be had
        Vote,      // open, and this user has not voted
        Answer,    // `answer` leads, or won
        Mine,      // voted; the results stay hidden until it ends, so `answer` is the user's own
        Nobody,    // ended without a vote
    };
    Kind kind = Kind::Unknown;
    QString answer;
    double share = 0.0;      // of the people who voted
    bool mine = false;       // `answer` is (one of) the user's own
    bool ended = false;
    QString foot;            // the line under it

    // From the server's poll (PollDialog reads the same).
    static PollCard from(const QJsonObject &poll);
};

} // namespace talq

class PollCardService : public QObject
{
    Q_OBJECT
public:
    explicit PollCardService(QObject *parent = nullptr);

    void setApi(ApiClient *api);     // not owned
    void clear();                    // another account: nothing of this one is shown to it

    talq::PollCard lookup(const QString &token, int pollId) const;   // never asks
    void observe(const QString &token, int pollId);                  // its card is being painted
    void touch(const QString &token, int pollId);                    // it changed: ask again

signals:
    void changed();

private:
    struct Entry {
        talq::PollCard card;
        qint64 askedAtMs = 0;
        bool loading = false;
        bool again = false;          // it changed while it was asked for
    };
    struct Want { QString token; int id; };
    void queue(const QString &token, int pollId);
    void pump();
    static QString keyOf(const QString &token, int pollId)
    { return token + QLatin1Char('/') + QString::number(pollId); }

    QPointer<ApiClient> m_api;
    QHash<QString, Entry> m_entries;
    QList<Want> m_queue;
    int m_inFlight = 0;
    int m_generation = 0;
    bool m_pumpScheduled = false;
};
