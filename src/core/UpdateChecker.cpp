#include "core/Version.h"
#include "UpdateChecker.h"
#include "InstanceProfile.h"

#include "AppSettings.h"
#include "ChecksumAsset.h"
#include "InstallerSweep.h"
#include "VersionCompare.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>
#include <QDebug>
#include <QVector>

#include "core/Organisation.h"

#include <QRandomGenerator>

namespace {

constexpr int kGithubPollMs = 5 * 60 * 1000;    // as the constructor sets it
// Organisation mode: a whole office asks from one address, and GitHub answers 60 questions an hour each.
constexpr int kOrgPollMs    = 30 * 60 * 1000;
constexpr int kOrgJitterMs  = 5 * 60 * 1000;    // plus 0-5 min, drawn again each time
// How long GitHub may stay silent when there is a second address to go to. The first with room for the
// second answer before "Update now" says "You're up to date" (9 s, MainWindow).
constexpr int kGithubAnswerMs   = 6 * 1000;
constexpr int kGithubDownloadMs = 60 * 1000;

// The organisation hooks of AppSettings.h, which CTI and the HPB pool read. Set here
// because this file is linked into the app only, never into a test program.
[[maybe_unused]] const bool kOrganisationHooksSet = [] {
    TalQOrg::hooks.payload = []() -> const talq::org::BrandPayload * {
        const Organisation *o = Organisation::instance();
        return o ? o->payload() : nullptr;
    };
    TalQOrg::hooks.onChanged = [](QObject *context, std::function<void()> slot) {
        Organisation *o = Organisation::instance();
        return o ? QObject::connect(o, &Organisation::changed, context, std::move(slot))
                 : QMetaObject::Connection();
    };
    TalQOrg::hooks.entries = []() -> QStringList {
        const Organisation *o = Organisation::instance();
        return o ? o->usableEntries() : QStringList();
    };
    return true;
}();

// No Authorization header, cookie or cached sign-in: an organisation's manifest may
// sit on its Nextcloud host, whose session lives in the same network manager.
void withoutCredentials(QNetworkRequest &req)
{
    req.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    req.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    req.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
}

// ".../talq-beta-latest.json" beside ".../talq-latest.json"; "" for any other file name.
QString betaSiblingOf(const QString &stableUrl)
{
    static const QString kStable = QStringLiteral("talq-latest.json");
    QUrl url(stableUrl);
    if (url.fileName() != kStable)
        return QString();
    QString path = url.path(QUrl::FullyEncoded);
    path.chop(kStable.size());
    url.setPath(path + QStringLiteral("talq-beta-latest.json"), QUrl::TolerantMode);
    return url.toString(QUrl::FullyEncoded);
}

// An asset given as a bare file name sits in the manifest's folder; "" for anything else.
QString assetBesideManifest(const QString &manifestUrl, const QString &fileName)
{
    static const QRegularExpression kBareName(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._-]*$"));
    if (!kBareName.match(fileName).hasMatch())
        return QString();
    QUrl url(manifestUrl);
    QString path = url.path(QUrl::FullyEncoded);
    path.truncate(path.lastIndexOf(QLatin1Char('/')) + 1);
    url.setPath(path + fileName, QUrl::TolerantMode);
    url.setQuery(QString());
    url.setFragment(QString());
    return url.toString(QUrl::FullyEncoded);
}

} // namespace

UpdateChecker::UpdateChecker(QNetworkAccessManager *nam, QObject *parent)
    : QObject(parent), m_nam(nam)
{
    // 5-min poll — the manifest fetch is a single sub-1KB JSON GET, so CPU
    // and bandwidth cost is negligible. Short interval matters during active
    // development (rapid 0.25.x point releases) so testers see fresh builds
    // without restarting the app.
    m_pollTimer.setInterval(5 * 60 * 1000);
    connect(&m_pollTimer, &QTimer::timeout, this, &UpdateChecker::checkNow);
    // After each poll: organisation mode draws its jitter again.
    connect(&m_pollTimer, &QTimer::timeout, this, &UpdateChecker::applyPollInterval);
    watchOrganisation();
}

