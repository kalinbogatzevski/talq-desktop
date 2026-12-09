#include "core/Organisation.h"

#include "core/InstanceProfile.h"
#include "core/org/InviteCode.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QtConcurrent>
#include <memory>
#include <string>

#ifdef Q_OS_WIN
#include <windows.h>
#include <wincred.h>
#endif

using namespace talq::org;

Organisation *Organisation::s_instance = nullptr;

namespace {

constexpr qint64 kDayMs = 24LL * 3600 * 1000;
// A real brand file is 218622 bytes; anything over 512 KiB is refused.
constexpr qint64 kMaxBody = 512 * 1024;
const QString kPublicBase = QStringLiteral("https://kalinbogatzevski.github.io/talq-brands/v1/");
// Mirror on the organisation's own server, for PCs that cannot reach the public host.
const QString kMirrorPath = QStringLiteral("/talq/brands/v1/");

std::wstring credTarget()
{
    return std::wstring(talq::profile::credentialPrefix()) + L"Organisation";
}

bool saveKeys(const DerivedKeys &k)
{
#ifdef Q_OS_WIN
    QByteArray blob = k.fileId + k.aesKey;
    const std::wstring t = credTarget();
    CREDENTIALW c = {};
    c.Type = CRED_TYPE_GENERIC;
    c.TargetName = const_cast<LPWSTR>(t.c_str());
    c.CredentialBlobSize = static_cast<DWORD>(blob.size());
    c.CredentialBlob = reinterpret_cast<LPBYTE>(blob.data());
    c.Persist = CRED_PERSIST_LOCAL_MACHINE;
    const bool ok = CredWriteW(&c, 0);
    blob.fill('\0');
    return ok;
#else
    Q_UNUSED(k)
    return false;
#endif
}

std::optional<DerivedKeys> loadKeys()
{
#ifdef Q_OS_WIN
    PCREDENTIALW c = nullptr;
    const std::wstring t = credTarget();
    if (!CredReadW(t.c_str(), CRED_TYPE_GENERIC, 0, &c))
        return std::nullopt;
    std::optional<DerivedKeys> out;
    if (c->CredentialBlobSize == 48) {
        QByteArray b(reinterpret_cast<const char *>(c->CredentialBlob), 48);
        DerivedKeys k;
        k.fileId = b.left(16);
        k.aesKey = b.mid(16, 32);
        b.fill('\0');
        out = k;
    }
    CredFree(c);
    return out;
#else
    return std::nullopt;
#endif
}

void deleteKeys()
{
#ifdef Q_OS_WIN
    const std::wstring t = credTarget();
    CredDeleteW(t.c_str(), CRED_TYPE_GENERIC, 0);
#endif
}

bool writeFileAtomic(const QString &path, const QByteArray &bytes)
{
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.write(bytes);
    return f.commit();
}

QByteArray readFile(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QString normServer(QString s)
{
    s = s.trimmed();
    while (s.endsWith(QLatin1Char('/')))
        s.chop(1);
    return s;
}

// The applied file's doors, less those a newer file held for a server or ERP change no
// longer lists (spec 5.15 rule 3): only these may be used or offered for a tap.
// (entriesAwaitingTap: the doors of the first list that the second one does not name.)
QStringList stillListed(const QStringList &fileEntries, const QStringList &withdrawn)
{
    return talq::org::entriesAwaitingTap(fileEntries, withdrawn);
}

} // namespace

Organisation::Organisation(QNetworkAccessManager *nam, QObject *parent)
    : QObject(parent)
    , m_nam(nam)
{
    s_instance = this;
    m_refreshTimer = new QTimer(this);
    m_refreshTimer->setInterval(6 * 3600 * 1000);
    connect(m_refreshTimer, &QTimer::timeout, this, &Organisation::refreshIfDue);
    connect(this, &Organisation::candidateReady, this, [this]() {
        if (m_autoUse) {
            m_autoUse = false;
            takeCandidate(false);   // nobody typed the code: its doors wait for a tap
        }
    });
    connect(this, &Organisation::lookUpFailed, this, [this](const QString &message) {
        if (m_autoUse) {
            m_autoUse = false;
            qWarning() << "Organisation: the branded install's organisation could not be applied:" << message;
        }
    });
}

Organisation::~Organisation()
{
    if (s_instance == this)
        s_instance = nullptr;
}

Organisation *Organisation::instance()
{
    return s_instance;
}

QString Organisation::orgDir() const
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/org");
}

