#include "ShiftStatusService.h"

#include "core/CtiService.h"
#include "core/TalqLog.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QUrl>

#include <string>
#include <vector>

namespace {

// Shift state moves on the order of minutes -- a roster is a day, a break is
// tens of minutes. Polling faster would cost the ERP a query per client per
// tick and tell nobody anything new.
//
// Deliberately NOT piggybacked on ConversationListModel::fetchUserStatuses():
// that path already runs more often than its own 60 s timer implies (every
// refresh() ends by calling it, and the 30 s fallback timer fires refresh()),
// so riding it would roughly triple this feature's request rate for no gain.
constexpr int kPollMs = 120000;
constexpr int kAskAgainMs = 5000;

QString g_refusedKey;

bool isLoopback(const QUrl &url)
{
    const QString h = url.host().toLower();
    return h == QLatin1String("localhost") || h == QLatin1String("127.0.0.1")
           || h == QLatin1String("::1");
}

} // namespace

ShiftStatusService::ShiftStatusService(QObject *parent)
    : QObject(parent)
    , m_net(new QNetworkAccessManager(this))
{
    m_timer.setInterval(kPollMs);
    connect(&m_timer, &QTimer::timeout, this, &ShiftStatusService::fetchDue);

    m_breakExpiry.setSingleShot(true);
    connect(&m_breakExpiry, &QTimer::timeout, this, [this]() {
        emit statusesChanged();   // the painters re-ask withBreakEnd(), which now says nothing
        armBreakExpiry();
    });
}

bool ShiftStatusService::keyRefused()
{
    return !g_refusedKey.isEmpty() && g_refusedKey == CtiService::token();
}

void ShiftStatusService::start()
{
    if (!m_timer.isActive())
        m_timer.start();
    fetchDue();
}

void ShiftStatusService::stop()
{
    m_timer.stop();
}

talq::ShiftState ShiftStatusService::stateFor(const QString &userId) const
{
    const auto it = m_cache.constFind(userId);
    return it == m_cache.constEnd() ? talq::ShiftState::Unknown : it->state;
}

QString ShiftStatusService::labelFor(const QString &userId) const
{
    const auto it = m_cache.constFind(userId);
    return it == m_cache.constEnd() ? QString() : it->label;
}

QString ShiftStatusService::withBreakEnd(const QString &userId, const QString &text) const
{
    const auto it = m_cache.constFind(userId);
    if (it == m_cache.constEnd())
        return text;
    const qint64 until = talq::shiftBreakUntilToShow(
        it->state, it->breakTimes, QDateTime::currentSecsSinceEpoch());
    if (until <= 0)
        return text;
    // QDateTime::fromSecsSinceEpoch is in local time; ShortFormat is the system's own style for
    // a clock time ("14:30" or "2:30 PM").
    const QString clock = QLocale::system().toString(
        QDateTime::fromSecsSinceEpoch(until).time(), QLocale::ShortFormat);
    // The label can carry details of its own after a separator ("On break · clocked in 07:02").
    // The end time belongs to the state's words and the details follow as their own part,
    // "On break until 14:08 · clocked in 07:02"; the time added at the very end read as one
    // muddle ("On break - in 07:02 until 14:08").
    static const QString seps[] = {QStringLiteral(" - "), QStringLiteral(" · "),
                                   QStringLiteral(" – "), QStringLiteral(" — ")};
    qsizetype cut = -1, sepLen = 0;
    for (const QString &s : seps) {
        const qsizetype i = text.indexOf(s);
        if (i > 0 && (cut < 0 || i < cut)) {
            cut = i;
            sepLen = s.size();
        }
    }
    const QString words = cut > 0 ? text.left(cut).trimmed() : text;
    const QString details = cut > 0 ? text.mid(cut + sepLen).trimmed() : QString();
    const QString withEnd = tr("%1 until %2").arg(words, clock);
    return details.isEmpty() ? withEnd : withEnd + QStringLiteral(" · ") + details;
}

