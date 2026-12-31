#include "core/AuthManager.h"
#include "core/Accounts.h"
#include "core/EntryController.h"
#include "core/Organisation.h"
#include "core/org/OrgLogin.h"
#include <QDesktopServices>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QDebug>
#include <string>

#ifdef Q_OS_WIN
#include <windows.h>
#include <wincred.h>
#pragma comment(lib, "advapi32.lib")
#endif

// --- Secure credential storage via Windows Credential Manager ---

// One entry per account (core/Accounts.h); a side-by-side test build keeps its own.

static void savePasswordSecure(const QString &slot, const QString &password)
{
#ifdef Q_OS_WIN
    QByteArray utf8 = password.toUtf8();
    std::wstring target = talq::accounts::credentialTarget(slot).toStdWString();
    CREDENTIALW cred = {};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = target.data();
    cred.CredentialBlobSize = static_cast<DWORD>(utf8.size());
    cred.CredentialBlob = reinterpret_cast<LPBYTE>(utf8.data());
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    CredWriteW(&cred, 0);
#else
    Q_UNUSED(slot)
    Q_UNUSED(password)
#endif
}

static QString loadPasswordSecure(const QString &slot)
{
#ifdef Q_OS_WIN
    const std::wstring target = talq::accounts::credentialTarget(slot).toStdWString();
    PCREDENTIALW cred = nullptr;
    if (CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &cred)) {
        QString pw = QString::fromUtf8(
            reinterpret_cast<const char *>(cred->CredentialBlob),
            static_cast<int>(cred->CredentialBlobSize));
        CredFree(cred);
        return pw;
    }
#endif
    return {};
}

static void deletePasswordSecure(const QString &slot)
{
#ifdef Q_OS_WIN
    CredDeleteW(talq::accounts::credentialTarget(slot).toStdWString().c_str(), CRED_TYPE_GENERIC, 0);
#endif
}

AuthManager::AuthManager(ApiClient *api, QObject *parent)
    : QObject(parent)
    , m_api(api)
    , m_settings("TalkQt", "TalkQt")
    , m_slot(talq::accounts::active(m_settings))
{
    m_pollTimer.setInterval(2000);
    connect(&m_pollTimer, &QTimer::timeout, this, &AuthManager::pollForCredentials);
    // The way in changed while cloud/user is undecided (#185): ask again through the
    // new entry. It is a GET, so a second copy is harmless; the copy on the old
    // entry stays in flight and the first answer that settles it counts. Not when an
    // answer caused the switch (home answered while a door was provisional, or a
    // door's 401 cleared elsewhere): that answer settles it, and a second cloud/user
    // would only be one more request (spec 5.15 rule 19).
    connect(m_api, &ApiClient::activeEntryChanged, this, [this]() {
        if (m_userInfoPending && !m_api->doorAuthHold() && !(m_entries && m_entries->switchFollowsAnAnswer()))
            sendUserInfo();
    });
}

void AuthManager::setEntryController(EntryController *entries)
{
    m_entries = entries;
    if (!entries)
        return;
    connect(entries, &EntryController::startRaceEnded, this, &AuthManager::resolveDeferredUserInfo);
    // D10: a door's 401 is settled. Confirmed means home or a second entry refused
    // the password too, which is what a 401 through home means today; otherwise the
    // password works, so ask again. Queued: when this cloud/user's own answer settled
    // it, that answer reaches onUserInfoAnswer first and nothing is asked twice.
    connect(entries, &EntryController::doorAuthSettled, this, [this](bool confirmed) {
        if (!m_userInfoPending)
            return;
        if (confirmed) {
            m_userInfoPending = false;
            failUserInfo(401);
        } else {
            sendUserInfo();
        }
    }, Qt::QueuedConnection);
}