QPixmap Organisation::pixmapOf(const QByteArray &png)
{
    QPixmap p;
    if (!png.isEmpty())
        p.loadFromData(png, "PNG");
    return p;
}

void Organisation::loadAtStart()
{
    m_active.reset();
    m_activeLogo = QPixmap();
    const QByteArray env = readFile(orgDir() + QStringLiteral("/envelope.json"));
    if (env.isEmpty())
        return;
    const std::optional<DerivedKeys> keys = loadKeys();
    if (!keys) {
        qWarning() << "Organisation: a stored brand without its keys -- ignoring it";
        return;
    }
    const std::optional<OpenedBrand> opened = openEnvelope(env, keys->fileId);
    if (!opened) {
        // An envelope that no longer verifies (e.g. its key was withdrawn) ends organisation mode.
        qWarning() << "Organisation: the stored brand no longer verifies -- organisation mode ends";
        clear();
        return;
    }
    const QJsonObject st = QJsonDocument::fromJson(readFile(orgDir() + QStringLiteral("/state.json"))).object();
    Held h;
    h.brand = *opened;
    h.keys = *keys;
    h.sourceUrl = st.value(QStringLiteral("source")).toString();
    h.etag = st.value(QStringLiteral("etag")).toString();
    // The doors the user accepted. A state.json without the key was written by a build
    // that did not know "entries", and such a build takes a file that adds a door
    // without asking. So with no key, no door counts as accepted.
    QStringList record;
    const QJsonArray accepted = st.value(QStringLiteral("entriesAccepted")).toArray();
    for (const QJsonValue &v : accepted) {
        if (v.isString())
            record.append(v.toString());
    }
    // The doors a held newer file no longer lists (rule 3). No key: none.
    const QJsonArray withdrawn = st.value(QStringLiteral("entriesWithdrawn")).toArray();
    for (const QJsonValue &v : withdrawn) {
        if (v.isString())
            h.withdrawnEntries.append(v.toString());
    }
    h.acceptedEntries =
        talq::org::acceptedEntries(stillListed(h.brand.payload.entries, h.withdrawnEntries), record);
    m_nextRefreshAtMs = static_cast<qint64>(st.value(QStringLiteral("nextRefreshAt")).toDouble());
    // The first start of another app version fetches at once: it may read keys the last one ignored.
    m_refreshedFor = st.value(QStringLiteral("refreshedFor")).toString();
    if (m_refreshedFor != QCoreApplication::applicationVersion())
        m_nextRefreshAtMs = 0;
    m_active = h;
    m_activeLogo = pixmapOf(h.brand.payload.logoPng);
    qInfo() << "Organisation: using" << h.brand.payload.name << "id" << h.brand.payload.id;
    if (const qsizetype waiting = entriesToAccept().size())
        qInfo() << "Organisation:" << waiting << "way(s) in not accepted yet -- not used";
    m_refreshTimer->start();
    QTimer::singleShot(30 * 1000, this, &Organisation::refreshIfDue);
}

QString Organisation::displayName() const
{
    return m_active ? m_active->brand.payload.name : QStringLiteral("TalQ");
}

QString Organisation::appTitle() const
{
    if (!m_active)
        return QStringLiteral("TalQ");
    const QString n = m_active->brand.payload.name;
    return n.contains(QLatin1String("TalQ"), Qt::CaseInsensitive) ? n : n + QStringLiteral(" TalQ");
}

