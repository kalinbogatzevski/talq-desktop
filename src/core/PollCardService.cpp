#include "core/PollCardService.h"

#include "core/ApiClient.h"

#include <QDateTime>
#include <QJsonArray>
#include <QStringList>
#include <QTimer>

namespace {
constexpr int kMaxInFlight = 2;
constexpr int kMaxEntries = 200;
// An open poll on screen is asked for again when what is held is older than this (a notice may
// have been missed, asleep); an ended one never changes.
constexpr qint64 kFreshMs = 60'000;
}

talq::PollCard talq::PollCard::from(const QJsonObject &poll)
{
    PollCard c;
    const QJsonArray options = poll.value(QStringLiteral("options")).toArray();
    if (options.isEmpty()) return c;
    const QJsonObject votes = poll.value(QStringLiteral("votes")).toObject();
    const int voters = poll.value(QStringLiteral("numVoters")).toInt(0);
    c.ended = poll.value(QStringLiteral("status")).toInt(0) != 0;
    QList<int> own;
    for (const QJsonValue &v : poll.value(QStringLiteral("votedSelf")).toArray()) own << v.toInt();
    const bool hidden = poll.value(QStringLiteral("resultMode")).toInt(0) == 1;

    const auto text = [&options](int i) { return options.at(i).toString().simplified(); };
    const auto names = [&text, &options](const QList<int> &which) {
        QStringList l;
        for (int i : which) if (i >= 0 && i < options.size()) l << text(i);
        return l.join(QStringLiteral(", "));
    };
    const QString people = voters == 1 ? QObject::tr("1 person voted") : QObject::tr("%1 people voted").arg(voters);

    if (!c.ended && own.isEmpty()) {
        c.kind = Kind::Vote;
        const QString count = QObject::tr("%1 answers").arg(options.size());
        c.foot = voters > 0 ? count + QStringLiteral(" · ") + people : count;
        return c;
    }
    if (!c.ended && hidden) {
        c.kind = Kind::Mine;
        c.answer = names(own);
        c.mine = true;
        c.foot = QObject::tr("You voted · results when the poll ends");
        return c;
    }
    int most = 0;
    QList<int> leaders;
    for (int i = 0; i < options.size(); ++i) {
        const int n = votes.value(QStringLiteral("option-") + QString::number(i)).toInt(0);
        if (n > most) { most = n; leaders.clear(); }
        if (n == most && n > 0) leaders << i;
    }
    if (leaders.isEmpty()) {
        c.kind = Kind::Nobody;
        c.foot = QObject::tr("Ended · nobody voted");
        return c;
    }
    c.kind = Kind::Answer;
    c.answer = names(leaders);
    c.share = voters > 0 ? qBound(0.0, double(most) / voters, 1.0) : 0.0;
    for (int i : own) c.mine = c.mine || leaders.contains(i);
    if (c.ended)
        c.foot = QObject::tr("Ended · %1").arg(people);
    else if (c.mine)
        c.foot = people;
    else
        c.foot = people + QStringLiteral(" · ") + QObject::tr("you chose %1").arg(names(own));
    return c;
}

PollCardService::PollCardService(QObject *parent) : QObject(parent) {}

void PollCardService::setApi(ApiClient *api) { m_api = api; }

void PollCardService::clear()
{
    ++m_generation;
    m_entries.clear();
    m_queue.clear();
    m_inFlight = 0;
}

talq::PollCard PollCardService::lookup(const QString &token, int pollId) const
{
    return m_entries.value(keyOf(token, pollId)).card;
}

void PollCardService::observe(const QString &token, int pollId)
{
    const auto it = m_entries.constFind(keyOf(token, pollId));
    if (it != m_entries.constEnd()
        && (it->loading || it->card.ended
            || QDateTime::currentMSecsSinceEpoch() - it->askedAtMs < kFreshMs))
        return;
    queue(token, pollId);
}

void PollCardService::touch(const QString &token, int pollId)
{
    const auto it = m_entries.find(keyOf(token, pollId));
    if (it == m_entries.end()) return;       // its card was never on screen: asked for when it is
    if (it->loading) it->again = true;
    else queue(token, pollId);
}

void PollCardService::queue(const QString &token, int pollId)
{
    if (!m_api || token.isEmpty() || pollId <= 0) return;
    for (const Want &w : std::as_const(m_queue))
        if (w.id == pollId && w.token == token) return;
    m_queue.append({token, pollId});
    if (m_pumpScheduled) return;
    m_pumpScheduled = true;
    // From the event loop: observe() is called while painting.
    QTimer::singleShot(0, this, [this]() {
        m_pumpScheduled = false;
        pump();
    });
}

void PollCardService::pump()
{
    while (m_api && m_inFlight < kMaxInFlight && !m_queue.isEmpty()) {
        const Want w = m_queue.takeLast();   // the newest is what is being looked at
        const QString key = keyOf(w.token, w.id);
        if (m_entries.size() >= kMaxEntries && !m_entries.contains(key)) m_entries.clear();
        Entry &e = m_entries[key];
        e.loading = true;
        e.again = false;
        e.askedAtMs = QDateTime::currentMSecsSinceEpoch();
        ++m_inFlight;
        const QPointer<PollCardService> guard(this);
        const int generation = m_generation;
        m_api->fetchPoll(w.token, w.id, [this, guard, generation, w, key](bool ok, const QJsonObject &poll, int) {
            if (!guard || generation != m_generation) return;
            --m_inFlight;
            const auto it = m_entries.find(key);
            if (it != m_entries.end()) {
                it->loading = false;
                // A failure keeps what was known; it is asked again when it is old enough.
                if (ok) it->card = talq::PollCard::from(poll);
                if (it->again) queue(w.token, w.id);
                if (ok) emit changed();
            }
            pump();
        });
    }
}
