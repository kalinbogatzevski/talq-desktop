#include "core/CallLog.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QSettings>

namespace talq {

static constexpr int kMaxEntries = 200;
static constexpr qint64 kSkew = 60;   // between this computer's clock and the server's, seconds

static QString settingsKey(const QString &scope) { return QStringLiteral("Calls/") + scope; }

void CallLog::setAccount(const QString &scope)
{
    if (scope == m_scope) return;
    m_scope = scope;
    m_entries.clear();
    m_readUpTo.clear();
    m_declinedAt.clear();
    m_lookedAt = 0;
    if (!m_scope.isEmpty()) {
        const QJsonObject kept = QJsonDocument::fromJson(QSettings().value(settingsKey(m_scope)).toByteArray()).object();
        // The first time: the calls of the past are no news.
        m_lookedAt = kept.value(QLatin1String("looked")).toInteger(QDateTime::currentSecsSinceEpoch());
        const QJsonObject rooms = kept.value(QLatin1String("rooms")).toObject();
        for (auto it = rooms.begin(); it != rooms.end(); ++it) m_readUpTo.insert(it.key(), it.value().toInteger());
        for (const QJsonValue &v : kept.value(QLatin1String("calls")).toArray()) {
            const QJsonArray a = v.toArray();
            const int kind = a.at(1).toInt(-1);
            if (a.size() != 5 || kind < 0 || kind > int(CallKind::Declined)) continue;
            m_entries.append({ a.at(0).toString(), CallKind(kind), a.at(2).toInteger(), a.at(3).toInt(), a.at(4).toInteger() });
        }
        if (kept.isEmpty()) save();
    }
    emit changed();
}

void CallLog::forget()
{
    if (!m_scope.isEmpty()) QSettings().remove(settingsKey(m_scope));
    setAccount(QString());
}

void CallLog::take(const QString &token, const CallScan &scan)
{
    if (m_scope.isEmpty()) return;
    m_readUpTo.insert(token, scan.upTo);
    for (CallEntry e : scan.calls) {
        const qint64 no = m_declinedAt.value(token);
        if (e.kind == CallKind::Missed && no >= e.at - kSkew && no <= e.end + kSkew) e.kind = CallKind::Declined;
        m_entries.removeIf([&e](const CallEntry &old) { return old.id == e.id && old.token == e.token; });
        m_entries.append(e);
    }
    if (!scan.calls.isEmpty()) {
        std::stable_sort(m_entries.begin(), m_entries.end(), [](const CallEntry &a, const CallEntry &b) { return a.at > b.at; });
        if (m_entries.size() > kMaxEntries) m_entries.resize(kMaxEntries);
    }
    save();
    if (!scan.calls.isEmpty()) emit changed();
}

void CallLog::declined(const QString &token)
{
    if (!m_scope.isEmpty() && !token.isEmpty()) m_declinedAt.insert(token, QDateTime::currentSecsSinceEpoch());
}

void CallLog::looked()
{
    if (m_scope.isEmpty() || m_entries.isEmpty() || m_entries.first().at <= m_lookedAt) return;
    m_lookedAt = m_entries.first().at;
    save();
    emit changed();
}

void CallLog::save() const
{
    QJsonObject rooms;
    for (auto it = m_readUpTo.begin(); it != m_readUpTo.end(); ++it) rooms.insert(it.key(), it.value());
    QJsonArray calls;
    for (const CallEntry &e : m_entries) calls.append(QJsonArray{ e.token, int(e.kind), e.at, e.seconds, e.id });
    const QJsonObject all{ { QStringLiteral("looked"), m_lookedAt }, { QStringLiteral("rooms"), rooms }, { QStringLiteral("calls"), calls } };
    QSettings().setValue(settingsKey(m_scope), QJsonDocument(all).toJson(QJsonDocument::Compact));
}

} // namespace talq