QPixmap Organisation::logo() const
{
    if (m_active && !m_activeLogo.isNull())
        return m_activeLogo;
    return QPixmap(QStringLiteral(":/logo.png"));
}

QString Organisation::server() const
{
    return m_active ? m_active->brand.payload.server : QString();
}

QString Organisation::welcome() const
{
    return m_active ? m_active->brand.payload.welcome : QString();
}

QStringList Organisation::usableEntries() const
{
    return m_active ? m_active->acceptedEntries : QStringList();
}

QStringList Organisation::entriesToAccept() const
{
    return m_active ? talq::org::entriesAwaitingTap(
                          stillListed(m_active->brand.payload.entries, m_active->withdrawnEntries),
                          m_active->acceptedEntries)
                    : QStringList();
}

bool Organisation::acceptEntries(const QStringList &shown)
{
    if (!m_active)
        return false;
    // A tap accepts only the doors it showed, and only those the active file still
    // lists. A refresh between the prompt and the tap may have taken one away, also by
    // a newer file that is held (an offer row on screen from before it).
    const QStringList now = talq::org::acceptedEntries(
        stillListed(m_active->brand.payload.entries, m_active->withdrawnEntries), m_active->acceptedEntries + shown);
    if (now == m_active->acceptedEntries)
        return true;
    Held h = *m_active;
    h.acceptedEntries = now;
    if (!store(h))
        return false;
    m_active = h;
    qInfo() << "Organisation:" << now.size() << "way(s) in accepted";
    emit changed();
    return true;
}

QPixmap Organisation::candidateLogo() const
{
    return m_candidate ? pixmapOf(m_candidate->brand.payload.logoPng) : QPixmap();
}

QStringList Organisation::sourcesFor(const DerivedKeys &keys, const QString &mirrorServer) const
{
    const QString name = brandFileName(keys.fileId);
    QStringList urls{kPublicBase + name};
    const QString m = normServer(mirrorServer);
    if (m.startsWith(QLatin1String("https://")))
        urls << m + kMirrorPath + name;
    return urls;
}

void Organisation::lookUp(const QString &typedCode, const QString &mirrorServer)
{
    cancelLookUp();
    m_autoUse = false;
    const ParsedCode pc = parseInviteCode(typedCode);
    if (pc.state != CodeState::Valid) {
        emit lookUpFailed(tr("Check the code"));
        return;
    }
    m_lookUpBusy = true;
    m_lookUpMirror = normServer(mirrorServer);
    const quint64 gen = ++m_gen;
    // PBKDF2, 200 000 rounds: off the GUI thread.
    auto *watch = new QFutureWatcher<DerivedKeys>(this);
    connect(watch, &QFutureWatcher<DerivedKeys>::finished, this, [this, watch, gen]() {
        const DerivedKeys k = watch->result();
        watch->deleteLater();
        if (gen != m_gen)
            return;   // cancelled or superseded
        if (!k.isValid()) {
            m_lookUpBusy = false;
            emit lookUpFailed(tr("This code could not be checked"));
            return;
        }
        fetchAll(k, sourcesFor(k, m_lookUpMirror), QString(), QString(), false);
    });
    const QString symbols = pc.symbols;
    watch->setFuture(QtConcurrent::run([symbols]() { return deriveKeys(symbols); }));
}

void Organisation::adoptFromHandoff()
{
    if (m_active || m_lookUpBusy)
        return;
    const QString path = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
                       + QStringLiteral("/TalQ/org-handoff.json");
    const QJsonObject r = QJsonDocument::fromJson(readFile(path)).object();
    if (r.value(QStringLiteral("kind")).toString() != QLatin1String("talq-org-handoff")
        || r.value(QStringLiteral("format")).toInt() != 1
        || !r.value(QStringLiteral("consumedAt")).toString().isEmpty())
        return;
    const QString code = r.value(QStringLiteral("orgCode")).toString();
    if (code.isEmpty())
        return;
    qInfo() << "Organisation: applying the organisation of the branded install";
    lookUp(code, r.value(QStringLiteral("server")).toString());
    m_autoUse = m_lookUpBusy;   // set after lookUp(), which clears a pending auto-use
}