void UpdateChecker::start()
{
    if (!TalQUpdates::kEnabled) return;   // updater compiled out
    // A side-by-side test build never updates (core/InstanceProfile.h).
    if (talq::profile::kSideBySide) return;
    if (!autoCheckEnabled()) return;
    // First check shortly after launch (the network stack and main window are
    // up by ~3 s; the manifest GET is a sub-1KB JSON on the network thread so
    // it never competes with the UI). Was 30 s, which felt unresponsive.
    QTimer::singleShot(3 * 1000, this, &UpdateChecker::checkNow);
    watchOrganisation();
    applyPollInterval();
    m_pollTimer.start();
}

void UpdateChecker::stop()
{
    m_pollTimer.stop();
}

bool UpdateChecker::autoCheckEnabled() const
{
    return QSettings().value(QStringLiteral("updates/autoCheck"), true).toBool();
}

void UpdateChecker::setAutoCheckEnabled(bool on)
{
    QSettings().setValue(QStringLiteral("updates/autoCheck"), on);
    if (on) start(); else stop();
}

bool UpdateChecker::betaChannelEnabled() const
{
    return QSettings().value(QStringLiteral("updates/betaChannel"), false).toBool();
}

void UpdateChecker::setBetaChannelEnabled(bool on)
{
    QSettings().setValue(QStringLiteral("updates/betaChannel"), on);
    // Re-check immediately so switching channel takes effect now, not at
    // the next 5-min poll.
    if (autoCheckEnabled()) checkNow();
}

void UpdateChecker::checkNow()
{
    if (!TalQUpdates::kEnabled) return;   // updater compiled out
    if (talq::profile::kSideBySide) return;   // see start()
    ++m_checkGen;   // supersede any in-flight async checksum continuation
    m_betaAttempt = betaChannelEnabled();
    m_orgManifestUrl = organisationManifestUrl();
    fetchManifest();
}

void UpdateChecker::acceptUpdate()
{
    if (!m_hasPendingUpdate) return;
    startDownload();
}

void UpdateChecker::retryDownload()
{
    // Used by MainWindow's self-heal path. Distinct from acceptUpdate()
    // only to make intent legible at the callsite; the work is the
    // same. The pending-manifest guard catches the no-op case where
    // the manifest expired or was deferred between failure and retry.
    if (!m_hasPendingUpdate) return;
    startDownload();
}

void UpdateChecker::deferUpdate()
{
    m_hasPendingUpdate = false;
    QTimer::singleShot(60 * 60 * 1000, this, &UpdateChecker::checkNow);
}

QString UpdateChecker::brandKeyForThisBuild()
{
    return QStringLiteral("generic");
}

bool UpdateChecker::versionNewer(const QString &candidate, const QString &current)
{
    // Delegate to the header-only helper so this exact logic is unit-tested
    // without a Qt runtime (see tests/version_compare_test.cpp).
    return talq::versionNewer(candidate.toStdString(), current.toStdString());
}

void UpdateChecker::fetchManifest()
{
    if (!m_nam) return;
    // GitHub: /releases/latest excludes prereleases & drafts; /releases
    // returns ALL releases newest-first INCLUDING prereleases. Beta =
    // the list endpoint, take the newest non-draft (see onManifestFetched).
    QNetworkRequest req;
    QString api = QString::fromLatin1(TalQUpdates::kGithubApi);
    if (m_betaAttempt)
        api.replace(QStringLiteral("/releases/latest"),
                    QStringLiteral("/releases?per_page=20"));
    req.setUrl(QUrl(api));
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setRawHeader("User-Agent", "TalQ-UpdateChecker");
    req.setTransferTimeout(m_orgManifestUrl.isEmpty() ? 30 * 1000 : kGithubAnswerMs);

    const quint64 gen = m_checkGen;
    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, gen]() {
        if (gen == m_checkGen)
            onManifestFetched(reply);
        else
            reply->deleteLater();   // a newer check supersedes this one
    });
}