void ShiftStatusService::armBreakExpiry()
{
    m_breakExpiry.stop();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    qint64 next = 0;
    for (auto it = m_cache.constBegin(); it != m_cache.constEnd(); ++it) {
        const qint64 until = talq::shiftBreakUntilToShow(it->state, it->breakTimes, now);
        if (until > 0 && (next == 0 || until < next))
            next = until;
    }
    if (next == 0)
        return;
    // One second past the end, so the repaint finds it strictly in the past. Capped so a far-off
    // time never overflows a timer's int; the next answer or expiry re-arms it anyway.
    const qint64 ms = qMin<qint64>((next - now) * 1000 + 1000, 24LL * 3600 * 1000);
    m_breakExpiry.start(static_cast<int>(ms));
}

void ShiftStatusService::observe(const QStringList &userIds)
{
    bool addedSomethingUnknown = false;
    for (const QString &id : userIds) {
        if (id.isEmpty())
            continue;
        m_observed.insert(id);
        if (!m_cache.contains(id))
            addedSomethingUnknown = true;
    }
    // Opening a conversation should not wait up to two minutes for the first
    // answer, but a scroll that reveals only already-known colleagues must not
    // trigger a request either.
    if (addedSomethingUnknown)
        fetchDue();
}

void ShiftStatusService::fetchDue()
{
    if (m_inFlight || keyRefused())
        return;

    const QUrl base = CtiService::erpBaseUrl();
    if (base.isEmpty() || CtiService::token().isEmpty())
        return;   // unconfigured or unpaired: dormant, not broken

    // This request carries the agent's own credential. The https-or-loopback
    // gate exists on exactly ONE of CtiService's three ERP calls, so there is
    // nothing here to inherit it from -- plain http off-loopback would leak a
    // working ERP credential to anyone on the path.
    if (base.scheme().toLower() != QLatin1String("https") && !isLoopback(base)) {
        TWARN("shift-status skipped: ERP address must use https://");
        return;
    }

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    std::vector<std::string> want;
    want.reserve(static_cast<std::size_t>(m_observed.size()));
    for (const QString &id : m_observed) {
        const auto it = m_cache.constFind(id);
        if (it == m_cache.constEnd() || talq::shiftEntryIsStale(it->fetchedAtMs, now))
            want.push_back(id.toStdString());
    }

    const std::vector<std::string> batch = talq::buildShiftBatch(want);
    if (batch.empty())
        return;

    QStringList asked;
    QJsonArray names;
    asked.reserve(static_cast<int>(batch.size()));
    for (const std::string &s : batch) {
        const QString id = QString::fromStdString(s);
        asked << id;
        names.append(id);
    }

    // String concatenation, NOT QUrl::resolved(). A site's ERP base may carry
    // a path segment (a locale prefix, say), and resolved() with an
    // absolute-path child silently discards it -- which shows up much later as
    // a redirect that downgrades the POST to a GET.
    QString endpoint = base.toString();
    while (endpoint.endsWith(QLatin1Char('/')))
        endpoint.chop(1);
    endpoint += QStringLiteral("/api/v1/hr/shift-status");

    QNetworkRequest req(QUrl{endpoint});
    // X-API-Key, NOT "Authorization: Bearer". Some deployments strip the
    // Authorization header before the application sees it, and the request
    // then fails as a permission error rather than an auth one -- which looks
    // exactly like "this colleague has no data". Same rule as the CTI lookup.
    const QString key = CtiService::token();
    req.setRawHeader("X-API-Key", key.toUtf8());
    req.setRawHeader("Accept", "application/json");
    req.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/json"));
    req.setTransferTimeout(15'000);

    const QJsonObject payload{{QStringLiteral("nc_usernames"), names}};

    m_inFlight = true;
    QNetworkReply *reply = m_net->post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, asked, key]() {
        reply->deleteLater();
        m_inFlight = false;
        if (key != CtiService::token()) {   // paired again meanwhile: an answer about the old key
            fetchDue();
            return;
        }

        const int status =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 401 || status == 403) {
            if (m_doubtedKey != key) {
                m_doubtedKey = key;
                QTimer::singleShot(kAskAgainMs, this, &ShiftStatusService::fetchDue);
                return;
            }
            TWARN("shift-status: the ERP refused the key twice, not asking again with it");
            g_refusedKey = key;
            // What was known is not kept: nobody will tell us when it changes.
            m_cache.clear();
            m_breakExpiry.stop();
            emit statusesChanged();
            emit refused();
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            TLOG_NET("shift-status lookup failed:" << reply->errorString());
            return;   // fail closed and silent; the cache keeps what it had
        }
        m_doubtedKey.clear();
        applyReply(reply->readAll(), asked);
    });
}