void Organisation::cancelLookUp()
{
    ++m_gen;
    m_lookUpBusy = false;
    m_candidate.reset();
}

void Organisation::fetchAll(const DerivedKeys &keys, const QStringList &urls, const QString &etagFor,
                            const QString &etag, bool forRefresh)
{
    struct Agg {
        int pending = 0;
        bool done = false;
        bool sawBad = false;
        bool saw404 = false;
        bool saw304 = false;
    };
    auto agg = std::make_shared<Agg>();
    agg->pending = static_cast<int>(urls.size());
    const quint64 gen = m_gen;
    // All sources at once, so a PC that cannot reach one does not wait for its timeout.
    for (const QString &u : urls) {
        QNetworkRequest req{QUrl(u)};
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
        req.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
        req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
        req.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
        req.setRawHeader("User-Agent", "TalQ");
        req.setTransferTimeout(30 * 1000);
        if (!etag.isEmpty() && u == etagFor)
            req.setRawHeader("If-None-Match", etag.toUtf8());
        QNetworkReply *r = m_nam->get(req);
        connect(r, &QNetworkReply::downloadProgress, r, [r](qint64 got, qint64) {
            if (got > kMaxBody)
                r->abort();
        });
        connect(r, &QNetworkReply::finished, this, [this, r, agg, keys, u, gen, forRefresh]() {
            r->deleteLater();
            if (agg->done)
                return;
            if (!forRefresh && gen != m_gen) {
                agg->done = true;   // the look-up was cancelled
                return;
            }
            const int code = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            std::optional<Held> got;
            if (r->error() == QNetworkReply::OperationCanceledError) {
                agg->sawBad = true;   // aborted for size
            } else if (r->error() == QNetworkReply::NoError && code == 200) {
                const QByteArray body = r->readAll();
                std::optional<OpenedBrand> ob;
                if (body.size() <= kMaxBody)
                    ob = openBrandFile(body, keys);
                if (ob) {
                    Held h;
                    h.brand = *ob;
                    h.keys = keys;
                    h.sourceUrl = u;
                    h.etag = QString::fromUtf8(r->rawHeader("ETag"));
                    got = h;
                } else {
                    agg->sawBad = true;
                }
            } else if (code == 304) {
                agg->saw304 = true;
            } else if (code == 404) {
                agg->saw404 = true;
            }   // anything else: no connection from this source
            if (got) {
                agg->done = true;
                if (forRefresh) {
                    finishRefresh(Outcome::Ok, got);
                } else {
                    m_candidate = got;
                    finishLookUp(Outcome::Ok);
                }
                return;
            }
            if (--agg->pending > 0)
                return;
            agg->done = true;
            const Outcome o = agg->sawBad ? Outcome::Bad
                            : agg->saw304 ? Outcome::NotModified
                            : agg->saw404 ? Outcome::NotFound
                                          : Outcome::NoConnection;
            if (forRefresh)
                finishRefresh(o, std::nullopt);
            else
                finishLookUp(o);
        });
    }
}

void Organisation::finishLookUp(Outcome outcome)
{
    m_lookUpBusy = false;
    switch (outcome) {
    case Outcome::Ok:
        emit candidateReady();
        return;
    case Outcome::NotFound:
        emit lookUpFailed(tr("No organisation has this code"));
        return;
    case Outcome::NoConnection:
        emit lookUpFailed(tr("No connection"));
        return;
    case Outcome::NotModified:
    case Outcome::Bad:
        emit lookUpFailed(tr("This code could not be checked"));
        return;
    }
}