void UpdateChecker::onManifestFetched(QNetworkReply *reply)
{
    reply->deleteLater();

    // A beta attempt that fails (network error, not found, unparseable, or
    // missing fields) transparently degrades to the stable channel exactly
    // once — beta is opt-in convenience, never a way to get stuck.
    auto tryStableFallback = [this]() -> bool {
        if (!m_betaAttempt) return false;
        qInfo() << "UpdateChecker: beta channel unavailable — using stable";
        m_betaAttempt = false;
        fetchManifest();
        return true;
    };

    if (reply->error() != QNetworkReply::NoError) {
        qWarning() << "UpdateChecker: manifest fetch failed" << reply->errorString();
        if (useOrganisationServer()) return;
        tryStableFallback();
        return;
    }
    QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());

    QJsonObject root;
    if (m_betaAttempt && doc.isArray()) {
        // GitHub /releases is newest-first; take the newest non-draft
        // (prereleases included — that is the beta).
        for (const QJsonValue &rv : doc.array()) {
            const QJsonObject o = rv.toObject();
            if (o.value(QStringLiteral("draft")).toBool()) continue;
            root = o;
            break;
        }
        if (root.isEmpty()) {
            if (tryStableFallback()) return;
            qWarning() << "UpdateChecker: no usable release in /releases list";
            useOrganisationServer();
            return;
        }
    } else if (doc.isObject()) {
        root = doc.object();
    } else {
        if (tryStableFallback()) return;
        qWarning() << "UpdateChecker: manifest not a JSON object";
        useOrganisationServer();   // a firewall's own page, for example
        return;
    }

    Manifest m;
    QString checksumUrl;   // set below if a companion asset exists
    // GitHub Releases API response shape.
    QString tag = root.value(QStringLiteral("tag_name")).toString();
    if (tag.startsWith(QLatin1Char('v')) || tag.startsWith(QLatin1Char('V')))
        tag.remove(0, 1);
    m.version     = tag;
    m.releaseDate = root.value(QStringLiteral("published_at")).toString();
    m.notes       = root.value(QStringLiteral("body")).toString();
    // The release publishes the installer as TalQ-v<ver>-Setup.exe; pick
    // that asset.
    const QJsonArray assets = root.value(QStringLiteral("assets")).toArray();
    for (const QJsonValue &av : assets) {
        const QJsonObject a = av.toObject();
        const QString name = a.value(QStringLiteral("name")).toString();
        if (name.startsWith(QStringLiteral("TalQ-v"))
            && name.endsWith(QStringLiteral("-Setup.exe"))) {
            m.assetFilename = name;
            m.assetUrl = a.value(QStringLiteral("browser_download_url")).toString();
            break;
        }
    }
    m.assetSha256.clear();   // GitHub exposes no per-asset digest field
    if (!m.assetFilename.isEmpty()) {
        const QString checksumName = m.assetFilename + QStringLiteral(".sha256");
        for (const QJsonValue &av : assets) {
            const QJsonObject a = av.toObject();
            if (a.value(QStringLiteral("name")).toString() == checksumName) {
                checksumUrl = a.value(QStringLiteral("browser_download_url")).toString();
                break;
            }
        }
    }

    if (m.version.isEmpty() || m.assetUrl.isEmpty()) {
        qWarning() << "UpdateChecker: manifest missing version or asset url";
        useOrganisationServer();
        return;
    }
    m.fromGithub = true;

    // Prerelease flag: true when the manifest came from the beta channel
    // OR when the GitHub release object explicitly says prerelease. The
    // banner UI uses this to add a "PRE-RELEASE" chip so beta testers
    // can tell at a glance what they're about to install.
    m.prerelease = m_betaAttempt
                || root.value(QStringLiteral("prerelease")).toBool();
    // #31 — forced-downgrade pin (an organisation manifest only; GitHub has no such field).
    m.pin = root.value(QStringLiteral("pin")).toBool();

    if (!checksumUrl.isEmpty())
        fetchChecksumThenFinalize(m, checksumUrl);
    else
        finalizeManifest(m);
}

QString UpdateChecker::organisationManifestUrl()
{
    const Organisation *o = Organisation::instance();
    const talq::org::BrandPayload *p = o ? o->payload() : nullptr;
    return p ? p->updates : QString();
}

void UpdateChecker::watchOrganisation()
{
    if (Organisation *o = Organisation::instance())
        connect(o, &Organisation::changed, this, &UpdateChecker::onOrganisationChanged,
                Qt::UniqueConnection);
}

void UpdateChecker::onOrganisationChanged()
{
    // Only a moved manifest matters, and only while polling: start() holds the
    // kEnabled, side-by-side and auto-check gates.
    const QString url = organisationManifestUrl();
    if (url == m_orgManifestUrl || !m_pollTimer.isActive())
        return;
    qInfo() << "UpdateChecker: updates come from GitHub"
            << (url.isEmpty() ? "" : "and, when it does not work, the organisation's server");
    applyPollInterval();
    checkNow();
}