void AuthManager::tryRestore()
{
    const talq::accounts::Account account = talq::accounts::read(m_settings, m_slot);
    const QString server = account.serverUrl;
    const QString user = account.loginName;

    // Load password from secure storage (Windows Credential Manager)
    QString password = loadPasswordSecure(m_slot);

    // Migration: if password was in QSettings (old format), migrate to secure storage
    if (password.isEmpty() && m_slot.isEmpty()) {
        password = m_settings.value("auth/password").toString();
        if (!password.isEmpty()) {
            savePasswordSecure(m_slot, password);
            m_settings.remove("auth/password");  // remove from plaintext registry
            qDebug() << "Migrated password from QSettings to Credential Manager";
        }
    }

    if (server.isEmpty() || user.isEmpty() || password.isEmpty()) {
        qDebug() << "No saved credentials";
        if (m_changing || m_background
            || (talq::accounts::isSignedIn(m_settings, m_slot) && talq::accounts::list(m_settings).size() > 1)) {
            m_restoringSession = true;     // as a sign-in that failed: back to the account it came from
            failUserInfo(401);
            return;
        }
        // MainWindow is shown only via switchToChat()/switchToLogin(), both
        // driven by these signals. Without an emit here the no-credentials
        // path (e.g. right after logout) leaves the window never shown — it
        // looks like the app started minimized/tray-only with no way to log
        // in. m_restoringSession is already false, so the restoringChanged
        // handler takes its `else` branch and shows the login page normally.
        emit restoringChanged();
        return;
    }

    m_serverUrl = server;
    m_user = user;
    m_password = password;
    m_api->setServerUrl(server);
    m_api->setCredentials(user, password);
    emit serverUrlChanged();

    // Show loading screen while verifying
    m_restoringSession = true;
    emit restoringChanged();
    fetchUserInfo();
}

void AuthManager::startLogin(const QString &serverUrl)
{
    setError({});
    setStatus("Connecting...");

    QString url = serverUrl.trimmed();
    while (url.endsWith('/'))
        url.chop(1);

    if (!url.startsWith("http://") && !url.startsWith("https://"))
        url.prepend("https://");

    if (url.startsWith("http://"))
        qWarning() << "AuthManager: WARNING — using unencrypted HTTP connection. Credentials will be sent in cleartext.";

    // The connection may still hold the account whose server did not answer: its password is not for this one.
    m_userInfoPending = false;
    ++m_userInfoGen;
    const int gen = ++m_loginGen;
    m_api->cancelAll();
    m_api->setCredentials({}, {});
    m_serverUrl = url;
    m_api->setServerUrl(url);
    emit serverUrlChanged();

    // Step 1: Verify the server has Talk installed
    m_api->get("cloud/capabilities", [this, gen](bool ok, const QJsonObject &data, int) {
        if (gen != m_loginGen) return;
        if (!ok) {
            setError("Could not connect to server. Check the URL and try again.");
            setStatus({});
            return;
        }

        auto caps = data["capabilities"].toObject();
        if (!caps.contains("spreed")) {
            setError("This server does not have Nextcloud Talk installed.");
            setStatus({});
            return;
        }

        // Step 2: Initiate Login Flow v2
        initiateLoginFlow();
    });
}

