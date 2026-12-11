#pragma once

#include <QList>
#include <QSet>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QDateTime>
#include <climits>

/**
 * Which received voice messages have been heard, per account, on this PC only.
 * "Heard" means playback started once. Same rule as TalQ for Android
 * (PlayedVoiceStore.kt): the first time this runs for an account a cutoff time
 * is stored, and everything older counts as heard, so years of history do not
 * light up at once.
 *
 * Kept in the shared settings store under `voice/played/<scope>/` (the scope is
 * talq::accountScopeKey, 16 hex), as one comma-joined list of message ids,
 * capped at kCap with the oldest marks dropped first. Read into memory when the
 * account is set: unplayed() is paint-safe and never touches the store.
 */
class PlayedVoiceStore
{
public:
    static constexpr int kCap = 2000;

    // An empty scope (signed out) makes every message count as heard.
    void setAccount(const QString &scope)
    {
        if (scope == m_scope)
            return;
        m_scope = scope;
        m_heard.clear();
        m_order.clear();
        m_cutoff = LLONG_MAX;
        if (m_scope.isEmpty())
            return;
        QSettings store(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
        const QString cutoffKey = prefix() + QStringLiteral("cutoff");
        if (!store.contains(cutoffKey))
            store.setValue(cutoffKey, QDateTime::currentSecsSinceEpoch());
        bool ok = false;
        const qint64 cutoff = store.value(cutoffKey).toLongLong(&ok);
        m_cutoff = ok ? cutoff : LLONG_MAX;
        const QStringList ids = store.value(prefix() + QStringLiteral("heard")).toString()
                                    .split(QLatin1Char(','), Qt::SkipEmptyParts);
        for (const QString &s : ids) {
            const int id = s.toInt(&ok);
            if (ok && id > 0 && !m_heard.contains(id)) {
                m_heard.insert(id);
                m_order.append(id);
            }
        }
    }

    // `timestamp`: the message's, in seconds.
    bool unplayed(int messageId, qint64 timestamp) const
    {
        return !m_scope.isEmpty() && messageId > 0 && timestamp > m_cutoff
            && !m_heard.contains(messageId);
    }

    void mark(int messageId)
    {
        if (m_scope.isEmpty() || messageId <= 0 || m_heard.contains(messageId))
            return;
        m_heard.insert(messageId);
        m_order.append(messageId);
        while (m_order.size() > kCap)
            m_heard.remove(m_order.takeFirst());
        QStringList ids;
        ids.reserve(m_order.size());
        for (int id : std::as_const(m_order))
            ids.append(QString::number(id));
        QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ"))
            .setValue(prefix() + QStringLiteral("heard"), ids.join(QLatin1Char(',')));
    }

private:
    QString prefix() const { return QStringLiteral("voice/played/") + m_scope + QLatin1Char('/'); }

    QString m_scope;
    qint64 m_cutoff = LLONG_MAX;
    QSet<int> m_heard;
    QList<int> m_order;   // oldest mark first, for the cap
};