void UpdateChecker::applyPollInterval()
{
    const int ms = organisationManifestUrl().isEmpty()
        ? kGithubPollMs
        : kOrgPollMs + QRandomGenerator::global()->bounded(kOrgJitterMs + 1);
    if (m_pollTimer.interval() != ms)
        m_pollTimer.setInterval(ms);
}

bool UpdateChecker::useOrganisationServer()
{
    if (m_orgManifestUrl.isEmpty())
        return false;
    qInfo() << "UpdateChecker: GitHub does not work here, asking the organisation's server";
    fetchOrgManifest(betaChannelEnabled(), /*forDownload=*/false);
    return true;
}

void UpdateChecker::fetchOrgManifest(bool beta, bool forDownload)
{
    QString url = beta ? betaSiblingOf(m_orgManifestUrl) : m_orgManifestUrl;
    if (url.isEmpty()) {   // no beta manifest beside this one
        beta = false;
        url = m_orgManifestUrl;
    }
    QNetworkRequest req{QUrl(url)};
    req.setRawHeader("Accept", "application/json");
    req.setRawHeader("User-Agent", "TalQ-UpdateChecker");
    withoutCredentials(req);
    req.setTransferTimeout(30 * 1000);

    const quint64 gen = m_checkGen;
    const QString organisation = m_orgManifestUrl;
    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, url, beta, forDownload, organisation, gen]() {
        onOrgManifestFetched(reply, url, beta, forDownload, organisation, gen);
    });
}

void UpdateChecker::onOrgManifestFetched(QNetworkReply *reply, const QString &url, bool beta,
                                         bool forDownload, const QString &organisation, quint64 gen)
{
    reply->deleteLater();
    if (!forDownload && gen != m_checkGen)
        return;   // a newer check (another organisation, the beta switch) supersedes this one
    // For a download a poll in between is no reason to stop, but an organisation the user has left is.
    if (forDownload && organisationManifestUrl() != organisation) {
        emit downloadFailed(tr("The update could not be downloaded"));
        return;
    }

    Manifest m;
    bool usable = false;
    if (reply->error() != QNetworkReply::NoError)
        qWarning() << "UpdateChecker: organisation manifest fetch failed" << reply->errorString();
    else
        usable = parseOrgManifest(reply->readAll(), url, beta, m);
    if (!usable && beta) {
        // As on GitHub: a beta manifest that fails in any way falls back to stable once.
        qInfo() << "UpdateChecker: beta channel unavailable — using stable";
        fetchOrgManifest(/*beta=*/false, forDownload);
        return;
    }
    if (!forDownload) {
        if (usable)
            finalizeManifest(m);
        return;
    }
    // Only the version the user said yes to, and where GitHub told us its digest, only the very same file.
    // (m_download... still describe the download from GitHub that failed.)
    const bool sameFile = usable && m_hasPendingUpdate && m.version == m_downloadVersion
        && (m_downloadExpectedSha256.isEmpty()
            || m.assetSha256.compare(m_downloadExpectedSha256, Qt::CaseInsensitive) == 0);
    if (!sameFile) {
        qWarning() << "UpdateChecker: the organisation's server does not have the same installer of"
                   << m_downloadVersion;
        emit downloadFailed(tr("The update could not be downloaded"));
        if (usable && m_hasPendingUpdate && versionNewer(m.version, m_downloadVersion))
            finalizeManifest(m);   // something newer is offered like any other release
        return;
    }
    m_lastManifest = m;
    startDownload();
}