bool Organisation::useCandidate()
{
    return takeCandidate(true);
}

// typed: the user typed the code and was shown the organisation before taking it, and
// that accepts the doors its file lists. The handoff record of a retired branded install
// applies its code with nobody looking (m_autoUse), so those doors wait for a tap, as
// added doors do.
bool Organisation::takeCandidate(bool typed)
{
    if (!m_candidate)
        return false;
    Held h = *m_candidate;
    m_candidate.reset();
    h.acceptedEntries = typed ? h.brand.payload.entries : QStringList();
    if (!store(h))
        return false;
    QFile::remove(orgDir() + QStringLiteral("/pending.json"));
    m_active = h;
    m_activeLogo = pixmapOf(h.brand.payload.logoPng);
    scheduleNextRefresh();
    m_refreshTimer->start();
    qInfo() << "Organisation: now using" << h.brand.payload.name << "id" << h.brand.payload.id;
    emit changed();
    return true;
}

void Organisation::clear()
{
    deleteKeys();
    const QString d = orgDir();
    for (const char *f : {"envelope.json", "state.json", "pending.json"})
        QFile::remove(d + QLatin1Char('/') + QLatin1String(f));
    const bool was = m_active.has_value();
    m_active.reset();
    m_candidate.reset();
    m_activeLogo = QPixmap();
    m_refreshTimer->stop();
    if (was)
        qInfo() << "Organisation: no longer used";
    emit changed();
}

bool Organisation::store(const Held &held)
{
    const QString d = orgDir();
    if (!QDir().mkpath(d)) {
        qWarning() << "Organisation: cannot create" << d;
        return false;
    }
    if (!saveKeys(held.keys)) {
        qWarning() << "Organisation: cannot store the keys in Credential Manager";
        return false;
    }
    if (!writeFileAtomic(d + QStringLiteral("/envelope.json"), held.brand.envelope)) {
        qWarning() << "Organisation: cannot write the brand";
        return false;
    }
    QJsonObject st;
    st.insert(QStringLiteral("issued"), static_cast<double>(held.brand.payload.issued));
    st.insert(QStringLiteral("source"), held.sourceUrl);
    st.insert(QStringLiteral("etag"), held.etag);
    st.insert(QStringLiteral("nextRefreshAt"), static_cast<double>(m_nextRefreshAtMs));
    st.insert(QStringLiteral("refreshedFor"), m_refreshedFor);
    st.insert(QStringLiteral("entriesAccepted"), QJsonArray::fromStringList(held.acceptedEntries));
    st.insert(QStringLiteral("entriesWithdrawn"), QJsonArray::fromStringList(held.withdrawnEntries));
    return writeFileAtomic(d + QStringLiteral("/state.json"), QJsonDocument(st).toJson(QJsonDocument::Compact));
}

void Organisation::scheduleNextRefresh()
{
    // Next check: in 2 to 5 days.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_nextRefreshAtMs = now + 2 * kDayMs + static_cast<qint64>(QRandomGenerator::global()->bounded(3.0) * kDayMs);
    m_refreshedFor = QCoreApplication::applicationVersion();
    if (m_active)
        store(*m_active);
}

void Organisation::refreshIfDue()
{
    if (!m_active || m_refreshBusy)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool due = now >= m_nextRefreshAtMs || m_nextRefreshAtMs > now + 5 * kDayMs;
    if (!due)
        return;
    m_refreshBusy = true;
    fetchAll(m_active->keys, sourcesFor(m_active->keys, m_active->brand.payload.server),
             m_active->sourceUrl, m_active->etag, true);
}