void AuthManager::initiateLoginFlow()
{
    setStatus("Starting login flow...");

    // POST directly to the login/v2 endpoint (not OCS — raw Nextcloud endpoint)
    QNetworkRequest req(QUrl(m_serverUrl + "/index.php/login/v2"));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
    req.setHeader(QNetworkRequest::UserAgentHeader, "TalQ");

    // Use the internal NAM from ApiClient for consistency
    // But this endpoint is unauthenticated and non-OCS, so we use a local NAM
    auto *nam = new QNetworkAccessManager(this);
    auto *reply = nam->post(req, QByteArray());

    connect(reply, &QNetworkReply::finished, this, [this, reply, nam, gen = m_loginGen]() {
        reply->deleteLater();
        nam->deleteLater();
        if (gen != m_loginGen) return;      // given up, or another account is on screen: not for that one

        if (reply->error() != QNetworkReply::NoError) {
            setError("Failed to start login flow: " + reply->errorString());
            setStatus({});
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        QJsonObject root = doc.object();

        QString loginUrl = root["login"].toString();
        QJsonObject poll = root["poll"].toObject();
        m_pollToken = poll["token"].toString();
        m_pollEndpoint = poll["endpoint"].toString();

        if (loginUrl.isEmpty() || m_pollToken.isEmpty() || m_pollEndpoint.isEmpty()) {
            setError("Server returned invalid login flow response.");
            setStatus({});
            return;
        }

        // With an organisation, every address of the flow stays on its server.
        Organisation *org = signInOrganisation();
        if (org && !talq::org::orgFlowAllowed(org->server(), loginUrl, m_pollEndpoint)) {
            m_pollToken.clear();
            m_pollEndpoint.clear();
            setError("This server does not belong to the organisation.");
            setStatus({});
            return;
        }
        const QString scheme = QUrl(loginUrl).scheme();
        if (scheme != QLatin1String("https") && scheme != QLatin1String("http")) {
            setError("Server returned invalid login flow response.");
            setStatus({});
            return;
        }

        // Step 3: Open login URL in system browser
        QDesktopServices::openUrl(QUrl(loginUrl));
        setStatus("Waiting for login in your browser...");
        setWaiting(true);

        // Step 4: Start polling for credentials
        m_pollAttempts = 0;
        m_pollTimer.start();
    });
}

void AuthManager::pollForCredentials()
{
    m_pollAttempts++;

    if (m_pollAttempts > MAX_POLL_ATTEMPTS) {
        m_pollTimer.stop();
        setWaiting(false);
        setError("Login timed out. Please try again.");
        setStatus({});
        return;
    }

    // POST to the poll endpoint with the token
    auto *nam = new QNetworkAccessManager(this);
    QNetworkRequest req{QUrl(m_pollEndpoint)};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");

    QByteArray body = "token=" + QUrl::toPercentEncoding(m_pollToken);
    auto *reply = nam->post(req, body);

    connect(reply, &QNetworkReply::finished, this, [this, reply, nam, gen = m_loginGen]() {
        reply->deleteLater();
        nam->deleteLater();
        if (gen != m_loginGen) return;

        int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

        if (status == 404) {
            // Not yet authenticated — keep polling
            return;
        }

        if (reply->error() != QNetworkReply::NoError && status != 200) {
            // Transient error — keep trying
            return;
        }

        // Success — we have credentials
        m_pollTimer.stop();

        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        QJsonObject root = doc.object();

        QString server = root["server"].toString();
        QString loginName = root["loginName"].toString();
        QString appPassword = root["appPassword"].toString();

        if (server.isEmpty() || loginName.isEmpty() || appPassword.isEmpty()) {
            setWaiting(false);
            setError("Invalid credentials received from server.");
            setStatus({});
            return;
        }
        // The answer names the account's server and name itself. Only the server that was asked (or the
        // organisation's, checked below) is believed about an account that is here already: another one
        // could name it with a password of its own making and so sign it out.
        bool asked = talq::org::sameServer(server, m_serverUrl);
        if (Organisation *org = signInOrganisation()) {
            // L3 (#185): a "server" on one of the organisation's accepted doors is
            // stored as the organisation's own server. The account's address stays
            // canonical; the door is only ever a way in, never the account.
            QString canonical;
            if (talq::org::sameServer(org->server(), server)) {
                canonical = server;
            } else {
                for (const QString &door : org->usableEntries()) {
                    if (talq::org::sameServer(door, server)) {
                        canonical = org->server();
                        break;
                    }
                }
            }
            if (canonical.isEmpty()) {
                setWaiting(false);
                setError("This server does not belong to the organisation.");
                setStatus({});
                return;
            }
            server = canonical;
            asked = true;
        }

        // Store and apply credentials
        ++m_loginGen;        // one answer is enough
        if (const QString slot = slotForSignIn(server, loginName, asked); slot != m_slot)
            useSlot(slot);
        m_unasked = !asked;
        m_serverUrl = server;
        m_user = loginName;
        m_password = appPassword;
        m_api->setServerUrl(server);
        m_api->setCredentials(loginName, appPassword);
        emit serverUrlChanged();

        saveCredentials();
        setStatus("Login successful! Loading...");
        setWaiting(false);
        fetchUserInfo();
    });
}

// Signed in from the sign-in page while the account that belongs there only could not be reached: it stays, and
// somebody else gets a place of their own.
QString AuthManager::slotForSignIn(const QString &server, const QString &loginName, bool asked) const
{
    if (m_adding) return m_slot;
    const QVector<talq::accounts::Account> all = talq::accounts::list(m_settings);
    for (const talq::accounts::Account &a : all) {
        if (asked && talq::org::sameServer(a.serverUrl, server) && a.loginName.compare(loginName, Qt::CaseInsensitive) == 0)
            return a.slot;
    }
    // With one account it is as it always was: the new sign-in takes its place.
    if (all.size() < 2 || (asked && all.size() >= talq::accounts::kMax) || !talq::accounts::isSignedIn(m_settings, m_slot))
        return m_slot;
    return talq::accounts::newSlot(m_settings);
}

void AuthManager::cancelLogin()
{
    ++m_loginGen;
    m_pollTimer.stop();
    m_pollToken.clear();
    m_pollEndpoint.clear();
    setWaiting(false);
    setStatus({});
    setError({});
}

void AuthManager::fetchUserInfo()
{
    ++m_userInfoGen;
    m_userInfoInFlight = 0;
    m_userInfoPending = true;
    m_userInfoLastStatus = 0;
    sendUserInfo();
    // L2 (#185): a restore with a stored app password may go through a door when home
    // does not answer within 1.5 s. A fresh sign-in has just reached home: no race.
    if (m_restoringSession && m_entries)
        m_entries->beginStartRace();
}

void AuthManager::sendUserInfo()
{
    const int gen = m_userInfoGen;
    // The request leaves through the entry active now (ApiClient rewrites it as it is
    // sent), so this is the entry its answer comes from.
    const int via = m_api->activeEntry();
    ++m_userInfoInFlight;
    // Marked as cloud/user: only its 2xx shows EntryController that the password gets
    // through the entry it went to (spec 5.15 rule 9).
    m_api->fetchCurrentUser([this, gen, via](bool ok, const QJsonObject &data, int statusCode) {
        // A door's own refusal is no verdict on the password (D10, taken to 403 too:
        // a door refuses some networks with 403): never a sign-out, only "cannot
        // connect" if nothing else answers. EntryController holds that door and the
        // start race tries the next one (rule 18). A 401 through a door reaches here
        // as 0 while it is being confirmed (rule 8); confirming it is EntryController's.
        if (!ok && via > 0 && statusCode == 403)
            statusCode = 0;
        onUserInfoAnswer(gen, ok, data, statusCode);
    });
}

void AuthManager::onUserInfoAnswer(int gen, bool ok, const QJsonObject &data, int statusCode)
{
    if (gen != m_userInfoGen || !m_userInfoPending)
        return;   // an earlier attempt, or another copy has settled this one
    if (m_userInfoInFlight > 0)
        --m_userInfoInFlight;
    if (ok) {
        m_userInfoPending = false;
        finishUserInfo(data);
        return;
    }
    m_userInfoLastStatus = statusCode;
    // D10: a door's 401, or a request held while one is unconfirmed, is no verdict.
    // The account is kept until EntryController settles it (doorAuthSettled).
    if (m_api->doorAuthHold())
        return;
    // Another copy is still out, or the start race may still find a way in: the
    // failure is said only when nothing is left (resolveDeferredUserInfo). A 401 or
    // 403 here came through home and is final, as today.
    const bool refused = statusCode == 401 || statusCode == 403;
    if (!refused && (m_userInfoInFlight > 0 || (m_entries && m_entries->startRaceRunning())))
        return;
    m_userInfoPending = false;
    failUserInfo(statusCode);
}

void AuthManager::resolveDeferredUserInfo()
{
    if (!m_userInfoPending || m_userInfoInFlight > 0 || m_api->doorAuthHold()
        || (m_entries && m_entries->startRaceRunning()))
        return;
    m_userInfoPending = false;
    failUserInfo(m_userInfoLastStatus);
}

void AuthManager::failUserInfo(int statusCode)
{
    if (m_background) {   // nothing is changed to: who runs it says so and tries again
        if (statusCode == 401 && !m_password.isEmpty() && !dropRefusedPassword(m_password))
            statusCode = 0;       // signed in again while this was asked: the next try has the new password
        m_restoringSession = false;
        emit restoringChanged();
        emit accountChangeFailed(accountName(), statusCode == 401 || statusCode == 403);
        return;
    }
    // The account changed to does not answer: back to the one it came from, which is still signed in.
    // Only its password goes when the server refused it (401; a 403 can come from any gateway on the way); the
    // account stays in the list, to sign in again.
    if (m_changing && m_returnSlot) {
        const QString name = accountName();
        const bool refused = statusCode == 401 || statusCode == 403;
        if (statusCode == 401)
            dropRefusedPassword(m_password);
        m_restoringSession = false;
        useSlot(*m_returnSlot);
        m_returnSlot.reset();
        emit accountChangeFailed(name, refused);
        tryRestore();
        return;
    }
    // Nobody to go back to (at the start, or after a sign-out): the next account that has not been tried, so one
    // server that is down or says no does not close the others. Each account stays: a password goes only when its
    // server refused it (401; a 403 can come from any gateway on the way).
    const bool refused = statusCode == 401 || statusCode == 403;
    const QVector<talq::accounts::Account> all = talq::accounts::list(m_settings);
    if (m_restoringSession && !m_adding && all.size() > 1) {
        if (statusCode == 401) dropRefusedPassword(m_password);
        m_tried.append(m_slot);
        for (const talq::accounts::Account &a : all) {
            if (m_tried.contains(a.slot)) continue;
            const QString name = accountName();
            m_changing = true;
            m_restoringSession = false;
            useSlot(a.slot);
            emit accountChangeFailed(name, statusCode == 401);
            tryRestore();
            return;
        }
        // None of them: the sign-in page, for the one it began with.
        if (m_tried.first() != m_slot) useSlot(m_tried.first());
    } else if (refused) {
        dropRefusedPassword(m_password);
        clearCredentials();
    }
    m_tried.clear();
    m_changing = false;
    m_restoringSession = false;
    emit restoringChanged();

    if (statusCode == 0) {
        // Network error (DNS, timeout, no connection)
        setError("Cannot connect to server. Check your network.");
    } else if (statusCode == 401 || statusCode == 403) {
        setError("Authentication failed. Please log in again.");
    } else {
        setError("Server error (" + QString::number(statusCode) + "). Try again later.");
    }
    setStatus({});
    setLoggedIn(false);
}

void AuthManager::finishUserInfo(const QJsonObject &data)
{
    m_restoringSession = false;
    emit restoringChanged();

    m_userId = data["id"].toString();
    // The canonical uid, which is what WebDAV addresses a home by. Until
    // this landed, every DAV URL in the app was built from the LOGIN NAME
    // -- identical on a local-account server, wrong on LDAP or email
    // login. See ApiClient::davUser().
    m_api->setDavUserId(m_userId);
    m_displayName = data["displayname"].toString();
    if (m_displayName.isEmpty())
        m_displayName = m_userId;
    talq::accounts::saveIdentity(m_settings, m_slot, m_userId, m_displayName);

    // A server can have more than one address, so the one that was asked may give another as the account's own.
    // Its password works there, and it is somebody who is here already: the new sign-in goes to their place.
    QString known;
    if (std::exchange(m_unasked, false) && !m_background && !m_adding
        && talq::accounts::isDuplicate(m_settings, m_slot, &known)) {
        const QString temporary = m_slot;
        talq::accounts::save(m_settings, { known, m_serverUrl, m_user, {}, {} });
        talq::accounts::saveIdentity(m_settings, known, m_userId, m_displayName);
        savePasswordSecure(known, m_password);
        useSlot(known);
        talq::accounts::remove(m_settings, temporary);
        deletePasswordSecure(temporary);
    }

    emit userInfoChanged();
    setLoggedIn(true);
    m_changing = false;
    m_returnSlot.reset();
    m_tried.clear();
    setStatus({});
    qDebug() << "Logged in as" << m_displayName << "(" << m_userId << ")";

    fetchServerInfo();
}

void AuthManager::fetchServerInfo()
{
    m_api->get("cloud/capabilities", [this](bool ok, const QJsonObject &data, int status) {
        if (!ok) {
            // Capabilities are fetched exactly once per session and every
            // gated feature reads them, so losing this one request used to
            // mean silently running the whole session as if the server were
            // ancient — tags and presets simply missing, on one machine only,
            // with nothing in the log to explain it. Retry a few times with
            // backoff before giving up, and say so out loud when we do.
            if (m_capabilityRetries < kMaxCapabilityRetries) {
                const int delayMs = 2000 * (1 << m_capabilityRetries);  // 2s, 4s, 8s
                ++m_capabilityRetries;
                qWarning() << "capabilities: fetch failed (status" << status
                           << ") — retry" << m_capabilityRetries << "of"
                           << kMaxCapabilityRetries << "in" << delayMs << "ms";
                QTimer::singleShot(delayMs, this, [this]() {
                    if (m_loggedIn) fetchServerInfo();
                });
            } else {
                qWarning() << "capabilities: giving up after"
                           << kMaxCapabilityRetries
                           << "attempts — server features stay DISABLED for "
                              "this session (tags, presets and any other "
                              "capability-gated feature will not appear)";
            }
            return;
        }
        m_capabilityRetries = 0;
        talq::accounts::saveServerName(m_settings, m_slot, data["capabilities"].toObject()["theming"].toObject()
                                                               ["name"].toString());

        // Nextcloud version
        auto version = data["version"].toObject();
        m_ncVersion = version["string"].toString();
        if (m_ncVersion.isEmpty()) {
            int major = version["major"].toInt();
            int minor = version["minor"].toInt();
            int micro = version["micro"].toInt();
            m_ncVersion = QString("%1.%2.%3").arg(major).arg(minor).arg(micro);
        }

        // Talk capabilities
        auto caps = data["capabilities"].toObject();
        auto spreed = caps["spreed"].toObject();

        // Talk version from features
        auto talkVersion = spreed["version"].toString();
        if (!talkVersion.isEmpty())
            m_talkVersion = talkVersion;

        // The WHOLE config block, kept. Until 0.65.3 this object was opened
        // only to read the signaling mode and then dropped, so every
        // server-side preference the user had set — attachment folder, typing
        // and read privacy, whether calls are even enabled, the recording and
        // SIP flags — was invisible to the client and TalQ substituted its own
        // local answer. Anything reading it must tolerate a missing key: an
        // older Talk simply does not send most of these.
        auto config = spreed["config"].toObject();
        m_serverConfig = config;

        // Signaling mode.
        //
        // ⚠ The key is `mode`, NOT `signalingMode`. Talk 24 emits it as
        // config.signaling.mode (lib/Capabilities.php:329) and has done for
        // many versions; reading `signalingMode` matched nothing, fell into the
        // else-branch below and made every build report "Internal" — including
        // a server that is never anything but the HPB. That is
        // log-only, but the HPB is exactly the subsystem we read logs to debug,
        // so it has been quietly misreporting the thing under investigation.
        // The old key stays as a fallback for servers old enough to send it.
        auto signaling = config["signaling"].toObject();
        auto signalingMode = signaling["mode"].toString();
        if (signalingMode.isEmpty())
            signalingMode = signaling["signalingMode"].toString();
        if (!signalingMode.isEmpty()) {
            if (signalingMode == "internal")
                m_signalingMode = "Internal";
            else if (signalingMode == "external")
                m_signalingMode = "High Performance Backend";
            // Talk's third value is `conversation_cluster`
            // (lib/Config.php:34), never "clustered" — the old spelling here
            // matched nothing and fell through to the raw string.
            else if (signalingMode == "conversation_cluster")
                m_signalingMode = "Clustered HPB";
            else
                m_signalingMode = signalingMode;
        } else {
            m_signalingMode = "Internal";
        }

        // Feature capabilities. Keep the WHOLE list: before 0.65.0 this loop
        // extracted the single literal "threads" and dropped everything else,
        // which left no way to gate anything version-dependent. setFeatures()
        // replaces the set wholesale rather than merging, so logging out of a
        // Talk 24 server and into an older one in the same process cannot carry
        // the newer server's flags across.
        auto features = spreed["features"].toArray();
        std::vector<std::string> featureList;
        featureList.reserve(features.size());
        for (const auto &f : features) {
            const QString name = f.toString();
            if (!name.isEmpty())
                featureList.push_back(name.toStdString());
        }
        m_capabilities.setFeatures(featureList);
        // Per-topic seen positions synced through the server app (its own capabilities key).
        const QJsonObject threadRead = caps.value(QStringLiteral("talq_thread_read")).toObject();
        m_capabilities.setThreadRead(threadRead.value(QStringLiteral("version")).toInt(0),
                                     threadRead.value(QStringLiteral("push")).toBool(false));
        m_capabilities.setNotifyPush(caps.contains(QStringLiteral("notify_push")));

        qDebug() << "Server info: NC" << m_ncVersion << "Talk" << m_talkVersion
                 << "Signaling:" << m_signalingMode
                 << "| features:" << int(m_capabilities.size())
                 << "| config sections:" << m_serverConfig.keys()
                 << "threads:" << hasThreadsSupport()
                 << "tags:" << supportsConversationTags()
                 << "presets:" << supportsConversationPresets()
                 << "recording:" << recordingAvailable()
                 << "readStatus:" << sharesReadStatus()
                 << "typing:" << sharesTypingStatus();
        emit serverInfoChanged();
    });
}

// --- server-side config readers ------------------------------------------
//
// One shape for all three: look up the section, then the key, and hand back the
// caller's fallback the moment either is missing. `isUndefined()` rather than a
// truthiness test matters — `false`, `0` and `""` are all legitimate values the
// server sends deliberately, and treating them as "absent" would silently
// substitute the fallback for a setting the user actually chose.

bool AuthManager::configBool(const QString &section, const QString &key, bool fallback) const
{
    const QJsonValue v = m_serverConfig.value(section).toObject().value(key);
    return v.isUndefined() ? fallback : v.toBool(fallback);
}

int AuthManager::configInt(const QString &section, const QString &key, int fallback) const
{
    const QJsonValue v = m_serverConfig.value(section).toObject().value(key);
    return v.isUndefined() ? fallback : v.toInt(fallback);
}

QString AuthManager::configString(const QString &section, const QString &key,
                                  const QString &fallback) const
{
    const QJsonValue v = m_serverConfig.value(section).toObject().value(key);
    return v.isUndefined() ? fallback : v.toString(fallback);
}

Organisation *AuthManager::signInOrganisation() const
{
    Organisation *org = Organisation::instance();
    if (!org || !org->isActive())
        return nullptr;
    // The first account's place is the organisation's, unless it is free and somebody is being added there.
    return (m_slot.isEmpty() && !m_adding) || talq::org::sameServer(org->server(), m_serverUrl) ? org : nullptr;
}

QString AuthManager::accountName() const
{
    const talq::accounts::Account a = talq::accounts::read(m_settings, m_slot);
    const QString who = a.displayName.isEmpty() ? a.loginName : a.displayName;
    return who + QStringLiteral(" (") + QUrl(a.serverUrl).host() + QLatin1Char(')');
}

void AuthManager::useSlot(const QString &slot)
{
    m_slot = slot;
    talq::accounts::setActive(m_settings, slot);
    emit accountChanged();
}

void AuthManager::prepareNewAccount()
{
    m_adding = true;
    m_slot = talq::accounts::newSlot(m_settings);
}

void AuthManager::handSignInTo(const QString &slot)
{
    if (!m_adding || slot == m_slot) return;
    talq::accounts::save(m_settings, { slot, m_serverUrl, m_user, {}, {} });
    savePasswordSecure(slot, m_password);
}

void AuthManager::useInBackground(const QString &slot)
{
    m_background = true;
    m_slot = slot;
}

void AuthManager::forgetNewAccount()
{
    if (m_adding) clearCredentials();
}

void AuthManager::confirmSignIn()
{
    if (!m_loggedIn || m_background || m_changing || m_restoringSession || m_confirming || m_api->doorAuthHold()) return;
    m_confirming = true;
    m_api->fetchCurrentUser([this, slot = m_slot, password = m_password](bool ok, const QJsonObject &, int statusCode) {
        m_confirming = false;
        // Through a door it is 0 until home or a second entry has said the same (EntryController).
        if (ok || statusCode != 401 || !m_loggedIn || slot != m_slot || password != m_password) return;
        QTimer::singleShot(0, this, [this, slot]() {
            if (m_loggedIn && !m_changing && !m_restoringSession && slot == m_slot) emit signInRefused();
        });
    });
}

void AuthManager::leaveRefused()
{
    if (!m_loggedIn || m_changing || m_restoringSession) return;
    const QString slot = m_slot, name = accountName(), password = m_password, kept = loadPasswordSecure(m_slot);
    const bool renewed = !kept.isEmpty() && kept != password;   // signed in again meanwhile: with that one, then
    QString next = slot;
    bool any = renewed;
    if (!renewed) {
        for (const talq::accounts::Account &a : talq::accounts::list(m_settings)) {
            if (a.slot == slot) continue;
            next = a.slot;
            any = true;
            break;
        }
    }
    qInfo() << "Accounts: the server no longer accepts the one on screen" << (renewed ? "as it was; it has a newer sign-in" : "");
    m_returnSlot.reset();
    m_changing = any;
    m_keepsSession = true;      // what it had unsent stays with it
    endSession();
    m_keepsSession = false;
    if (!renewed) dropRefusedPassword(password);
    if (any) {
        m_tried.clear();
        if (!renewed) {
            m_tried.append(slot);
            emit accountChangeFailed(name, true);
        }
        useSlot(next);
        tryRestore();
        return;
    }
    clearCredentials();
    useSlot(QString());
    setError("Authentication failed. Please log in again.");
}

bool AuthManager::dropRefusedPassword(const QString &refused)
{
    const QString kept = loadPasswordSecure(m_slot);
    if (!kept.isEmpty() && kept != refused) return false;
    deletePasswordSecure(m_slot);
    forgetCalls(m_slot);
    emit accountRefused(m_slot);
    return true;
}

// The list of calls (CallLog) of an account that is not on screen; the window forgets that of the one that is.
void AuthManager::forgetCalls(const QString &slot)
{
    const talq::accounts::Account a = talq::accounts::read(m_settings, slot);
    if (const QString scope = talq::accountScopeKey(a.serverUrl, a.userId); !scope.isEmpty())
        QSettings().remove(QStringLiteral("Calls/") + scope);
}

void AuthManager::removeAccount(const QString &slot)
{
    if (slot == m_slot || !talq::accounts::isSlot(slot)) return;
    forgetCalls(slot);
    talq::accounts::remove(m_settings, slot);
    deletePasswordSecure(slot);
    talq::accounts::removeDataDir(slot);
    emit accountRemoved(slot);
}

bool AuthManager::changeAccount(const QString &slot)
{
    if (slot == m_slot || m_adding || m_background || m_changing || m_restoringSession || m_waitingForBrowser
        || !talq::accounts::isSignedIn(m_settings, slot))
        return false;
    qInfo() << "Accounts: changing to another account";
    if (m_loggedIn) m_returnSlot = m_slot;
    else            m_returnSlot.reset();
    m_changing = true;
    m_keepsSession = true;
    endSession();
    m_keepsSession = false;
    useSlot(slot);
    tryRestore();
    return true;
}

void AuthManager::logout()
{
    const QString left = m_slot;
    cancelLogin();
    clearCredentials();
    const QVector<talq::accounts::Account> others = talq::accounts::list(m_settings);
    m_returnSlot.reset();
    m_changing = !others.isEmpty();   // another account follows, not the sign-in page
    endSession();
    talq::accounts::removeDataDir(left);
    emit accountRemoved(left);
    if (m_changing) {
        useSlot(others.first().slot);
        tryRestore();
    } else {
        useSlot(QString());
    }
}

// What ends with the account on screen, whether it was signed out or another one is shown now.
void AuthManager::endSession()
{
    cancelLogin();
    m_api->cancelAll();
    // Whatever cloud/user was still undecided has just ended with cancelAll, as before.
    // Nothing may ask it again for the account that is leaving (#185: the entry list
    // empties with the credentials below, which can change the active entry).
    m_userInfoPending = false;
    ++m_userInfoGen;
    m_api->setCredentials({}, {});
    // Clear credentials from memory (zero before releasing)
    m_password.fill(QChar(0)); m_password.clear();
    m_user.fill(QChar(0)); m_user.clear();
    m_serverUrl.clear();
    setLoggedIn(false);
    m_userId.clear();
    m_displayName.clear();
    // Drop the server's feature set with the session. Leaving it behind would
    // let the PREVIOUS server's capabilities gate decisions made against the
    // next one — the sign-out-of-one-server, sign-in-to-an-older-one case.
    m_capabilities.reset();
    m_serverConfig = QJsonObject();
    m_capabilityRetries = 0;
    emit userInfoChanged();
    emit serverInfoChanged();
}

void AuthManager::setError(const QString &msg)
{
    if (m_error != msg) {
        m_error = msg;
        emit errorChanged();
    }
}

void AuthManager::setStatus(const QString &msg)
{
    if (m_status != msg) {
        m_status = msg;
        emit statusChanged();
    }
}

void AuthManager::setLoggedIn(bool v)
{
    if (m_loggedIn != v) {
        m_loggedIn = v;
        emit loggedInChanged();
    }
}

void AuthManager::setWaiting(bool v)
{
    if (m_waitingForBrowser != v) {
        m_waitingForBrowser = v;
        emit waitingChanged();
    }
}

void AuthManager::saveCredentials()
{
    talq::accounts::save(m_settings, { m_slot, m_serverUrl, m_user, {}, {} });
    talq::accounts::saveIdentity(m_settings, m_slot, {}, {});   // the server says who it is in a moment
    // Password goes to Windows Credential Manager, NOT QSettings
    savePasswordSecure(m_slot, m_password);
    m_settings.remove("auth/password");  // ensure no plaintext copy
}

void AuthManager::clearCredentials()
{
    talq::accounts::remove(m_settings, m_slot);
    deletePasswordSecure(m_slot);
}