// The organisation manifest's shape: {version, releaseDate, notes, assets{generic}, sha256{generic}, pin}.
bool UpdateChecker::parseOrgManifest(const QByteArray &body, const QString &url, bool beta, Manifest &m)
{
    const QJsonDocument doc = QJsonDocument::fromJson(body);
    if (!doc.isObject()) {
        qWarning() << "UpdateChecker: organisation manifest not a JSON object";
        return false;
    }
    const QJsonObject root = doc.object();
    const QString key = brandKeyForThisBuild();

    m.version     = root.value(QStringLiteral("version")).toString();
    m.releaseDate = root.value(QStringLiteral("releaseDate")).toString();
    m.notes       = root.value(QStringLiteral("notes")).toString();
    m.assetSha256 = root.value(QStringLiteral("sha256")).toObject().value(key).toString();
    // A full https URL on the manifest's own server, or a bare file name in its folder.
    const QString asset = root.value(QStringLiteral("assets")).toObject().value(key).toString();
    if (asset.startsWith(QLatin1String("https://"))) {
        const QUrl u(asset, QUrl::StrictMode);
        const QUrl from(url);
        if (u.isValid() && !u.host().isEmpty()
            && u.host().compare(from.host(), Qt::CaseInsensitive) == 0 && u.port(443) == from.port(443)) {
            m.assetUrl      = asset;
            m.assetFilename = u.fileName();
        }
    } else if (!asset.isEmpty()) {
        m.assetUrl = assetBesideManifest(url, asset);
        if (!m.assetUrl.isEmpty())
            m.assetFilename = asset;
    }

    if (m.version.isEmpty() || m.assetUrl.isEmpty()) {
        qWarning() << "UpdateChecker: organisation manifest missing version or a usable asset";
        return false;
    }
    // The digest is required: the manifest is the only thing vouching for the installer.
    static const QRegularExpression kSha256(QStringLiteral("^[0-9a-fA-F]{64}$"));
    if (!kSha256.match(m.assetSha256).hasMatch()) {
        qWarning() << "UpdateChecker: organisation manifest has no usable sha256";
        return false;
    }
    m.prerelease = beta || root.value(QStringLiteral("prerelease")).toBool();
    m.pin = root.value(QStringLiteral("pin")).toBool();
    return true;
}

void UpdateChecker::fetchChecksumThenFinalize(Manifest m, const QString &checksumUrl)
{
    const quint64 gen = m_checkGen;   // snapshot: a newer checkNow() supersedes us
    QNetworkRequest req{QUrl(checksumUrl)};
    req.setRawHeader("User-Agent", "TalQ-UpdateChecker");
    req.setTransferTimeout(15 * 1000);
    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, m, gen]() mutable {
        reply->deleteLater();
        if (gen != m_checkGen) {
            // A newer check cycle started while this checksum fetch was in
            // flight — its result is authoritative. Dropping this stale
            // continuation prevents it from re-emitting updateAvailable and
            // reverting m_lastManifest to an older (possibly yanked) release.
            qInfo() << "UpdateChecker: stale checksum reply (gen" << gen
                    << "vs" << m_checkGen << ") — ignoring";
            return;
        }
        if (reply->error() == QNetworkReply::NoError) {
            // A bare digest or real sha256sum output, one file or a list; see
            // ChecksumAsset.h for why accepting only bare hex skipped this
            // check on every GitHub release. Anything it cannot trust comes
            // back empty and we fall through to HTTPS-only, as before.
            const QString hex = talq::sha256FromChecksumAsset(reply->readAll(), m.assetFilename);
            if (!hex.isEmpty()) {
                m.assetSha256 = hex;
                qInfo() << "UpdateChecker: checksum asset gives sha256 for" << m.assetFilename;
            } else {
                qWarning() << "UpdateChecker: checksum asset has no usable sha256 for"
                           << m.assetFilename;
            }
        } else {
            qWarning() << "UpdateChecker: checksum asset fetch failed:" << reply->errorString();
        }
        // Proceed either way -- a missing/bad checksum asset degrades to
        // today's behaviour (HTTPS-transport-only trust), it never blocks
        // an otherwise-valid update from being offered.
        finalizeManifest(m);
    });
}

void UpdateChecker::finalizeManifest(Manifest m)
{
    const QString currentVersion = QString::fromLatin1(talq::appVersion());
    // Offer the install when the channel is NEWER, OR when it explicitly PINS a
    // different version (a controlled rollback off a mis-published too-high build).
    // The pin path still requires version != current so a pinned channel doesn't
    // re-offer the version you already run.
    const bool isNewer  = versionNewer(m.version, currentVersion);
    const bool isPinned = m.pin && (m.version != currentVersion);
    if (isNewer || isPinned) {
        if (isPinned && !isNewer)
            qWarning() << "UpdateChecker: channel PINS v" << m.version
                       << "— rolling back from v" << currentVersion;
        m_lastManifest = m;
        m_hasPendingUpdate = true;
        if (m.version != m_lastLoggedOffer) {
            m_lastLoggedOffer = m.version;
            qInfo() << "UpdateChecker: v" << m.version << "is offered (running v" << currentVersion
                    << (m.pin ? ", pinned" : "") << ")";
        }
        emit updateAvailable(m);
    }
}