void Organisation::finishRefresh(Outcome outcome, std::optional<Held> fresh)
{
    m_refreshBusy = false;
    if (!m_active)
        return;
    // The organisation may have changed while the refresh was on its way.
    if (fresh && (fresh->keys.fileId != m_active->keys.fileId || fresh->brand.payload.id != m_active->brand.payload.id))
        return;
    switch (outcome) {
    case Outcome::Ok: {
        qint64 pendingIssued = -1;   // a held change: nothing at or below it is taken
        const QByteArray pend = readFile(orgDir() + QStringLiteral("/pending.json"));
        if (!pend.isEmpty())
            if (const auto held = openEnvelope(pend, m_active->keys.fileId))
                pendingIssued = held->payload.issued;
        switch (decideReplay(&m_active->brand.payload, fresh->brand.payload, pendingIssued)) {
        case ReplayDecision::Accept:
            // Accepted doors stay accepted while the file lists them. A door the file adds
            // waits for a tap, and one it takes away is gone at once.
            fresh->acceptedEntries = talq::org::acceptedEntries(fresh->brand.payload.entries, m_active->acceptedEntries);
            store(*fresh);
            m_active = *fresh;
            m_activeLogo = pixmapOf(m_active->brand.payload.logoPng);
            qInfo() << "Organisation: brand updated, issued" << m_active->brand.payload.issued;
            if (const qsizetype waiting = entriesToAccept().size())
                qInfo() << "Organisation:" << waiting << "way(s) in not accepted yet -- not used";
            emit changed();
            break;
        case ReplayDecision::Same:
            m_active->sourceUrl = fresh->sourceUrl;
            m_active->etag = fresh->etag;
            break;
        case ReplayDecision::Refuse:
            qWarning() << "Organisation: refused a brand file not newer than the one held";
            break;
        case ReplayDecision::HoldPending: {
            // A changed server or ERP address is never applied by itself. It is kept in
            // pending.json; desktop has nothing yet that offers it to the user.
            // Spec 5.15 rule 3: a door this newer file no longer lists stops at once, even
            // though the file itself is held. The record of accepted doors narrows (kept in
            // the active file's order), and the door is no longer offered for a tap either
            // (withdrawnEntries): the applied file still lists it, and a Use tap would
            // otherwise send the password to it again. Both are stored before the held file
            // is written; nothing else of the held file applies. Recomputed from the applied
            // file each time, so a door a later held file lists again is offered again (it
            // needs a new tap). Without "entries" nothing changes here.
            const QStringList withdrawn =
                talq::org::entriesAwaitingTap(m_active->brand.payload.entries, fresh->brand.payload.entries);
            const QStringList narrowed =
                talq::org::acceptedEntries(m_active->acceptedEntries, fresh->brand.payload.entries);
            const qsizetype dropped = m_active->acceptedEntries.size() - narrowed.size();
            const bool doorsChanged = dropped > 0 || withdrawn != m_active->withdrawnEntries;
            if (doorsChanged) {
                Held h = *m_active;
                h.acceptedEntries = narrowed;
                h.withdrawnEntries = withdrawn;
                // Used no more from now on even if the disk refuses the write: the next
                // refresh narrows the stored record again.
                if (!store(h))
                    qWarning() << "Organisation: could not store the narrowed list of ways in";
                m_active = h;
            }
            writeFileAtomic(orgDir() + QStringLiteral("/pending.json"), fresh->brand.envelope);
            qInfo() << "Organisation: a newer brand changes the server or ERP address -- held";
            if (dropped > 0)
                qInfo() << "Organisation: the held brand no longer lists" << dropped << "way(s) in -- no longer used";
            // Settings rebuilds its offer rows, and the entry list follows the record.
            if (doorsChanged)
                emit changed();
            break;
        }
        }
        scheduleNextRefresh();
        return;
    }
    case Outcome::NotModified:
    case Outcome::NotFound:   // a 404 keeps the stored brand
    case Outcome::Bad:
        scheduleNextRefresh();
        return;
    case Outcome::NoConnection:
        return;               // try again at the next check
    }
}