void ShiftStatusService::applyReply(const QByteArray &body, const QStringList &asked)
{
    const QJsonObject root = QJsonDocument::fromJson(body).object();
    const QJsonObject data = root.contains(QStringLiteral("data"))
                                 ? root.value(QStringLiteral("data")).toObject()
                                 : root;
    const QJsonObject statuses = data.value(QStringLiteral("statuses")).toObject();

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    bool changed = false;

    // Stamp EVERY name we asked about, including any the server omitted.
    // Without this an unmapped colleague would never acquire a fetchedAtMs,
    // stay permanently stale, and be re-requested on every single tick.
    for (const QString &id : asked) {
        Entry entry;
        entry.fetchedAtMs = now;

        const QJsonObject o = statuses.value(id).toObject();
        entry.state = talq::shiftStateFromWire(
            o.value(QStringLiteral("state")).toString().toStdString());
        const QString rawLabel = o.value(QStringLiteral("label")).toString();
        entry.label = QString::fromStdString(talq::sanitizeShiftLabel(rawLabel.toStdString()));
        // The shift server adds the colleague's clock-in or clock-out (the fingerprint punch) as
        // "- in 07:02" or "- out 16:05", which reads as nothing on its own; it becomes a part of
        // its own: "On break · clocked in 07:02". Matched on the label as sent: the length cap
        // applies to the words before it, never to the time.
        static const QRegularExpression punchRe(
            QStringLiteral("^(.*\\S)\\s+-\\s+(in|out)\\s+(\\d{1,2}:\\d{2})$"),
            QRegularExpression::CaseInsensitiveOption);
        const QRegularExpressionMatch punch = punchRe.match(rawLabel);
        if (punch.hasMatch())
            entry.label = (punch.captured(2).compare(QLatin1String("in"), Qt::CaseInsensitive) == 0
                               ? tr("%1 \u00B7 clocked in %2") : tr("%1 \u00B7 clocked out %2"))
                              .arg(QString::fromStdString(talq::sanitizeShiftLabel(
                                       punch.captured(1).toStdString())),
                                   punch.captured(3));
        // Optional break times: absent, mistyped or on any other state they are 0 and ignored.
        const QJsonValue since = o.value(QStringLiteral("since"));
        const QJsonValue until = o.value(QStringLiteral("until"));
        entry.breakTimes = talq::shiftBreakTimesFor(
            entry.state,
            talq::shiftTimeFromWire(since.isDouble(), since.toDouble()),
            talq::shiftTimeFromWire(until.isDouble(), until.toDouble()));

        const auto it = m_cache.constFind(id);
        if (it == m_cache.constEnd() || it->state != entry.state || it->label != entry.label
            || it->breakTimes.since != entry.breakTimes.since
            || it->breakTimes.until != entry.breakTimes.until)
            changed = true;
        m_cache.insert(id, entry);
    }

    armBreakExpiry();
    if (changed)
        emit statusesChanged();
}