void UpdateChecker::startDownload()
{
    // Abort any still-in-flight download from a prior call. Today this
    // can only happen if startDownload() is invoked while the previous
    // QNetworkReply hasn't fired its finished signal yet. The current
    // self-heal call site waits for the launch attempt (which only
    // happens AFTER onDownloadFinished), so the previous reply is
    // already gone in that path. But a future caller could race this
    // - cheap defense.
    if (m_currentReply) {
        m_currentReply->disconnect(this);
        m_currentReply->abort();
        m_currentReply->deleteLater();
        m_currentReply = nullptr;
    }
    if (m_currentFile) {
        m_currentFile->close();
        m_currentFile->deleteLater();
        m_currentFile = nullptr;
    }

    const QString tmp = QStandardPaths::writableLocation(QStandardPaths::TempLocation);

    // Use the actual asset name (TalQ-v<ver>-Setup.exe) for the temp
    // file. Windows Defender treats files named like the published
    // signed installer as expected; a generic "talq-update.exe" can
    // trigger heuristic quarantine that silently leaves a zero-byte
    // file behind and breaks subsequent launch. Falls back to the old
    // generic name if the manifest doesn't carry one, or carries one that is
    // not exactly an installer's name (InstallerSweep.h): it becomes a path.
    const QString assetName = QString::fromStdString(talq::installerDownloadName(
        m_lastManifest.assetFilename.toStdString()));
    if (assetName != m_lastManifest.assetFilename)
        qWarning() << "UpdateChecker: asset name" << m_lastManifest.assetFilename
                   << "is not an installer name; saving it as" << assetName;
    m_downloadPath = tmp + QStringLiteral("/") + assetName;
    qInfo() << "UpdateChecker: downloading" << assetName << "from"
            << (m_lastManifest.fromGithub ? "GitHub" : "the organisation's server");
    // Snapshot the digest we're downloading AGAINST now: a poll landing
    // mid-download can overwrite m_lastManifest with a newer release's sha256,
    // and verifying this download against that would reject a good file.
    m_downloadExpectedSha256 = m_lastManifest.assetSha256;
    m_downloadFromGithub = m_lastManifest.fromGithub;
    m_downloadPrerelease = m_lastManifest.prerelease;
    m_downloadVersion = m_lastManifest.version;

    // Clean any stale TalQ installers in temp from prior interrupted
    // downloads. Without this, an aborted run could leave a half-written
    // file at the new download path; Truncate clears the new write but
    // OTHER stale variants ("talq-update.exe" from old TalQ versions,
    // older TalQ-v*-Setup.exe blobs) would still sit there and cause AV
    // alerts. Sweep them once per new download cycle.
    {
        QDir tmpDir(tmp);
        // `talq-update*.exe` already covers the old `talq-update.exe`
        // name; no need to list both. Combined glob is one entryList
        // call instead of three.
        const QStringList found = tmpDir.entryList(
            {QStringLiteral("talq-update*.exe"),
             QStringLiteral("TalQ-v*-Setup.exe")},
            QDir::Files);
        const QFileInfo writeTarget(m_downloadPath);
        for (const QString &f : found) {
            const QFileInfo candidate(tmpDir.filePath(f));
            // QFileInfo::operator== is path-normalized and on Windows
            // case-insensitive; safer than QString equality if anyone
            // ever normalizes m_downloadPath via QDir::cleanPath etc.
            if (candidate == writeTarget) continue;
            QFile::remove(candidate.absoluteFilePath());
        }
    }

    auto *out = new QFile(m_downloadPath);
    if (!out->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        emit downloadFailed(QStringLiteral("Cannot open temp file: %1")
                                .arg(out->errorString()));
        out->deleteLater();
        return;
    }

    QNetworkRequest req{QUrl(m_lastManifest.assetUrl)};
    // GitHub redirects release-asset downloads to its CDN; follow safely.
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setRawHeader("User-Agent", "TalQ-UpdateChecker");
    withoutCredentials(req);
    req.setTransferTimeout(m_downloadFromGithub && !organisationManifestUrl().isEmpty()
                               ? kGithubDownloadMs : 10 * 60 * 1000);

    QNetworkReply *reply = m_nam->get(req);
    m_currentReply = reply;
    m_currentFile  = out;
    connect(reply, &QNetworkReply::readyRead, this, [reply, out]() {
        out->write(reply->readAll());
    });
    connect(reply, &QNetworkReply::downloadProgress,
            this, &UpdateChecker::onDownloadProgress);
    connect(reply, &QNetworkReply::finished, this, [this, reply, out]() {
        m_currentReply = nullptr;
        m_currentFile  = nullptr;
        onDownloadFinished(reply, out);
    });
}

void UpdateChecker::sweepSpentInstallers(const QString &waitingInstaller)
{
    // %TEMP% is shared with the installed app, whose waiting installer this could remove.
    if (talq::profile::kSideBySide) return;
    // m_downloadPath is the installer being downloaded, or the last one downloaded, which is
    // what readyToLaunch handed out: kept, as is the one an install is waiting on.
    const talq::InstallerSweepResult r = talq::sweepSpentInstallers(
        QStandardPaths::writableLocation(QStandardPaths::TempLocation),
        std::string(talq::appVersion()), {m_downloadPath, waitingInstaller});
    if (r.removed || r.failed)
        qInfo().noquote() << "UpdateChecker: removed" << r.removed
                          << "installer(s) of this version or older,"
                          << (r.bytes / (1024 * 1024)) << "MiB;" << r.failed
                          << "could not be removed";
}

void UpdateChecker::onDownloadProgress(qint64 received, qint64 total)
{
    if (total <= 0) return;
    emit downloadProgress(100.0 * double(received) / double(total));
}

void UpdateChecker::onDownloadFinished(QNetworkReply *reply, QFile *out)
{
    out->write(reply->readAll());
    out->flush();
    out->close();

    const bool net_ok = (reply->error() == QNetworkReply::NoError);
    const QString path = m_downloadPath;
    const QString netErr = reply->errorString();
    out->deleteLater();
    reply->deleteLater();

    if (!net_ok) {
        QFile::remove(path);
        onDownloadUnusable(netErr);
        return;
    }

    // Verify against the digest snapshotted at download START, not the live
    // m_lastManifest (a mid-download re-check can have replaced it with a
    // different release's sha256 — see m_downloadExpectedSha256).
    if (!m_downloadExpectedSha256.isEmpty()) {
        if (!verifySha256(path, m_downloadExpectedSha256)) {
            // Logged, not only bannered: the banner is overwritten by the next
            // poll, and the log is what a support case is read from.
            qWarning() << "UpdateChecker: checksum mismatch, installer refused:"
                       << path << QFileInfo(path).size() << "bytes, expected"
                       << m_downloadExpectedSha256;
            QFile::remove(path);
            onDownloadUnusable(tr("Checksum verification failed"));
            return;
        }
    } else {
        // GitHub provides no per-asset digest; integrity rests on the
        // HTTPS transport to github.com and its CDN.
        qInfo() << "UpdateChecker: no checksum in release; relying on HTTPS";
    }

    emit readyToLaunch(path);
}

void UpdateChecker::onDownloadUnusable(const QString &reason)
{
    const QString org = organisationManifestUrl();
    if (!m_downloadFromGithub || org.isEmpty()) {
        emit downloadFailed(reason);
        return;
    }
    qWarning() << "UpdateChecker: GitHub's installer could not be used (" << reason
               << "), trying the organisation's server";
    m_orgManifestUrl = org;
    fetchOrgManifest(m_downloadPrerelease, /*forDownload=*/true);
}

bool UpdateChecker::verifySha256(const QString &filePath, const QString &expectedHex)
{
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) {
        // Also refused, but for a different reason (an AV hold, a lock): say so,
        // or it reads as a tampered download.
        qWarning() << "UpdateChecker: could not read the downloaded installer to verify it:"
                   << filePath << f.errorString();
        return false;
    }
    QCryptographicHash h(QCryptographicHash::Sha256);
    constexpr qint64 chunk = 64 * 1024;
    QByteArray buf;
    while (!f.atEnd()) {
        buf = f.read(chunk);
        h.addData(buf);
    }
    const QString got = QString::fromLatin1(h.result().toHex()).toLower();
    if (got != expectedHex.toLower())
        qWarning() << "UpdateChecker: installer sha256 is" << got;
    return got == expectedHex.toLower();
}
