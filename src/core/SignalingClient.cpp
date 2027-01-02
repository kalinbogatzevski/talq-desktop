#include "core/Version.h"
#include "core/SignalingClient.h"
#include "core/ClientRef.h"
#include "core/TalqLog.h"
#include "core/ChatSyncLogic.h"
#include "core/HpbPool.h"
#include "core/HpbPoolPolicy.h"
#include "core/WebSocketProxy.h"
#include "core/SystemProxy.h"
#include "core/MediaProxyPolicy.h"
#include "core/ForceMutePolicy.h"
#include "core/RoomJoinPolicy.h"
#include <QNetworkProxy>
#include <QNetworkRequest>
#include <QJsonDocument>
#include <QSettings>
#include <QDateTime>
#include <QHostInfo>
#include <QTcpSocket>
#include <QElapsedTimer>
#include <QSet>
#include <QUrl>
#include <memory>
#include <vector>
#include <limits>
#include <string>
#include <utility>

// bug 3 — a cached peer TalQ version is only trusted as "current" if observed
// within this window; older entries render as no chip rather than a wrong
// number. Generous because TalQ identity is sticky and re-announces are
// infrequent (room overlap / calls), so we would rather under-blank than show
// a confidently-wrong stale version.
static constexpr qint64 kPeerVersionFreshMs = 30LL * 24 * 60 * 60 * 1000; // 30 days

// TCP:443 connects per candidate in the nearest-HPB probe (see probeHpbPool).
static constexpr int kProbeSamples = 4;

// Parse the host from a signaling URL (wss://host/path, https://host/path).
static QString hpbHostOf(const QString &url)
{
    const QUrl u(url.trimmed());
    if (!u.host().isEmpty()) return u.host();
    QString s = url.trimmed();
    const int i  = s.indexOf(QStringLiteral("://")); if (i  >= 0) s = s.mid(i + 3);
    const int sl = s.indexOf(QLatin1Char('/'));      if (sl >= 0) s = s.left(sl);
    const int c  = s.lastIndexOf(QLatin1Char(':'));  if (c  >= 0) s = s.left(c);
    return s;
}

// Normalise a pool url to the BASE url (no trailing "/spreed"): connectWebSocket()
// appends "/spreed" itself, so a pool url that already carries it would double
// up to /standalone-signaling/spreed/spreed → 404.
static QString hpbBaseUrl(const QString &url)
{
    QString base = url.trimmed();
    if (base.endsWith(QLatin1Char('/')))         base.chop(1);
    if (base.endsWith(QLatin1String("/spreed"))) base.chop(7);
    return base;
}

// The WebSocket URL for a base signaling URL (https://host/path -> wss://host/path/spreed).
static QString hpbSocketUrl(const QString &baseUrl)
{
    QString wsUrl = baseUrl;
    wsUrl.replace("https://", "wss://").replace("http://", "ws://");
    if (!wsUrl.endsWith("/"))
        wsUrl += "/";
    wsUrl += "spreed";
    return wsUrl;
}

// Host keys for HpbRehomePolicy::observeProbe, in candidate order.
static std::vector<std::string> hpbHostKeys(const QStringList &urls)
{
    std::vector<std::string> hosts;
    hosts.reserve(size_t(urls.size()));
    for (const QString &u : urls)
        hosts.push_back(hpbHostOf(u).toStdString());
    return hosts;
}

SignalingClient::SignalingClient(ApiClient *api, QObject *parent)
    : QObject(parent)
    , m_api(api)
{
    talq::watchProxyAuthentication(m_ws);
    connect(&m_ws, &QWebSocket::connected, this, &SignalingClient::onConnected);
    connect(&m_ws, &QWebSocket::disconnected, this, &SignalingClient::onDisconnected);
    connect(&m_ws, &QWebSocket::textMessageReceived, this, &SignalingClient::onTextMessage);
    connect(&m_ws, &QWebSocket::errorOccurred, this, [this](QAbstractSocket::SocketError err) {
        qWarning() << "Signaling: WebSocket error:" << err << m_ws.errorString();
        // A1 fix — a pure CONNECT failure (host unreachable / refused — the normal
        // case during an outage, and exactly when the 250ms fast-resume retry
        // fires) was believed not to emit `disconnected`. Qt 6.10 does emit it:
        // QWebSocketPrivate::processStateChanged turns the TCP socket's
        // Unconnected state into `disconnected` for a Connecting websocket, and it
        // arrives BEFORE this error (field log 11:31:41.180), so onDisconnected()
        // normally arms the retry first and the isActive() guard below no-ops.
        // A failed HTTP upgrade (a non-101 answer, e.g. a 502 from the web front
        // while signaling behind it is down) reports in the OTHER order:
        // processHandshake emits this error while the socket is still Connecting,
        // then disconnects it. onDisconnected() does the bookkeeping for that
        // attempt, so act here ONLY when the socket is already Unconnected.
        // Handling it here as well ran resumeAfterFailedAttempt twice for one
        // attempt: the second pass read "the settings attempt failed too" and
        // dropped the resume id, and the retry doubled the backoff twice.
        // Kept as the safety net for a failure that reports only an error (the
        // socket never left Unconnected): without a pending retry, signaling
        // would stay dead until restart. A socket still Connecting or Closing
        // always ends in `disconnected`, or in m_connectTimer's abort.
        if (m_ws.state() == QAbstractSocket::UnconnectedState) {
            if (m_fastResumePending) onAttemptFailedBeforeHello();
            if (!m_reconnectTimer.isActive()) reconnect();   // guard vs onDisconnected double-arm
        }
    });

    m_reconnectTimer.setSingleShot(true);
    connect(&m_reconnectTimer, &QTimer::timeout, this, &SignalingClient::start);
    m_joinDeferTimer.setSingleShot(true);
    m_joinDeferTimer.setInterval(8000);
    connect(&m_joinDeferTimer, &QTimer::timeout, this, &SignalingClient::joinWithoutHello);

    // Clear typing indicator after 15s (safety net)
    m_typingClearTimer.setSingleShot(true);
    m_typingClearTimer.setInterval(15000);
    connect(&m_typingClearTimer, &QTimer::timeout, this, [this]() {
        if (!m_typingUser.isEmpty()) {
            m_typingUser.clear();
            m_typingRoom.clear();
            emit typingUserChanged();
        }
    });

    loadPersistedPeerClients();

    // Periodic talq.client re-announce while in a room. Defense-in-depth
    // for the upgrade case: a peer that joined the room before us
    // upgraded silently keeps a stale-version cache for the whole session
    // unless something forces a re-announce. The one-shot room-join hello
    // covers a fresh peer-join, but co-resident sessions need this tick.
    // 5 minutes is small relative to a long call/chat session and well
    // under the spam threshold (the receive path de-duplicates by info
    // string equality, so an unchanged version triggers no state churn).
    m_talqClientReannounce.setInterval(5 * 60 * 1000);
    connect(&m_talqClientReannounce, &QTimer::timeout, this, [this]() {
        if (!m_currentRoom.isEmpty() && m_ws.state() == QAbstractSocket::ConnectedState)
            sendTalqClientHello();
    });

    m_monoClock.start();

    // Connect bound (see m_connectTimer). ONE timer covers every m_ws.open():
    // fast resume and full connect both go through connectWebSocket(). Qt 6.10:
    // abort() on a connecting QWebSocket drops the TCP socket straight to
    // Unconnected, which QWebSocketPrivate::processStateChanged turns into
    // exactly one `disconnected` and no errorOccurred. So onDisconnected() does
    // the bookkeeping: the retry after a failed fast resume is a settings fetch
    // + HPB probe -- the actual failover -- still carrying the resume id
    // (talq::resumeAfterFailedAttempt).
    m_connectTimer.setSingleShot(true);
    connect(&m_connectTimer, &QTimer::timeout, this, [this]() {
        const auto st = m_ws.state();
        if (st == QAbstractSocket::ConnectedState || st == QAbstractSocket::UnconnectedState)
            return;
        const qint64 boundMs = m_connectBoundMs;
        ++m_connectTimeouts;
        qWarning().nospace() << "Signaling: connect to " << hpbHostOf(m_signalingUrl)
                             << " timed out after " << boundMs / 1000 << " s -> aborting";
        m_ws.abort();
    });

    // HPB signaling keepalive (see m_keepAliveTimer). Ping every 25 s while
    // the socket is up so the server's 60 s read-deadline -- and any idle
    // proxy/NAT -- never culls the connection mid-call. Started on connect,
    // stopped on disconnect. The same tick drives the pong watchdog and the
    // idle re-home check, both of which only make sense while connected.
    m_keepAliveTimer.setInterval(int(talq::kSigKeepAliveIntervalMs));
    connect(&m_keepAliveTimer, &QTimer::timeout, this, [this]() {
        if (m_ws.state() != QAbstractSocket::ConnectedState)
            return;
        const auto verdict = m_pongWatchdog.onKeepAliveTick(sigNow());
        if (verdict != talq::PongWatchdogPolicy::Verdict::SendPing) {
            // An earlier ping is still unanswered, or the clock jumped: settle
            // that first. Not the moment to re-home.
            applyWatchdogVerdict(verdict);
            return;
        }
        m_ws.ping();
        m_pongDeadline.start(int(talq::kSigPongTimeoutMs));
        maybeStartRehomeProbe();
    });
    m_pongDeadline.setSingleShot(true);
    connect(&m_pongDeadline, &QTimer::timeout, this, [this]() {
        if (m_ws.state() == QAbstractSocket::ConnectedState)
            applyWatchdogVerdict(m_pongWatchdog.onDeadline(sigNow()));
    });
    connect(&m_ws, &QWebSocket::pong, this,
            [this](quint64 elapsed, const QByteArray &) {
        m_pongWatchdog.onInbound(sigNow());
        m_pongDeadline.stop();
        qDebug() << "Signaling: keepalive pong, RTT" << elapsed << "ms";
        // Keep the telemetry RTT fresh for the life of the connection: the
        // one-shot nearest-HPB probe only measures at connect time, so
        // without this selectedSignalingRttMs() would freeze at whatever it
        // was when the session started.
        m_signalingRttMs = static_cast<int>(elapsed);
        emit signalingRttChanged(m_signalingRttMs);
    });
}

// A1 — resume reconnect backoff. A held resume id means the server is keeping
// our session alive for only a short grace (~30s on strukturag), so race to the
// socket fast rather than the cold-start exponential backoff.
static constexpr int kResumeReconnectMs = 250;

void SignalingClient::joinWithoutHello()
{
    m_helloDue = false;
    m_joinDeferTimer.stop();
    if (std::exchange(m_joinDeferred, false) && !m_currentRoom.isEmpty())
        joinRoom(m_currentRoom, /*force*/true);
}

void SignalingClient::start()
{
    m_helloDue = true;
    // A1 fast resume: if we hold a resume id AND a cached signaling URL, skip the
    // REST settings fetch (the resume hello only needs m_resumeId — the freshly
    // fetched ticket/auth is pure waste on this path) and go straight to the
    // WebSocket. This is what keeps the resume inside the server's grace window.
    // Cold start, or a definitive resume rejection (which clears m_resumeId),
    // falls through to the full settings fetch. So does a fast resume that
    // already failed at the socket (m_resumeViaSettings): the settings fetch and
    // HPB probe pick a server that answers, and the hello there still resumes.
    if (!m_resumeId.isEmpty() && !m_signalingUrl.isEmpty() && !m_resumeViaSettings) {
        m_fastResumePending = true;
        connectWebSocket();
        return;
    }
    if (m_resumeViaSettings && !m_resumeId.isEmpty())
        qInfo() << "Signaling: resuming via settings fetch + HPB probe (fast resume failed)";
    fetchSettings();
}

void SignalingClient::stop()
{
    m_reconnectTimer.stop();
    m_talqClientReannounce.stop();
    m_keepAliveTimer.stop();
    m_pongDeadline.stop();
    m_connectTimer.stop();
    m_connectTimeouts = 0;
    m_rehomeUrl.clear();
    m_rehomeReturnUrl.clear();
    m_rehomeSettings = QJsonObject();
    m_rehomeConnectPending = false;
    m_rehome.reset();          // also drops an outstanding probe/verification result
    m_rehome.onCallBusyChanged(sigNow(), m_callBusy);   // a reset must not forget a live call
    sendBye();                 // graceful HPB disconnect (matches upstream)
    // The close is answered a moment later. That is no lost line: a reconnect scheduled for it
    // came up in the next account and threw its fresh session out, in the middle of a call.
    m_closingOnPurpose = m_ws.state() != QAbstractSocket::UnconnectedState;
    m_helloDue = false;
    m_joinDeferred = false;
    m_joinDeferTimer.stop();
    m_ws.close();
    ++m_settingsRun;           // a settings answer or a probe still out belongs to this account
    m_sessionId.clear();
    m_resumeId.clear();        // bye released the session -- no resume after a deliberate stop
    m_resuming = false;
    m_fastResumePending = false;
    m_resumeViaSettings = false;
    m_roomAckedBeforeDrop = false;
    m_roomAckedTokenBeforeDrop.clear();
    // Only a sign-out or a change of account stops this: the next hello must not join this account's
    // last room again as the next one.
    m_currentRoom.clear();
    m_roomJoinAcked = false;
    m_roomJoinPending.invalidate();
    m_roomJoinWaiters = 0;
    m_roomLeavePending = false;
    m_ncSessionToHpbSid.clear();
    m_participantCallFlags.clear();
    m_sessionEstablished = false;   // A2 — deliberate stop is a clean slate
    m_sessionToUserId.clear(); // 1.0 audit — release the session->userId map on a
                               // deliberate disconnect/logout (no grace after stop)
    m_reconnectDelay = 2000;
    if (m_authenticated) {
        m_authenticated = false;
        emit connectedChanged();
    }
}

void SignalingClient::fetchSettings()
{
    // An idle re-home fetched the settings (fresh ticket) moments before it gave
    // up the working session (switchHpbTo), so its connect does not depend on
    // Nextcloud answering a second time. Only that re-home's own step uses them.
    const QJsonObject rehomeSettings = std::exchange(m_rehomeSettings, QJsonObject());
    if (!m_rehomeUrl.isEmpty() && !rehomeSettings.isEmpty()) {
        onSettingsFetched(true, rehomeSettings);
        return;
    }
    // Only the newest run connects: an older one's answer must not open the socket a second time.
    m_api->get("apps/spreed/api/v3/signaling/settings",
        [this, run = ++m_settingsRun](bool ok, const QJsonObject &data, int) {
            if (run == m_settingsRun) onSettingsFetched(ok, data);
        });
}

void SignalingClient::onSettingsFetched(bool ok, const QJsonObject &data)
{
    // A pending idle re-home is honoured by THIS fetch only, whatever its
    // outcome -- a failure falls back to the normal probe and backoff.
    // There is no ticket to connect with anyway.
    const QString rehomeUrl = std::exchange(m_rehomeUrl, QString());
    if (!ok) {
        qWarning() << "Signaling: failed to get settings";
        m_rehomeReturnUrl.clear();
        onAttemptFailedBeforeHello();   // a resume carried this far is dropped
        reconnect();
        return;
    }

    m_signalingUrl = data["server"].toString().trimmed();
    m_serverAssignedHpbUrl = m_signalingUrl;
    // Server-provided HPB discovery (optional "servers" field -- see
    // m_discoveredHpbPool in the header). Absent on stock Nextcloud;
    // present when apps/spreed carries the additive server-side patch.
    m_discoveredHpbPool.clear();
    for (const auto &v : data["servers"].toArray()) {
        const QString u = v.toObject()["server"].toString().trimmed();
        if (!u.isEmpty()) m_discoveredHpbPool << u;
    }
    // Manual signaling-server override (hidden, for A/B stability testing —
    // QSettings key Signaling/overrideServer). Pins a specific regional HPB
    // (e.g. a remote HPB node) instead of the per-conversation server the backend
    // assigns; the Nextcloud-issued ticket still validates because a clustered
    // HPB shares the same backend + secret. Empty string = normal behaviour.
    {
        const QString ov = QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ"))
                               .value(QStringLiteral("Signaling/overrideServer")).toString().trimmed();
        if (!ov.isEmpty()) {
            qInfo() << "Signaling: MANUAL override ->" << ov << "(backend gave" << m_signalingUrl << ")";
            m_signalingUrl = ov;
        }
    }
    // Per-instance override (highest precedence). talq-call-test drives each
    // bot to a SPECIFIC HPB to exercise a cross-server clustered call — the
    // process-global QSettings override can't do that (one key, both bots).
    if (!m_serverOverride.isEmpty()) {
        qInfo() << "Signaling: per-instance override ->" << m_serverOverride;
        m_signalingUrl = m_serverOverride;
    }
    if (m_signalingUrl.isEmpty()) {
        qDebug() << "Signaling: no standalone server configured";
        joinWithoutHello();
        return;
    }

    // Auth params: prefer hello v2.0 (signed JWT) when the server
    // provides it, exactly like the official client; fall back to
    // v1.0 (userid/ticket) otherwise.
    QJsonObject authParams = data["helloAuthParams"].toObject();
    QJsonObject v1 = authParams["1.0"].toObject();
    m_userId = v1["userid"].toString();
    m_ticket = v1["ticket"].toString();
    // (v2.0 token is also offered by the server but our v2 hello
    // envelope was rejected at runtime — see sendHello(); we use
    // v1.0, which requires the ticket.)
    m_helloV2Token = authParams["2.0"].toObject()["token"].toString();

    if (m_ticket.isEmpty()) {
        qWarning() << "Signaling: no ticket in settings";
        joinWithoutHello();
        return;
    }

    qDebug() << "Signaling: server at" << m_signalingUrl;
    // Automatic nearest-HPB selection: unless a server is pinned manually,
    // probe the candidate pool (Nextcloud-assigned server + the
    // organisation's regional pool) and connect to the
    // NEAREST reachable one — a short, stable WebSocket path is what
    // prevents the long-haul socket-death disconnects. Runs on every
    // (re)connect, so a dead HPB (fails the probe) is naturally skipped on
    // reconnect = failover.
    if (manualHpbPin()) {
        m_rehomeReturnUrl.clear();
        connectWebSocket();
    } else if (!rehomeUrl.isEmpty() && hpbHostIsCandidate(rehomeUrl)) {
        // Idle re-home (switchHpbTo): the background probe chose this
        // server and its signaling answered a WebSocket handshake moments
        // ago. Probing again would only re-roll jitter against the server
        // we just left. If this connect still fails before hello,
        // onDisconnected() holds the target down and comes straight back
        // to the server we left (m_rehomeReturnUrl), without probing. A
        // failure on the way back falls through to normal selection.
        const bool returning = m_rehomeReturnUrl.isEmpty();
        qInfo().nospace() << "Signaling: HPB re-home — "
                          << (returning ? "returning to " : "connecting to ")
                          << hpbHostOf(rehomeUrl);
        m_signalingUrl = rehomeUrl;
        m_rehomeConnectPending = true;
        connectWebSocket();
    } else {
        m_rehomeReturnUrl.clear();
        selectNearestHpbAndConnect();
    }
}

bool SignalingClient::manualHpbPin() const
{
    return !m_serverOverride.isEmpty()
        || !QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ"))
                .value(QStringLiteral("Signaling/overrideServer")).toString().trimmed().isEmpty();
}

// By host: a re-home target has been through hpbBaseUrl() (no trailing "/" or
// "/spreed"), while the candidates are the URLs as the server sent them.
bool SignalingClient::hpbHostIsCandidate(const QString &url) const
{
    const QString host = hpbHostOf(url);
    if (host.isEmpty()) return false;
    for (const QString &candidate : hpbCandidateUrls())
        if (hpbHostOf(candidate).compare(host, Qt::CaseInsensitive) == 0)
            return true;
    return false;
}

QStringList SignalingClient::hpbCandidateUrls() const
{
    QStringList urls;
    QStringList serverPool;
    if (!m_serverAssignedHpbUrl.isEmpty()) serverPool << m_serverAssignedHpbUrl;
    serverPool << m_discoveredHpbPool;
    const QStringList organisation = TalQHpb::organisationPool(m_api ? m_api->serverUrl() : QString());
    if (!organisation.isEmpty())
        urls << talq::allowedOrganisationHpbPool(serverPool, organisation);  // only nodes the server lists too
    else
        urls << m_signalingUrl << m_discoveredHpbPool;                         // Nextcloud baseline + discovered pool

    QStringList cands; QSet<QString> seen;
    for (const QString &u : urls) {
        const QString h = hpbHostOf(u);
        if (h.isEmpty() || seen.contains(h)) continue;
        seen.insert(h); cands << u;
    }
    if (cands != m_lastLoggedHpbPool) {
        m_lastLoggedHpbPool = cands;
        qInfo() << "Signaling: HPB candidate pool" << cands;
    }
    return cands;
}

// Nearest-HPB selection on (re)connect: probe the allowed pool, apply the shared
// rule (talq::pickHpb, HpbRehomePolicy.h), then connect. If nothing answers,
// connect to an allowed candidate rather than retaining a now-excluded node.
void SignalingClient::selectNearestHpbAndConnect()
{
    const QStringList cands = hpbCandidateUrls();
    bool currentAllowed = false;
    for (const QString &candidate : cands)
        currentAllowed |= hpbHostOf(candidate).compare(hpbHostOf(m_signalingUrl), Qt::CaseInsensitive) == 0;
    if (!currentAllowed && !cands.isEmpty())
        m_signalingUrl = cands.first();
    if (cands.size() <= 1) { connectWebSocket(); return; } // nothing to choose

    probeHpbPool(cands, [this, run = m_settingsRun](const QStringList &urls,
                               const std::vector<talq::HpbProbeSample> &measured) {
        if (run != m_settingsRun) return;   // stopped, or started again, meanwhile
        // Record what the probe saw (a silent POP is held down once it comes
        // back) and mark held-down candidates, then apply the shared rule.
        std::vector<talq::HpbProbeSample> samples = measured;
        const std::vector<std::string> hosts = hpbHostKeys(urls);
        m_rehome.observeProbe(sigNow(), hosts.data(), samples.data(), int(samples.size()));
        const talq::HpbPick pick = talq::pickHpb(samples.data(), int(samples.size()));
        const QString chosenUrl = pick.index >= 0 ? urls.at(pick.index) : QString();
        const int chosenRtt = pick.index >= 0 ? samples[size_t(pick.index)].minRttMs : -1;

        {
            auto line = qInfo().nospace();
            line << "Signaling: HPB select — " << talq::hpbPickReasonText(pick.reason)
                 << " chosen=" << hpbHostOf(chosenUrl.isEmpty() ? m_signalingUrl : chosenUrl)
                 << " rtt=" << chosenRtt << " (min of " << kProbeSamples << ")"
                 << " incumbentRtt=" << pick.incumbentRttMs
                 << " bestChallengerRtt=" << pick.bestChallengerRttMs
                 << " anyChallengerRtt=" << pick.anyChallengerRttMs;
            if (pick.heldDownRttMs >= 0)   // appended only then: the usual shape is unchanged
                line << " heldDownRtt=" << pick.heldDownRttMs;
        }

        if (!chosenUrl.isEmpty()) {
            m_signalingUrl   = hpbBaseUrl(chosenUrl);   // sticky too — set URL EXPLICITLY
            m_signalingRttMs = chosenRtt;
        }
        // A selection with a silent candidate (a failover) re-checks soon; see
        // HpbRehomePolicy for why "silent" and not "won" decides that.
        m_rehome.onSelection(sigNow(), pick);
        connectWebSocket();
    });
}

// Probe TCP:443 RTT to each candidate HPB. :443 is the web front (Caddy/Apache)
// of every HPB and is always open, so unlike the TURN :3478 probe the connect
// time is a reliable network RTT. Measures only: it never touches m_ws, so the
// idle re-home check runs it while connected. Probe state lives in a shared_ptr
// owned by the timer functor; the sockets are parented to `this`, so a
// destroyed SignalingClient cleans them up on that same path.
void SignalingClient::probeHpbPool(const QStringList &cands, HpbProbeDone done)
{
    // --- Nearest-HPB probe tunables ------------------------------------------
    // A SINGLE TCP:443 sample per candidate is far too noisy to choose between
    // POPs whose true RTTs are close (field: a near POP ~15ms, a mid one
    // ~150ms, a far one ~200ms — but DNS/TLS/loss jitter on one 1200ms window
    // let a FAR POP win, stranding a user on a distant POP). Fix: take several
    // samples per candidate and use the MIN (the true network floor; jitter
    // only ever ADDS latency, so min is the robust estimator); the decision
    // (talq::pickHpb) then only SWITCHES AWAY from the incumbent (the server
    // we're already on, or the Nextcloud baseline on a cold start) if a
    // challenger is faster by a real MARGIN (talq::kHpbSwitchMarginMs). This
    // kills jitter-driven flapping while still following a genuinely nearer POP.
    // kProbeSamples (TCP:443 connects per candidate) is file-scope: the select
    // log line reports it.
    constexpr int kSampleSpacingMs = 120;  // stagger between a candidate's samples
    constexpr int kSelectAfterMs   = 900;  // when to decide (covers 4 staggered samples + RTT)

    // The incumbent = the HPB we last successfully connected to (sticky across
    // reconnects), else the Nextcloud-assigned baseline on a cold start. We only
    // leave it for a clearly-closer POP (see talq::kHpbSwitchMarginMs). This is what stops
    // a jitter-driven reconnect from stranding us on a far POP.
    const QString incumbentHost = hpbHostOf(m_lastConnectedHpbHost.isEmpty()
                                            ? m_signalingUrl : m_lastConnectedHpbHost);

    struct Probe {
        QString url, host;
        int minRtt = -1;                 // best (lowest) sample seen so far
        int samplesDone = 0;             // landed RTT samples: a LIVE incumbent is only
                                         // displaced by a challenger with >= 2 samples,
                                         // so one lucky late sample can't flap us.
        bool isIncumbent = false;
        std::vector<QTcpSocket *> socks;  // outstanding sample sockets, cleaned in the sweep
    };
    auto probes = std::make_shared<std::vector<Probe>>();
    for (const QString &u : cands) {
        Probe p; p.url = u; p.host = hpbHostOf(u);
        p.isIncumbent = (!incumbentHost.isEmpty() && p.host == incumbentHost);
        probes->push_back(std::move(p));
    }
    // Shared "selection fired" latch. DNS lookups + sample timers are async and
    // can complete AFTER the selection singleShot has swept the probes — a late
    // callback must not then create a socket on a finalized probe (leak + the
    // old use-after-free on a freed vector). Callbacks capture the `probes`
    // shared_ptr (keeps the vector alive) AND this latch (no-op once done).
    auto selectionDone = std::make_shared<bool>(false);

    // Fire kProbeSamples staggered TCP:443 connects for one candidate, tracking
    // the running MIN. DNS is resolved once up front (connectToHost(QString)
    // would fold resolver latency into the measured RTT — a cold resolver hit
    // could dwarf the true network gap; timing connectToHost(QHostAddress)
    // isolates the TCP handshake RTT).
    for (size_t i = 0; i < probes->size(); ++i) {
        const QString host = (*probes)[i].host;

        // Does a proxy stand between us and this POP? Asked once per candidate,
        // before any probing, because the answer changes HOW we measure.
        //
        // This is the call site that was missed when the WebSockets were fixed
        // in 0.70.3, and the symptom was subtle rather than loud: a raw
        // QTcpSocket inherits the system proxy like everything else, so on a
        // proxied desk every probe failed, every RTT came back -1, and the
        // "no candidate answered" fallback quietly routed a desk in one region
        // to a POP on another continent. Nothing looked broken -- calls connected, just
        // through the wrong continent.
        const QList<QNetworkProxy> probeProxies = talq::systemTcpProxiesFor(host, 443);
        const std::vector<talq::ProxyCandidate> probeCands =
            talq::toProxyCandidates(probeProxies);
        const int chosenProxy =
            talq::decideMediaProxy(probeCands.data(), int(probeCands.size()));
        const bool viaProxy = (chosenProxy >= 0);
        QNetworkProxy probeProxy;
        if (viaProxy) {
            const QNetworkProxy &src = probeProxies.at(chosenProxy);
            // Re-cast for the same reason the WebSockets do: a proxy Qt labels
            // caching-only cannot carry a socket, and the CONNECT is what we
            // actually need from it.
            probeProxy = src.capabilities().testFlag(QNetworkProxy::TunnelingCapability)
                       ? src
                       : QNetworkProxy(QNetworkProxy::HttpProxy, src.hostName(),
                                       src.port(), src.user(), src.password());
        }

        // Measuring THROUGH a proxy still ranks the POPs correctly, which is the
        // only thing this probe is for. The tunnel is established end to end --
        // Qt reports `connected` only once the proxy has itself reached the
        // target -- so each sample is (client->proxy) + (proxy->POP). The first
        // term is the same for all three candidates, so it inflates every
        // number equally and cancels out of the comparison. Absolute values
        // become meaningless; the ordering, which is what we select on, does not.
        auto startProbe = [this, probes, selectionDone, i, viaProxy, probeProxy]
                          (const QHostAddress &addr, const QString &hostName) {
            for (int s = 0; s < kProbeSamples; ++s) {
                QTimer::singleShot(s * kSampleSpacingMs, this,
                                   [this, probes, selectionDone, i, addr, hostName,
                                    viaProxy, probeProxy]() {
                    if (*selectionDone) return;
                    Probe &pr = (*probes)[i];
                    auto *sock = new QTcpSocket(this);
                    sock->setProxy(viaProxy ? probeProxy
                                            : QNetworkProxy(QNetworkProxy::NoProxy));
                    auto t = std::make_shared<QElapsedTimer>();
                    t->start();
                    pr.socks.push_back(sock);
                    // Capture probes+latch by value so a late 'connected' after the
                    // sweep is a safe no-op (vector kept alive; latch gates it).
                    QObject::connect(sock, &QTcpSocket::connected, this,
                                     [probes, selectionDone, i, t, sock]() {
                        if (*selectionDone) { sock->abort(); return; }
                        const int rtt = int(t->elapsed());
                        Probe &pr = (*probes)[i];
                        ++pr.samplesDone;
                        if (pr.minRtt < 0 || rtt < pr.minRtt) pr.minRtt = rtt;
                        sock->abort();
                    });
                    // By NAME when proxied: a CONNECT to a bare IP is refused by
                    // many corporate proxies, and letting the proxy resolve is
                    // also what the real connection will do. Direct, we keep
                    // using the pre-resolved address so DNS stays out of the
                    // measurement.
                    if (viaProxy)
                        sock->connectToHost(hostName, 443);
                    else
                        sock->connectToHost(addr, 443);
                });
            }
        };

        if (viaProxy) {
            // No lookup needed -- the proxy resolves. Skipping it also avoids
            // failing the whole probe on a network where DNS is proxy-only.
            startProbe(QHostAddress(), host);
            continue;
        }

        QHostInfo::lookupHost(host, this, [startProbe, selectionDone, host](const QHostInfo &info) {
            if (*selectionDone) return;
            if (info.error() != QHostInfo::NoError || info.addresses().isEmpty()) return;
            startProbe(info.addresses().first(), host);
        });
    }

    QTimer::singleShot(kSelectAfterMs, this, [probes, selectionDone, done = std::move(done)]() {
        *selectionDone = true;   // any still-pending callback now no-ops
        // Report every candidate in probe order. Requiring 2 samples to displace
        // a live incumbent (talq::kHpbDisplaceMinSamples) stops a single lucky
        // late sample from re-introducing the jitter this whole rewrite kills.
        QStringList urls;
        std::vector<talq::HpbProbeSample> samples;
        samples.reserve(probes->size());
        for (Probe &pr : *probes) {
            urls << pr.url;
            talq::HpbProbeSample smp;
            smp.minRttMs    = pr.minRtt;
            smp.samples     = pr.samplesDone;
            smp.isIncumbent = pr.isIncumbent;
            samples.push_back(smp);
            for (QTcpSocket *s : pr.socks) { s->disconnect(); s->abort(); s->deleteLater(); }
            pr.socks.clear();
        }
        done(urls, samples);
    });
}

void SignalingClient::connectWebSocket()
{
    const QString wsUrl = hpbSocketUrl(m_signalingUrl);
    const QUrl signalingUrl(wsUrl);
    const QString proxyNote = talq::applyWebSocketProxy(m_ws, signalingUrl);
    qDebug() << "Signaling: connecting to" << wsUrl << "| proxy:" << proxyNote;
    // The ONLY m_ws.open() call site: fast resume and full connect both land
    // here, so this one bound covers both (see m_connectTimer). A host whose
    // last connect was slow starts at a longer step (talq::signalingConnectTimeoutMs).
    m_connectHost = hpbHostOf(m_signalingUrl);
    m_connectBoundMs = talq::signalingConnectTimeoutMs(m_connectTimeouts,
                                                       m_lastConnectMsByHost.value(m_connectHost, -1));
    m_connectStartedMs = m_monoClock.elapsed();
    m_connectTimer.start(int(m_connectBoundMs));
    QNetworkRequest request(signalingUrl);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("TalQ/") + talq::clientref::appVersion());
    m_ws.open(request);
}

void SignalingClient::onConnected()
{
    qDebug() << "Signaling: WebSocket connected, waiting for welcome";
    m_connectTimer.stop();
    m_connectTimeouts = 0;
    m_closingOnPurpose = false;   // a new socket is up: from here a close is a lost line again
    // Remember how long this host took, so the next connect to it is not
    // bounded below what it needs. A reading beyond the cap can only come from
    // a suspend during the connect; it says nothing about the host.
    const qint64 connectMs = m_monoClock.elapsed() - m_connectStartedMs;
    if (m_connectStartedMs >= 0 && connectMs >= 0 && connectMs <= talq::kSigConnectTimeoutMaxMs
        && !m_connectHost.isEmpty()) {
        if (connectMs > talq::kSigConnectTimeoutMs)
            qInfo().nospace() << "Signaling: connect to " << m_connectHost << " took " << connectMs
                              << " ms -> the next connect to it allows "
                              << talq::signalingConnectTimeoutMs(0, connectMs) / 1000 << " s";
        m_lastConnectMsByHost.insert(m_connectHost, connectMs);
    }
    m_connectStartedMs = -1;
    m_pongWatchdog.reset(sigNow());
    m_reconnectDelay = 2000;
    // Remember the HPB we actually connected to — the nearest-HPB probe stays
    // sticky to this on the next reconnect unless a challenger wins by margin,
    // so a one-off jittery probe can't strand us on a far POP.
    m_lastConnectedHpbHost = hpbHostOf(m_signalingUrl);
    m_keepAliveTimer.start();   // keep the HPB session alive (see m_keepAliveTimer)
}

void SignalingClient::onDisconnected()
{
    qDebug() << "Signaling: disconnected";
    // stop() closed it and cleared everything already; a start() since then has its own way.
    if (std::exchange(m_closingOnPurpose, false)) return;
    m_keepAliveTimer.stop();
    m_pongDeadline.stop();
    m_connectTimer.stop();
    bool wasAuth = m_authenticated;
    m_authenticated = false;
    if (wasAuth) {
        // Snapshot for a resume (see m_roomAckedBeforeDrop). Only the drop of
        // the authenticated session: a failed reconnect attempt lands here with
        // the ack already false and must not overwrite it.
        m_roomAckedBeforeDrop = m_roomJoinAcked;
        m_roomAckedTokenBeforeDrop = m_currentRoom;
    }
    m_roomJoinAcked = false;   // room membership is void until re-acked (or resumed) post-reconnect
    m_roomJoinPending.invalidate();   // an unanswered join died with the socket
    m_roomJoinWaiters = 0;
    m_roomLeavePending = false;
    m_sessionId.clear();
    if (!wasAuth) {
        // An idle re-home whose connect failed before hello, although the
        // target's signaling answered a verification moments ago (it can still
        // die in between). Hold it down so neither selection path picks it
        // again soon, and go straight back to the server we left: it was
        // healthy a second ago, and re-probing would let the broken POP win on
        // TCP:443 again.
        if (m_rehomeConnectPending) {
            m_rehomeConnectPending = false;
            const QString failedHost = hpbHostOf(m_signalingUrl);
            const QString back = std::exchange(m_rehomeReturnUrl, QString());
            if (!back.isEmpty()) {
                m_rehome.observeConnectFailure(sigNow(), failedHost.toStdString());
                qWarning().nospace() << "Signaling: HPB re-home to " << failedHost
                                     << " failed before hello -> held down, straight back to "
                                     << hpbHostOf(back);
                m_rehomeUrl = back;   // reconnect(): 250 ms, then connect to it directly
            } else {
                qWarning().nospace() << "Signaling: return to " << failedHost
                                     << " after a failed re-home also failed -> normal selection";
            }
        }
        // A1 — a fast resume that couldn't even establish the socket (a dead
        // POP, the connect bound, a stale cached URL) goes to a full settings
        // refresh (fresh URL + ticket) instead of looping on the same dead fast
        // path, still carrying its resume id once.
        onAttemptFailedBeforeHello();
    }
    if (wasAuth) emit connectedChanged();
    reconnect();
}

void SignalingClient::onAttemptFailedBeforeHello()
{
    using R = talq::ResumeAfterFailure;
    switch (talq::resumeAfterFailedAttempt(!m_resumeId.isEmpty(), m_fastResumePending,
                                           m_resumeViaSettings)) {
    case R::RetryViaSettings:
        qWarning() << "Signaling: fast-resume socket failed -> settings fetch + HPB probe next,"
                   << "keeping the resume id (any cluster member can resume it)";
        m_resumeViaSettings = true;
        break;
    case R::Drop:
        qWarning() << "Signaling: resume via settings fetch failed too -> fresh session next";
        m_resumeId.clear();
        m_resumeViaSettings = false;
        break;
    case R::Unchanged:
        break;
    }
    m_fastResumePending = false;
}

void SignalingClient::onTextMessage(const QString &msg)
{
    // Any inbound frame proves the server can reach us, same as a pong.
    m_pongWatchdog.onInbound(sigNow());
    m_pongDeadline.stop();

    QJsonDocument doc = QJsonDocument::fromJson(msg.toUtf8());
    if (doc.isNull()) {
        qWarning() << "Signaling: received malformed JSON:" << msg.left(200);
        return;
    }
    QJsonObject obj = doc.object();
    QString type = obj["type"].toString();

    // Debug: log all incoming WebSocket messages
    if (type != "hello" && type != "welcome")
        qDebug() << "Signaling: WS <<" << type << msg.left(200);

    if (type == "welcome") {
        qDebug() << "Signaling: received welcome, sending hello";
        sendHello();
    }
    else if (type == "hello") {
        QJsonObject helloObj = obj["hello"].toObject();
        m_sessionId = helloObj["sessionid"].toString();
        // Capture the resume id so a later WS blip can RESUME this session
        // rather than start a new one (which drops us from the call). A fresh
        // hello response carries it; a resume response omits it -> keep ours.
        const QString rid = helloObj["resumeid"].toString();
        if (!rid.isEmpty()) m_resumeId = rid;
        m_authenticated = true;
        m_fastResumePending = false;   // A1 — this attempt authenticated
        m_resumeViaSettings = false;
        m_rehomeConnectPending = false;   // a re-home (or the return from one) landed
        m_rehomeReturnUrl.clear();

        const bool wasResume = m_resuming;
        m_resuming = false;
        // A resume keeps the session in its room server-side (nextcloud-spreed-
        // signaling hub.go: SetClient + NotifySessionResumed, which re-sends the
        // participants list but never a "room" reply), so restore the ack the
        // dropped session had, if we still want the same room. A fresh hello
        // re-joins below and gets its own ack.
        const bool restoreRoomAck = wasResume && m_roomAckedBeforeDrop
                                    && !m_currentRoom.isEmpty()
                                    && m_roomAckedTokenBeforeDrop == m_currentRoom;
        m_roomAckedBeforeDrop = false;
        m_roomAckedTokenBeforeDrop.clear();
        if (restoreRoomAck) m_roomJoinAcked = true;
        // A2 — was there a live session BEFORE this hello? A fresh (non-resumed)
        // hello that replaces an existing in-room session is a session RESET.
        // Capture before we mark the new one established so the very first cold
        // hello is never treated as a reset.
        const bool hadPriorSession = m_sessionEstablished;
        m_sessionEstablished = true;

        // Server features (MCU, etc.) are only present in a FRESH hello
        // response; a resume response omits them, so keep the cached value.
        if (helloObj.contains("server")) {
            QJsonArray features = helloObj["server"].toObject()["features"].toArray();
            QStringList featureList;
            for (const auto &f : features)
                featureList << f.toString();
            m_hasMcu = featureList.contains("mcu");
            qDebug() << "Signaling: features:" << featureList.join(", ") << "MCU:" << m_hasMcu;
        }

        m_helloDue = false;
        m_joinDeferTimer.stop();
        const bool joinWaited = std::exchange(m_joinDeferred, false);
        // The room is joined below. Whoever wants it on connectedChanged (a call that starts now)
        // waits for that join instead of sending one of its own.
        if (!wasResume && !m_currentRoom.isEmpty()) m_roomJoinPending.start();
        const int joinsBefore = m_joinsSent;
        emit connectedChanged();
        const bool joinedMeanwhile = m_joinsSent != joinsBefore;   // a call that starts now, in its own room

        if (wasResume && joinWaited && !joinedMeanwhile && !m_currentRoom.isEmpty()) {
            // Resumed, but in the room of before: the one asked for meanwhile is still to be joined.
            qInfo() << "Signaling: session RESUMED, joining the room asked for meanwhile" << m_currentRoom;
            joinRoom(m_currentRoom, /*force*/ true);
        } else if (wasResume) {
            // Resumed: the server kept us in the room/call across the blip,
            // so do NOT re-join (that would be a fresh join and the peers
            // would see us leave+rejoin). The call survives untouched.
            qDebug() << "Signaling: session RESUMED" << m_sessionId.left(16) + "..."
                     << "room" << m_currentRoom << "acked" << m_roomJoinAcked;
            // A call start waiting on the room may proceed -- unless a
            // connectedChanged handler already moved us to another room.
            if (restoreRoomAck && m_roomJoinAcked)
                emit roomJoined();
        } else {
            qDebug() << "Signaling: authenticated, session:" << m_sessionId.left(20) + "...";
            // Fresh session -- re-join room if we had one. force=true: this is
            // the ONE legitimate same-room re-join (the same-room guard in
            // joinRoom would otherwise no-op it and we'd never re-enter).
            if (!m_currentRoom.isEmpty() && !joinedMeanwhile)
                joinRoom(m_currentRoom, /*force*/ true);
            // A2 — a fresh session that REPLACES a prior in-room session is a
            // reset: the old MCU publisher is dead and the server call-record
            // points at the dead sid. joinRoom above only re-POSTs the ROOM, so
            // tell CallManager to rebuild the publisher, re-join the CALL, and
            // rebuild subscribers under the new sid. (When idle, CallManager
            // no-ops on state.) Not fired on the first cold hello (hadPrior=false)
            // nor on a clean RESUME (handled in the wasResume branch above).
            if (hadPriorSession && !m_currentRoom.isEmpty()) {
                qWarning() << "Signaling: SESSION RESET (fresh hello replaced an in-room session)"
                           << "-> new sid" << m_sessionId.left(16) + "...";
                emit sessionReset(m_sessionId);
            }
        }
    }
    else if (type == "error") {
        QJsonObject errObj = obj["error"].toObject();
        const QString code = errObj["code"].toString();
        qWarning() << "Signaling: error:" << code << errObj["message"].toString();
        // 0.52.7 — "Not allowed to request offer." is produced ONLY in reply to a
        // requestoffer (no other message yields that text). The HPB error carries
        // NO sessionid / request-id, and the outgoing requestoffer carries none
        // either, so we cannot say WHICH peer it is for — emit a typed,
        // sid-agnostic signal and let CallManager apply it to the peers it
        // currently has a requestoffer outstanding for. Deliberately do NOT add a
        // request-id to the outgoing message: the strukturag server won't echo a
        // field it doesn't implement, and inventing signaling fields has broken
        // calls before. Type-correlation is the only safe correlation here.
        if (code == QLatin1String("not_allowed")
            && errObj["message"].toString().contains(QLatin1String("request offer"),
                                                     Qt::CaseInsensitive)) {
            emit requestOfferRejected();
        }
        // #130 -- "Not allowed to publish." answers a publisher offer only.
        if (code == QLatin1String("not_allowed")
            && errObj["message"].toString().contains(QLatin1String("to publish"),
                                                     Qt::CaseInsensitive)) {
            emit publishOfferRejected();
        }
        if (m_resuming) {
            // Resume rejected (e.g. no_such_session -- the grace lapsed).
            qWarning() << "Signaling: resume rejected -> full re-hello";
            m_resuming = false;
            m_resumeId.clear();
            m_resumeViaSettings = false;
            if (m_fastResumePending) {
                // A1 — we took the fast path and skipped the settings fetch, so
                // we have no FRESH ticket for a clean re-auth (a stale ticket can
                // fail). Drop this socket; the reconnect path then does a full
                // fetchSettings (fresh URL + ticket) -> fresh hello -> re-join.
                m_fastResumePending = false;
                m_ws.close();   // -> onDisconnected -> reconnect -> start() (resumeId now empty)
            } else {
                // Normal path: this round already fetched a fresh ticket, so a
                // fresh hello on the same socket is safe.
                sendHello();
            }
        }
    }
    else if (type == "room") {
        if (m_roomLeavePending && obj["room"].toObject()["roomid"].toString().isEmpty()) {
            // The answer to leaveRoom(): an empty roomid. Not a join -- no ack, no roomJoined.
            m_roomLeavePending = false;
            qInfo() << "Signaling: left room (leave acknowledged)";
            emit roomLeft();
            return;
        }
        m_roomLeavePending = false;   // a real join ack means no leave answer is still owed
        qInfo() << "Signaling: joined room";
        m_roomJoinAcked = true;   // authoritative: HPB confirmed room membership
        m_roomJoinPending.invalidate();
        m_roomJoinWaiters = 0;
        emit roomJoined();

        // ── Breakout rooms: the server MOVED us ──────────────────────────
        // When a moderator starts breakout rooms, the HPB does not ask -- it
        // sends the room we are now in, and the client is expected to follow.
        // The token arrives on the `room` message itself, so a token that is
        // not the one we asked for IS the move.
        //
        // TalQ ignored this entirely before 0.65.4 (`grep switchto` = 0 hits),
        // so a participant whose moderator started breakout rooms stayed
        // looking at the main room while the server considered them moved --
        // no error, just the wrong conversation on screen.
        const QString servedToken = obj["room"].toObject()["roomid"].toString();
        if (!servedToken.isEmpty() && !m_currentRoom.isEmpty()
            && servedToken != m_currentRoom) {
            qInfo() << "Signaling: server switched us from" << m_currentRoom
                    << "to" << servedToken << "(breakout rooms)";
            m_currentRoom = servedToken;
            emit switchedToRoom(servedToken);
        }
    }
    else if (type == "message") {
        QJsonObject messageObj = obj["message"].toObject();
        QJsonObject msgData = messageObj["data"].toObject();
        QString msgType = msgData["type"].toString();
        QString senderSessionId = messageObj["sender"].toObject()["sessionid"].toString();

        // WebRTC signaling messages (session-targeted, dispatch before room filter)
        if (msgType == "offer") {
            QString sdp = msgData["payload"].toObject()["sdp"].toString();
            QString sid = msgData["sid"].toString();
            QString roomType = msgData["roomType"].toString("video");
            qInfo() << "Signaling: received offer from" << senderSessionId.left(20) << "sid=" << sid;
            emit offerReceived(senderSessionId, sdp, sid, roomType);
            return;
        }
        if (msgType == "answer") {
            QString sdp = msgData["payload"].toObject()["sdp"].toString();
            QString roomType = msgData["roomType"].toString("video");
            // The HPB echoes the publisher's sid on the answer (hub.go
            // sendMcuMessageResponse), as it does on every candidate.
            const QString answerSid = msgData["sid"].toString();
            qInfo() << "Signaling: received answer from" << senderSessionId.left(20)
                    << "sid=" << answerSid;
            emit answerReceived(senderSessionId, sdp, roomType, answerSid);
            return;
        }
        if (msgType == "candidate") {
            QJsonObject payload = msgData["payload"].toObject();
            // MCU (Janus) sends: payload = {candidate: {candidate: "...", sdpMLineIndex: N}}
            // P2P client sends: payload = {candidate: {candidate: "...", sdpMLineIndex: N}}
            // Extract the inner candidate object if double-nested
            QJsonObject candidate;
            if (payload.contains("candidate") && payload["candidate"].isObject()) {
                candidate = payload["candidate"].toObject();
            } else {
                candidate = payload;
            }
            QString candRoomType = msgData["roomType"].toString("video");
            // The MCU sends "sid" = the subscriber's Janus handle on every
            // candidate, same as on the offer (spreed-signaling clientsession.go
            // sendCandidate). CallManager routes by it: a re-offered peer's new
            // handle trickles candidates BEFORE its offer arrives.
            const QString candSid = msgData["sid"].toString();
            qInfo() << "Signaling: received candidate from" << senderSessionId.left(20)
                     << "roomType=" << candRoomType << "sid=" << candSid;
            emit candidateReceived(senderSessionId, candidate, candRoomType, candSid);
            return;
        }
        if (msgType == "endOfCandidates") {
            emit endOfCandidatesReceived(senderSessionId);
            return;
        }
        if (msgType == "mute" || msgType == "unmute") {
            QString media = msgData["payload"].toObject()["name"].toString();
            bool muted = (msgType == "mute");
            emit remoteMuteChanged(senderSessionId, media, muted);
            return;
        }
        if (msgType == "raiseHand") {
            emit remoteHandChanged(senderSessionId,
                                   msgData["payload"].toObject()["state"].toBool());
            return;
        }

        // A "control" wrapped in a "message" (internal-signaling shape). Under
        // the HPB it arrives as a top-level "control" instead -- handled below.
        if (msgType == "control") {
            handleControlPayload(msgData["payload"].toObject());
            return;
        }
        if (msgType == "unshareScreen") {
            qDebug() << "Signaling: received unshareScreen from" << senderSessionId.left(20);
            emit screenShareStopped(senderSessionId);
            return;
        }

        // TalQ-private deliberate-hangup hint. A 1:1 MCU call holds the peer in a
        // 28s "Reconnecting" peer-grace on participantLeftCall (to survive a
        // transient drop), which can't tell a real hangup from a blip. The peer
        // sends this the instant the user hangs up so we end immediately instead
        // of waiting out the grace. Best-effort: if it's lost, grace→timeout
        // still ends the call (no regression). The HPB relays it untouched.
        if (msgType == "hangup") {
            qDebug() << "Signaling: received hangup from" << senderSessionId.left(20);
            emit peerHungUp(senderSessionId);
            return;
        }

        // Room-scoped messages (typing indicators)
        QString senderRoom = messageObj["sender"].toObject()["roomid"].toString();
        if (!senderRoom.isEmpty() && senderRoom != m_currentRoom) {
            return;
        }

        if (msgType == "startedTyping") {
            QJsonObject senderObj = messageObj["sender"].toObject();
            QString uid = senderObj["userid"].toString();
            if (uid.isEmpty())
                uid = m_sessionToUserId.value(senderObj["sessionid"].toString());
            QString sender = senderObj["displayname"].toString();
            if (sender.isEmpty())
                sender = m_participantNames.value(uid);
            // Never the user id: it is an email address for many.
            if (sender.isEmpty())
                sender = tr("Someone");

            // The user's own other devices do not count.
            if (uid.isEmpty() || uid != m_userId) {
                m_typingUser = sender;
                m_typingRoom = m_currentRoom;
                emit typingUserChanged();
                m_typingClearTimer.start();
            }
        }
        else if (msgType == "stoppedTyping") {
            if (!m_typingUser.isEmpty()) {
                m_typingUser.clear();
                m_typingRoom.clear();
                emit typingUserChanged();
                m_typingClearTimer.stop();
            }
        }
        else if (msgType == "talq.client") {
            // Client-originated TalQ identification broadcast. Travels the
            // same path as typing indicators (recipient.type=room → echoed
            // back to all room participants as type="message").
            //
            // Prefer userId from the payload itself (we put it there in
            // sendTalqClientHello); fall back to the sender annotation
            // added by the spreedbackend.
            QJsonObject senderObj = messageObj["sender"].toObject();
            QString senderUid = msgData["userid"].toString();
            if (senderUid.isEmpty())
                senderUid = senderObj["userid"].toString();
            const QString senderSid = senderObj["sessionid"].toString();
            if (senderSid == m_sessionId || senderUid == m_userId) {
                // Echo of our own broadcast — ignore.
            } else if (!senderUid.isEmpty()) {
                const QString client = msgData["client"].toString();
                const QString version = msgData["version"].toString();
                const QString info = client + "/" + version;
                updatePeerClient(senderUid, info);  // bug 3 — stamps freshness + persists
                if (!senderSid.isEmpty())
                    m_sessionToUserId[senderSid] = senderUid;
            } else {
                qDebug() << "Signaling: received talq.client without userId — sender=" << senderObj;
            }
        }
    }
    else if (type == "control") {
        // Standalone signaling sends Talk's control messages (moderator
        // force-mute) as a top-level {type:"control", control:{sender, data}},
        // NOT inside a "message" (spreed signaling.js sendCallMessage /
        // Standalone receive switch).
        handleControlPayload(obj["control"].toObject()["data"].toObject());
    }
    else if (type == "event") {
        QJsonObject event = obj["event"].toObject();
        QString target = event["target"].toString();
        QString eventType = event["type"].toString();
        qDebug() << "Signaling: event target=" << target << "type=" << eventType;

        // HPB broadcasts chat events as room messages with data.type=="chat".
        // The payload looks like:
        //   { target: "room", type: "message",
        //     message: { roomid: "<token>",
        //                data: { type: "chat", chat: { refresh: true, comment: {...} } } } }
        // Emit a refresh signal so MessageListModel can pull the latest state
        // (which includes the X-Chat-Last-Common-Read header). Without this
        // we only learn about read-marker advances when a new message also
        // arrives via the chat long-poll.
        if (target == "room" && eventType == "message") {
            QJsonObject msgObj = event["message"].toObject();
            QJsonObject data = msgObj["data"].toObject();
            const QString dataType = data["type"].toString();
            if (dataType == "chat") {
                QString roomToken = msgObj["roomid"].toString();
                if (!roomToken.isEmpty()) {
                    TLOG_SIG("chat refresh hint for room" << roomToken);
                    emit chatRefreshNeeded(roomToken);
                }
            } else if (dataType == "talq.client") {
                // Defense-in-depth fallback path. The real delivery channel
                // for client-originated room broadcasts is the top-level
                // type="message" branch above (same path typing indicators
                // travel). This event/room/message branch is kept in case a
                // future server variant routes such messages here instead.
                QJsonObject sender = msgObj["sender"].toObject();
                const QString senderSid = sender["sessionid"].toString();
                QString senderUid = data["userid"].toString();
                if (senderUid.isEmpty()) senderUid = sender["userid"].toString();
                if (senderUid.isEmpty()) senderUid = m_sessionToUserId.value(senderSid);
                if (senderSid != m_sessionId && senderUid != m_userId && !senderUid.isEmpty()) {
                    const QString info = data["client"].toString() + "/" + data["version"].toString();
                    updatePeerClient(senderUid, info);  // bug 3 — stamps freshness + persists
                }
            }
        }

        if (target == "room" && eventType == "join") {
            QJsonArray joins = event["join"].toArray();
            bool anyNonSelf = false;
            for (const auto &j : joins) {
                const QJsonObject jo = j.toObject();
                QString sid = jo["sessionid"].toString();
                if (sid.isEmpty()) continue;
                // #bug5 — record the join-event id mappings for EVERY entry.
                // roomsessionid is the NEXTCLOUD session id — the id space the
                // REST call/{token} participant list reports — so this is the
                // exact bridge CallManager's REST poll needs to reach a peer
                // the HPB never emitted a JOINED edge for (a peer ESTABLISHED
                // in the call before we joined/redialed). userid additionally
                // feeds the #bug4 user-keyed adoption (userIdForSession) even
                // when no participants update ever arrives. The server sends
                // these join events as the initial in-the-room list on OUR
                // join too, so the maps are warm before the first poll tick.
                const QString uid   = jo["userid"].toString();
                const QString ncSid = jo["roomsessionid"].toString();
                if (!uid.isEmpty())   m_sessionToUserId[sid] = uid;
                // The person's name comes with this event and, for somebody who is in
                // no call, with nothing else: "... is typing" showed their user id,
                // an email address for many, without it.
                const QString name = jo["user"].toObject()["displayname"].toString().trimmed();
                if (!uid.isEmpty() && !name.isEmpty()) m_participantNames[uid] = name;
                if (!ncSid.isEmpty()) m_ncSessionToHpbSid[ncSid] = sid;
                TLOG_SIG("room join sid=" << sid.left(20) << "user=" << uid
                         << "ncSid=" << ncSid.left(20));
                if (sid != m_sessionId) {
                    qDebug() << "Signaling: room peer joined:" << sid.left(20);
                    emit roomPeerJoined(sid);
                    anyNonSelf = true;
                }
            }
            // Re-announce our TalQ version so the newcomer learns about us.
            // (HPB broadcasts are one-shot — peers that joined before our
            // initial hello already cached it.)
            if (anyNonSelf)
                sendTalqClientHello();
        }

        // #bug2 -- room peer LEFT (HPB room/leave). The payload is an array of
        // session-id strings on this HPB (tolerate the object form defensively).
        // Previously this event was logged and dropped: a vanished session emits
        // no inCall>0 -> 0 transition, so participantLeftCall never fired and a
        // peer whose publisher reconnected (new session/SSRCs) left the other
        // side decoding dead SSRCs forever.
        if (target == "room" && eventType == "leave") {
            const QJsonArray leaves = event["leave"].toArray();
            for (const QJsonValue &l : leaves) {
                QString sid = l.toString();
                if (sid.isEmpty())
                    sid = l.toObject()["sessionid"].toString();
                if (sid.isEmpty() || sid == m_sessionId)
                    continue;
                qDebug() << "Signaling: room peer left:" << sid.left(20);
                m_participantCallFlags.remove(sid);
                // #bug5 — prune this session's NC→HPB mapping so a later REST
                // poll can't resolve a departed session (its user re-appears
                // under a fresh pair of ids on rejoin).
                for (auto it = m_ncSessionToHpbSid.begin(); it != m_ncSessionToHpbSid.end(); ) {
                    if (it.value() == sid) it = m_ncSessionToHpbSid.erase(it);
                    else ++it;
                }
                emit roomPeerLeft(sid);
            }
        }

        if (target == "participants") {
            QJsonObject update = event["update"].toObject();
            QJsonArray users = update["users"].toArray();
            TLOG_SIG("participants update:" << users.size() << "users in room" << update["roomid"].toString());
            if (update["roomid"].toString() == m_currentRoom)
                m_participantsUpdateSeen = true;
            // "End call for everyone" arrives as ONE update for the whole room,
            // {"roomid", "incall": 0, "all": true}, with no user list (signaling
            // API v1, "All participants incall changed"). Nobody is in that call
            // any more: the cached flags go, silently (there is no per-session
            // leave to report), so the joins of the next call are edges again.
            if (update["all"].toBool() && update["incall"].toInt(-1) == 0
                && !m_currentRoom.isEmpty()
                && update["roomid"].toString() == m_currentRoom) {
                qInfo() << "Signaling: the call in" << m_currentRoom << "was ended for everyone";
                m_participantCallFlags.clear();
                emit callEndedForEveryone(m_currentRoom);
            }
            // An update about a room we have already left (it was on its way while we moved to another one) says
            // nothing about this room. Its in-call users must not become join edges here: on 2026-12-21 the
            // person a call had just ended with, still listed in the OLD room, rang as an incoming call in the
            // room viewed next, and answering it started a real call there.
            const QString updateRoom = update["roomid"].toString();
            const bool otherRoom = !updateRoom.isEmpty() && !m_currentRoom.isEmpty() && updateRoom != m_currentRoom;
            if (otherRoom)
                TLOG_SIG("participants update for" << updateRoom << "while in" << m_currentRoom << "-- other users ignored");
            bool sawNewPeer = false;
            for (const QJsonValue &val : users) {
                QJsonObject user = val.toObject();
                int inCall = user["inCall"].toInt();
                QString sid = user["sessionId"].toString();
                if (sid.isEmpty()) continue;
                if (sid == m_sessionId) {
                    TLOG_SIG("  skip self sid=" << sid.left(20) << "inCall=" << inCall);
                    // The HPB's view of OUR call membership: the earliest proof a
                    // join committed while the POST response is still hanging.
                    emit selfCallFlagsUpdated(update["roomid"].toString(), inCall);
                    continue;
                }
                if (otherRoom) continue;

                // Cache userid → displayName for typing indicators, and
                // sessionId → userid for the TalQ peer-identification fallback
                // (so we can resolve a sender's NC userId even on servers that
                // omit userid from broadcast sender annotations).
                QString userId = user["actorId"].toString();
                QString displayName = user["displayName"].toString();
                if (!userId.isEmpty() && !displayName.isEmpty())
                    m_participantNames[userId] = displayName;
                if (!userId.isEmpty())
                    m_sessionToUserId[sid] = userId;
                // #bug5 — some servers include the Nextcloud session id here
                // too; harvest it for the REST-poll NC→HPB bridge (the room
                // join events are the primary source).
                const QString ncSid = user["nextcloudSessionId"].toString();
                if (!ncSid.isEmpty())
                    m_ncSessionToHpbSid[ncSid] = sid;
                // Some servers/participant events omit displayName (only
                // actorId). Emitting an empty name is the "incoming call
                // shows 'Call' instead of the caller" bug. Resolve from
                // the name cache (filled by the room participant list /
                // earlier events), else fall back to the userId itself —
                // anything identifiable beats a generic "Call".
                if (displayName.isEmpty() && !userId.isEmpty())
                    displayName = m_participantNames.value(userId, userId);

                if (!m_participantCallFlags.contains(sid))
                    sawNewPeer = true;
                int prevFlags = m_participantCallFlags.value(sid, 0);
                m_participantCallFlags[sid] = inCall;

                TLOG_SIG("  participant sid=" << sid.left(20) << "inCall=" << inCall << "prev=" << prevFlags << "name=" << displayName);

                if (prevFlags == 0 && inCall > 0) {
                    TLOG_CALL("participant JOINED call sid=" << sid.left(20) << "flags=" << inCall);
                    emit participantJoinedCall(sid, inCall, displayName);
                } else if (prevFlags > 0 && inCall == 0) {
                    TLOG_CALL("participant LEFT call sid=" << sid.left(20));
                    // The name stays: they are still in the room, and may type. Both
                    // maps are cleared when we leave it.
                    m_participantCallFlags.remove(sid);
                    emit participantLeftCall(sid);
                } else if (prevFlags != inCall && inCall > 0) {
                    TLOG_CALL("participant flags CHANGED sid=" << sid.left(20) << prevFlags << "->" << inCall);
                    emit participantFlagsChanged(sid, prevFlags, inCall);
                }
            }
            // A peer we hadn't seen in this room appeared. HPB does not
            // reliably deliver a room/join event for them, so re-announce our
            // TalQ hello here too — this is the more dependable trigger for
            // the mutual peer-identification handshake.
            if (sawNewPeer)
                sendTalqClientHello();
        }
    }
}

void SignalingClient::sendHello()
{
    QJsonObject hello;
    hello["type"] = QString("hello");

    QJsonObject helloData;
    helloData["version"] = QString("1.0");

    // Reconnect-resume: if we hold a resume id from a prior hello, ask the
    // server to RESUME that session (short hello, no auth handshake). On
    // success we stay in the room/call as if the blip never happened; on
    // rejection the "error" handler clears the id and re-calls sendHello()
    // for a full fresh handshake.
    if (!m_resumeId.isEmpty()) {
        helloData["resumeid"] = m_resumeId;
        hello["hello"] = helloData;
        m_resuming = true;
        QString rjson = QJsonDocument(hello).toJson(QJsonDocument::Compact);
        qDebug() << "Signaling: WS >> hello RESUME" << m_resumeId.left(12) + "...";
        m_ws.sendTextMessage(rjson);
        return;
    }
    m_resuming = false;

    // hello v1.0 (userid + ticket). This is a server-accepted protocol
    // version and is the path that actually connects against the
    // standalone signaling backend. A v2.0 (signed-JWT) attempt was
    // rejected by the server at runtime with {"code":"invalid_format"}
    // (the exact v2 envelope this server expects is unverified), so we
    // stay on v1.0 rather than ship a broken handshake — the rest of the
    // flow (room/MCU/offer) is identical regardless of hello version.
    QJsonObject auth;
    auth["url"] = m_api->serverUrl() + "/ocs/v2.php/apps/spreed/api/v3/signaling/backend";

    QJsonObject params;
    params["userid"] = m_userId;
    params["ticket"] = m_ticket;
    auth["params"] = params;

    helloData["auth"] = auth;
    hello["hello"] = helloData;

    QString json = QJsonDocument(hello).toJson(QJsonDocument::Compact);
    qDebug() << "Signaling: WS >> hello v1.0 (creds redacted)";
    m_ws.sendTextMessage(json);
}

void SignalingClient::sendBye()
{
    if (!m_authenticated || m_ws.state() != QAbstractSocket::ConnectedState)
        return;
    QJsonObject msg;
    msg["type"] = QString("bye");
    msg["bye"] = QJsonObject();
    m_ws.sendTextMessage(QJsonDocument(msg).toJson(QJsonDocument::Compact));
    qDebug() << "Signaling: WS >> bye";
}

void SignalingClient::joinRoom(const QString &token, bool force)
{
    // Same-room re-join guard. A redundant joinRoom for the room we are
    // ALREADY in is never harmless: the participants/active POST below mints
    // a FRESH Nextcloud session, and Nextcloud retires the old one — which is
    // the session carrying our in-call flag if a call is running. Field
    // (2026-07-03, Kalin↔a tester): clicking around the main window re-selected
    // the call's conversation, the re-join replaced the in-call session, and
    // both sides collapsed to "Reconnecting". The reconnect path is the one
    // legitimate same-room re-join (fresh hello genuinely must re-enter the
    // room) — it passes force=true.
    // Gate on m_roomJoinAcked, NOT m_currentRoom: the latter is set
    // optimistically below (before the async POST + WS ack), so keying the
    // no-op on it would latch a FAILED or still-in-flight join as "already
    // joined" — a transient REST hiccup would then leave live-push dead with
    // no retry, and a call could proceed before HPB room membership exists.
    // m_roomJoinAcked is true only once the "room" WS response actually
    // arrived (and false again after any disconnect), so this no-op fires
    // strictly when we are genuinely, confirmed-in the room.
    if (!force && token == m_currentRoom && m_authenticated && m_roomJoinAcked) {
        qInfo() << "Signaling: already in room" << token
                << "— skipping redundant re-join (keeps the in-call session alive)";
        // Waiters (CallManager's call-start flow blocks on roomJoined with a
        // 15s timeout) must still be told the room is ready — being already
        // confirmed-in it IS the success case, not silence.
        emit roomJoined();
        return;
    }

    // The join this one would duplicate is still waiting for its ack: let it finish.
    // The older guard above only skips a join once the room is ACKED; in the window
    // before that a second POST retires the session the first is about to bind (HPB
    // no_such_room) and the room is only really joined a round trip later. Callers
    // that wait on roomJoined() (CallManager::ensureSignalingRoomJoined) get it from
    // the first join's ack.
    if (talq::coalesceRoomJoin(force, token == m_currentRoom, m_authenticated, m_roomJoinAcked,
                               m_roomJoinPending.isValid() ? m_roomJoinPending.elapsed() : -1)) {
        ++m_roomJoinWaiters;
        qInfo() << "Signaling: a join of room" << token << "is already in flight ("
                << m_roomJoinPending.elapsed() << "ms) — waiting for its ack instead of"
                   " minting a second session";
        return;
    }

    // 1.0 audit — m_sessionToUserId is otherwise INSERT-ONLY for the whole client
    // life (one entry per session/reconnect, never pruned), so bound it by
    // clearing on a real ROOM SWITCH. NOT on a same-room re-join (a signaling
    // reconnect calls joinRoom for the current room) — the peer-grace
    // correlation (CallManager: "m_sessionToUserId is NOT pruned on leave")
    // must survive a reconnect, so only wipe it when the room actually changes.
    const bool roomChanged = (token != m_currentRoom);
    // The line dropped for a moment while we were in this very room: a resume brings the membership
    // back as it was, and a fresh hello joins it again. Nothing to do, and nothing to forget.
    if (!roomChanged && !m_authenticated && m_helloDue && m_roomAckedBeforeDrop
        && m_roomAckedTokenBeforeDrop == token)
        return;
    m_currentRoom = token;
    m_roomJoinAcked = false;   // a join is now in flight; not acked until WS "room"
    m_roomJoinPending.start();
    m_roomJoinWaiters = 0;
    m_roomAckedBeforeDrop = false;   // a resume must not restore an ack this join supersedes
    m_roomAckedTokenBeforeDrop.clear();

    // Clear state from previous room
    if (!m_typingUser.isEmpty()) {
        m_typingUser.clear();
        emit typingUserChanged();
        m_typingClearTimer.stop();
    }
    m_participantCallFlags.clear();
    m_participantsUpdateSeen = false;
    m_participantNames.clear();
    if (roomChanged) {
        m_sessionToUserId.clear();
        m_ncSessionToHpbSid.clear();   // #bug5 — room-scoped, same policy
    }

    if (!m_authenticated && m_helloDue) {
        m_joinDeferred = true;
        m_joinDeferTimer.start();
        qDebug() << "Signaling: room" << token << "is joined once connected";
        return;
    }
    m_joinDeferred = false;
    m_joinDeferTimer.stop();
    ++m_joinsSent;
    m_stateRoom.clear();

    // Join as active participant — the response contains the sessionId
    // which the signaling server needs to verify room access
    QJsonObject empty;
    m_api->post("apps/spreed/api/v4/room/" + token + "/participants/active", empty,
        [this, token](bool ok, const QJsonObject &data, int status) {
            qDebug() << "Signaling: participants/active response ok=" << ok
                     << "room match=" << (m_currentRoom == token)
                     << "auth=" << m_authenticated
                     << "sessionId=" << data["sessionId"].toString().left(20);
            if (!ok && m_currentRoom == token) {
                emit roomJoinFailed(token, status);
                m_roomJoinPending.invalidate();
                // A second caller was told to wait for THIS join (joinRoom above); it
                // will never be acked, so do the retry that caller would have made —
                // once. The retry is a fresh join, so a second failure has no waiters.
                if (std::exchange(m_roomJoinWaiters, 0) > 0 && m_authenticated) {
                    qInfo() << "Signaling: the join of room" << token << "that a caller was waiting on"
                               " failed (status" << status << ") — retrying it once";
                    joinRoom(token, /*force*/true);
                    return;
                }
            }
            if (ok && m_currentRoom == token) {
                m_stateRoom = token;
                m_stateSent = 1;   // a new session is active until told otherwise
                sendRoomState();
            }
            if (!ok || m_currentRoom != token || !m_authenticated) return;

            // Extract the Nextcloud session ID from the response
            QString ncSessionId = data["sessionId"].toString();

            QJsonObject msg;
            msg["type"] = QString("room");

            QJsonObject room;
            room["roomid"] = token;
            if (!ncSessionId.isEmpty())
                room["sessionid"] = ncSessionId;
            msg["room"] = room;

            m_ws.sendTextMessage(QJsonDocument(msg).toJson(QJsonDocument::Compact));
            qDebug() << "Signaling: joining room" << token << "with session" << ncSessionId.left(20) + "...";

            // Announce our TalQ version to other room participants. Other
            // TalQ clients cache it (by userId) and display it in conversation
            // info / call dialog. The official web client ignores it.
            sendTalqClientHello();
            // Arm the 5-minute periodic re-announce so peers with stale
            // caches (e.g. they joined the room while we were on the
            // pre-upgrade build) eventually heal.
            m_talqClientReannounce.start();
        });
}

void SignalingClient::setWatchedRoom(const QString &token)
{
    m_tellsRoomState = true;
    m_watchedRoom = token;
    sendRoomState();
}

void SignalingClient::sendRoomState()
{
    if (!m_tellsRoomState || m_stateRoom.isEmpty() || m_stateRoom != m_currentRoom) return;
    const int state = m_watchedRoom == m_stateRoom ? 1 : 0;
    if (state == m_stateSent) return;
    m_stateSent = state;
    const int join = m_joinsSent;
    QJsonObject body;
    body["state"] = state;
    m_api->put("apps/spreed/api/v4/room/" + m_stateRoom + "/participants/state", body,
        [this, join, state](bool ok, const QJsonObject &, int status) {
            qInfo() << "Signaling: session state" << state << "ok=" << ok << "status" << status;
            // Of a later join, or overtaken by the next change: not this answer's business.
            if (!ok && join == m_joinsSent && m_stateSent == state) m_stateSent = -1;
        });
}

void SignalingClient::leaveRoom()
{
    if (!m_authenticated || m_ws.state() != QAbstractSocket::ConnectedState || m_currentRoom.isEmpty()) {
        qInfo() << "Signaling: leaveRoom skipped -- not connected or not in a room";
        return;
    }
    QJsonObject room;
    room["roomid"] = QString();
    QJsonObject msg;
    msg["type"] = QStringLiteral("room");
    msg["room"] = room;
    m_roomLeavePending = true;
    m_roomJoinAcked = false;   // membership is being given up
    m_roomJoinPending.invalidate();
    m_roomJoinWaiters = 0;
    m_ws.sendTextMessage(QJsonDocument(msg).toJson(QJsonDocument::Compact));
    qInfo() << "Signaling: leaving room" << m_currentRoom << "(a re-join under a fresh session follows)";
}

void SignalingClient::sendTalqClientHello()
{
    if (m_userId.isEmpty()) {
        TLOG_SIG("sendTalqClientHello skipped — no userId yet");
        return;
    }
    QJsonObject data;
    data["type"] = QStringLiteral("talq.client");
    data["client"] = QStringLiteral("TalQ");
    data["version"] = QString::fromLatin1(talq::appVersion());
    // Self-identify in the payload itself — the spreedbackend's sender
    // annotation on room-broadcasts is unreliable (sessionid only, no userid
    // on some configs), so receivers should prefer this field.
    data["userid"] = m_userId;
    qDebug() << "Signaling: announcing TalQ" << talq::appVersion() << "in room" << m_currentRoom;
    sendBroadcastMessage(data);
}

// QSettings keys treat '/' as a group separator and choke on other characters
// that can appear in federated user IDs, so the userId is percent-encoded.
QString SignalingClient::peerClientInfo(const QString &userId) const
{
    // bug 3 — only report a cached version if it was observed recently. A
    // value loaded from disk that predates the freshness window (or a legacy
    // entry with no recorded timestamp, lastSeen==0) is treated as unknown so
    // the UI shows no chip instead of a confidently-wrong stale number.
    const qint64 lastSeen = m_peerClientSeen.value(userId, 0);
    if (!talq::isPeerVersionFresh(lastSeen,
                                  QDateTime::currentMSecsSinceEpoch(),
                                  kPeerVersionFreshMs))
        return QString();
    return m_peerClientInfo.value(userId);
}

void SignalingClient::updatePeerClient(const QString &userId, const QString &info)
{
    // bug 3 — single entry point that records a peer's TalQ version with a
    // fresh timestamp and persists it. Used by the HPB broadcast handlers and
    // by CallManager's in-call data-channel observation. The timestamp is
    // always refreshed (so a re-announce of the same version keeps it fresh);
    // peerClientInfoChanged is emitted whenever the displayed string changes
    // or a previously-stale value becomes current again, so the chrome
    // repaints.
    if (userId.isEmpty() || userId == m_userId || info.isEmpty())
        return;
    const QString prev = peerClientInfo(userId);   // freshness-gated current display
    m_peerClientInfo[userId] = info;
    m_peerClientSeen[userId] = QDateTime::currentMSecsSinceEpoch();
    persistPeerClient(userId, info);
    if (prev != info) {
        qDebug() << "Signaling: peer TalQ client" << userId << "=" << info;
        emit peerClientInfoChanged(userId, info);
    }
}

// QSettings keys treat '/' as a group separator and choke on other characters
// that can appear in federated user IDs, so the userId is percent-encoded.
void SignalingClient::loadPersistedPeerClients()
{
    QSettings s;
    s.beginGroup(QStringLiteral("peerClients"));
    const QStringList keys = s.childKeys();
    for (const QString &k : keys) {
        const QString uid = QString::fromUtf8(
            QByteArray::fromPercentEncoding(k.toLatin1()));
        const QString info = s.value(k).toString();
        if (!uid.isEmpty() && !info.isEmpty())
            m_peerClientInfo[uid] = info;
    }
    s.endGroup();
    // bug 3 — parallel last-seen timestamps. Entries written by an older build
    // have no timestamp here, so they default to 0 and are treated as stale by
    // peerClientInfo() — which is exactly what prevents the long-stale 0.28.3
    // entry from being shown as current after upgrade.
    s.beginGroup(QStringLiteral("peerClientsSeen"));
    const QStringList seenKeys = s.childKeys();
    for (const QString &k : seenKeys) {
        const QString uid = QString::fromUtf8(
            QByteArray::fromPercentEncoding(k.toLatin1()));
        if (!uid.isEmpty())
            m_peerClientSeen[uid] = s.value(k).toLongLong();
    }
    s.endGroup();
    if (!m_peerClientInfo.isEmpty())
        qDebug() << "Signaling: loaded" << m_peerClientInfo.size()
                 << "persisted peer client(s)";
}

void SignalingClient::persistPeerClient(const QString &userId, const QString &info)
{
    if (userId.isEmpty()) return;
    const QString key = QString::fromLatin1(userId.toUtf8().toPercentEncoding());
    QSettings s;
    s.beginGroup(QStringLiteral("peerClients"));
    s.setValue(key, info);
    s.endGroup();
    // Persist the freshness timestamp alongside (set by updatePeerClient).
    s.beginGroup(QStringLiteral("peerClientsSeen"));
    s.setValue(key, m_peerClientSeen.value(userId, QDateTime::currentMSecsSinceEpoch()));
    s.endGroup();
}

void SignalingClient::sendStartedTyping()
{
    sendRoomMessage("startedTyping");
}

void SignalingClient::sendStoppedTyping()
{
    sendRoomMessage("stoppedTyping");
}

void SignalingClient::sendRoomMessage(const QString &msgType)
{
    if (!m_authenticated || m_currentRoom.isEmpty()) return;
    // Typing privacy. The user can turn "share my typing status" off on the
    // server, and until 0.65.3 TalQ never read that setting and broadcast
    // regardless -- so a user who had explicitly opted out was still telling
    // every room when they were typing. Defaults to sharing when the server
    // does not say, which is what TalQ did before and matches Talk's default.
    if (!m_shareTypingStatus
        && (msgType == QLatin1String("startedTyping")
            || msgType == QLatin1String("stoppedTyping")))
        return;

    QJsonObject msg;
    msg["type"] = QString("message");

    QJsonObject message;
    QJsonObject recipient;
    recipient["type"] = QString("room");
    message["recipient"] = recipient;

    QJsonObject data;
    data["type"] = msgType;
    message["data"] = data;

    msg["message"] = message;

    m_ws.sendTextMessage(QJsonDocument(msg).toJson(QJsonDocument::Compact));
}

// --- WebRTC call signaling ---

bool SignalingClient::sendSessionMessage(const QString &toSessionId, const QString &type,
                                          const QJsonObject &payload, const QString &sid,
                                          const QJsonObject &extraData, const QString &roomType)
{
    if (!m_authenticated) {
        // Never queued: a stale offer/candidate replayed into a later session would
        // be worse than a visible drop. Say so, so a call that goes quiet while
        // signaling is down does not read as "sent" in the log.
        qWarning() << "Signaling: DROPPED" << type << "to" << toSessionId.left(20)
                   << "roomType=" << roomType << "sid=" << sid.left(16)
                   << "-- not authenticated (not queued)";
        return false;
    }

    QJsonObject msg;
    msg["type"] = QString("message");

    QJsonObject message;
    QJsonObject recipient;
    recipient["type"] = QString("session");
    recipient["sessionid"] = toSessionId;
    message["recipient"] = recipient;

    QJsonObject data;
    data["type"] = type;
    data["to"] = toSessionId;
    data["sid"] = sid;
    data["roomType"] = roomType;
    data["payload"] = payload;
    // Merge extra fields (e.g. audiocodec, videocodec for Janus room creation)
    for (auto it = extraData.begin(); it != extraData.end(); ++it)
        data[it.key()] = it.value();
    message["data"] = data;

    msg["message"] = message;

    QString json = QJsonDocument(msg).toJson(QJsonDocument::Compact);
    qDebug() << "Signaling: WS >>" << type << json.left(500);
    m_ws.sendTextMessage(json);
    return true;
}

bool SignalingClient::sendOffer(const QString &toSessionId, const QString &sdp,
                                const QString &sid, const QString &nick,
                                const QString &roomType, const QString &broadcaster,
                                bool mcuCodecHints)
{
    QJsonObject payload;
    payload["type"] = QString("offer");
    payload["sdp"] = sdp;
    if (!nick.isEmpty()) payload["nick"] = nick;
    // Codec preferences passed to the signaling server (offer-codecs) so
    // Janus creates the room with the right codecs; without them Janus
    // sets codec 'none' and rejects media. The screen stream is
    // video-only (VP8) and the publisher must carry a `broadcaster`
    // field = its own session id (upstream Peer.send), or Janus can't
    // associate the screen publisher.
    // We publish hardware **H264** (highest quality at the raised HPB
    // bitrate ceiling, near-zero CPU). Janus is an SFU (no transcode) and
    // forces ONE codec per room from this preference list intersected
    // with what the publisher offers, so the first publisher's list here
    // decides the whole room. "h264,vp8" => H264 when offered (all
    // updated TalQ clients), VP8 only as a safety fallback. By project
    // decision, non-H264 clients simply won't see video — we never
    // transcode or downgrade the conference for one stale client.
    QJsonObject extra;
    // 0.41.9 — omit codec hints for true P2P so the HPB relays the offer
    // session-to-session instead of hijacking it as a Janus MCU publish.
    if (mcuCodecHints) {
        if (roomType == "screen") {
            extra["videocodec"] = QString("h264,vp8");
            if (!broadcaster.isEmpty())
                extra["broadcaster"] = broadcaster;
        } else {
            extra["audiocodec"] = QString("opus");
            extra["videocodec"] = QString("h264,vp8");
        }
    }
    const bool sent = sendSessionMessage(toSessionId, "offer", payload, sid, extra, roomType);
    if (sent)
        qDebug() << "Signaling: sent offer to" << toSessionId.left(20)
                 << "sid=" << sid.left(10) << "roomType=" << roomType;
    return sent;
}

bool SignalingClient::sendAnswer(const QString &toSessionId, const QString &sdp,
                                  const QString &sid, const QString &nick, const QString &roomType)
{
    QJsonObject payload;
    payload["type"] = QString("answer");
    payload["sdp"] = sdp;
    if (!nick.isEmpty()) payload["nick"] = nick;
    const bool sent = sendSessionMessage(toSessionId, "answer", payload, sid, {}, roomType);
    if (sent)
        qDebug() << "Signaling: sent answer to" << toSessionId.left(20) << "sid=" << sid.left(10);
    return sent;
}

void SignalingClient::sendCandidate(const QString &toSessionId, const QJsonObject &candidate,
                                     const QString &sid, const QString &roomType)
{
    QJsonObject payload;
    payload["candidate"] = candidate;
    sendSessionMessage(toSessionId, "candidate", payload, sid, {}, roomType);
}

void SignalingClient::sendEndOfCandidates(const QString &toSessionId, const QString &sid,
                                          const QString &roomType)
{
    sendSessionMessage(toSessionId, "endOfCandidates", QJsonObject(), sid, {}, roomType);
}

void SignalingClient::sendSelectStream(const QString &toSessionId, const QString &sid,
                                       int substream, int temporal, const QString &roomType)
{
    QJsonObject payload;
    payload["substream"] = substream;
    payload["temporal"]  = temporal;
    if (sendSessionMessage(toSessionId, "selectStream", payload, sid, {}, roomType))
        qDebug() << "Signaling: selectStream to" << toSessionId.left(20)
                 << "substream=" << substream << "temporal=" << temporal;
}

void SignalingClient::sendBroadcastMessage(const QJsonObject &data)
{
    if (!m_authenticated || m_currentRoom.isEmpty()) return;

    QJsonObject msg;
    msg["type"] = QString("message");

    QJsonObject message;
    QJsonObject recipient;
    recipient["type"] = QString("room");
    message["recipient"] = recipient;
    message["data"] = data;
    msg["message"] = message;

    m_ws.sendTextMessage(QJsonDocument(msg).toJson(QJsonDocument::Compact));
    qDebug() << "Signaling: sent broadcast message" << data["type"].toString();
}

void SignalingClient::sendMinimalMessage(const QString &toSessionId, const QJsonObject &data)
{
    if (!m_authenticated) {
        // e.g. the hangup hint, which only ever helps if it is sent NOW.
        qWarning() << "Signaling: DROPPED minimal message" << data["type"].toString()
                   << "to" << toSessionId.left(20) << "-- not authenticated (not queued)";
        return;
    }

    QJsonObject msg;
    msg["type"] = QString("message");

    QJsonObject message;
    QJsonObject recipient;
    recipient["type"] = QString("session");
    recipient["sessionid"] = toSessionId;
    message["recipient"] = recipient;
    message["data"] = data;
    msg["message"] = message;

    m_ws.sendTextMessage(QJsonDocument(msg).toJson(QJsonDocument::Compact));
    qDebug() << "Signaling: sent minimal message" << data["type"].toString() << "to" << toSessionId.left(20);
}

void SignalingClient::requestOffer(const QString &sessionId, const QString &roomType)
{
    if (!m_authenticated) {
        // The caller's retry tick counts this as an attempt (CallManager
        // m_requestOfferRetry), so say that it never left the machine.
        qWarning() << "Signaling: DROPPED requestOffer to" << sessionId.left(20)
                   << "type=" << roomType << "-- not authenticated (not queued)";
        return;
    }

    QJsonObject msg;
    msg["type"] = QString("message");

    QJsonObject message;
    QJsonObject recipient;
    recipient["type"] = QString("session");
    recipient["sessionid"] = sessionId;
    message["recipient"] = recipient;

    QJsonObject data;
    data["type"] = QString("requestoffer");
    data["roomType"] = roomType;
    message["data"] = data;

    msg["message"] = message;

    m_ws.sendTextMessage(QJsonDocument(msg).toJson(QJsonDocument::Compact));
    qInfo() << "Signaling: sent requestOffer to" << sessionId.left(20) << "type=" << roomType;
}

// Moderator force-mute. Without it the moderator's UI shows the mute as applied
// while this client keeps transmitting -- the worst possible split between what
// a room believes and what it hears. The payload names its target (peerId) and
// reaches the whole room -- see ForceMutePolicy.h for the wire shape.
void SignalingClient::handleControlPayload(const QJsonObject &payload)
{
    const QString peerId = payload["peerId"].toString();
    switch (talq::classifyForceMute(payload["action"].toString().toStdString(),
                                    peerId.toStdString(),
                                    m_sessionId.toStdString())) {
    case talq::ForceMuteTarget::Self:
        qInfo() << "Signaling: force-muted by a moderator";
        emit forceMuted();
        break;
    case talq::ForceMuteTarget::Other:
        emit remoteMuteChanged(peerId, QStringLiteral("audio"), true);
        break;
    case talq::ForceMuteTarget::None:
        break;
    }
}

void SignalingClient::reconnect()
{
    if (m_api->serverUrl().isEmpty()) return;
    m_helloDue = true;
    // Idle re-home (switchHpbTo): a deliberate move, not a failure, so no
    // backoff and no doubling. It cannot loop: the settings fetch this leads to
    // consumes m_rehomeUrl whatever its outcome.
    if (!m_rehomeUrl.isEmpty()) {
        m_reconnectTimer.start(kResumeReconnectMs);
        return;
    }
    // A1 — when a resume is still possible, race the socket on a short fixed
    // delay so the resume lands inside the server's grace window. Only the cold
    // path (no resume id) uses the exponential backoff, which protects a dead
    // server from a reconnect storm.
    if (!m_resumeId.isEmpty() && !m_signalingUrl.isEmpty()) {
        m_reconnectTimer.start(kResumeReconnectMs);
        return;
    }
    m_reconnectTimer.start(m_reconnectDelay);
    m_reconnectDelay = qMin(m_reconnectDelay * 2, 60000);
}

talq::SigClock SignalingClient::sigNow() const
{
    return talq::SigClock{m_monoClock.elapsed(), QDateTime::currentMSecsSinceEpoch()};
}

void SignalingClient::setCallBusy(bool busy)
{
    if (busy == m_callBusy) return;
    m_callBusy = busy;
    m_rehome.onCallBusyChanged(sigNow(), busy);
}

bool SignalingClient::applyWatchdogVerdict(talq::PongWatchdogPolicy::Verdict verdict)
{
    using V = talq::PongWatchdogPolicy::Verdict;
    switch (verdict) {
    case V::Recheck:
        m_pongDeadline.start(int(m_pongWatchdog.recheckInMs()));
        return false;
    case V::PongMissed:
        // The POP's egress died on 2026-09-16 with the TCP connection still
        // open. Abort now instead of waiting for Windows to notice (never, behind
        // a CONNECT proxy). The abort emits `disconnected` once -> onDisconnected
        // -> fast resume to the same URL (bounded by m_connectTimer) -> settings
        // fetch + probe, still offering the resume id.
        qWarning().nospace() << "Signaling: no pong from " << hpbHostOf(m_signalingUrl)
                             << " within " << talq::kSigPongTimeoutMs / 1000
                             << " s -> aborting socket (failover)";
        m_ws.abort();
        return true;
    case V::SuspendGap:
        // Not a pong miss: the machine slept (or the loop stalled past the
        // server's own 60 s read deadline). The socket is almost certainly
        // dead; reconnect instead of pinging into it. A stale resume id is
        // rejected by the server and falls back to a fresh hello + probe.
        qInfo().nospace() << "Signaling: " << m_pongWatchdog.lastGapMs() / 1000
                          << " s clock gap (system suspend or stalled event loop) -> reconnecting";
        m_ws.abort();
        return true;
    case V::None:
    case V::SendPing:
        return false;
    }
    return false;
}

talq::HpbRehomeGates SignalingClient::rehomeGates() const
{
    talq::HpbRehomeGates g;
    // Settled on signaling: authenticated on an open socket, no resume or
    // re-home in progress, and the current room (if any) acked -- a switch
    // must not cut across a join that is still in flight. A resumed session
    // has its ack restored (onTextMessage "hello"), so it is settled too.
    g.connected = m_authenticated
                  && m_ws.state() == QAbstractSocket::ConnectedState
                  && !m_resuming && !m_fastResumePending && m_rehomeUrl.isEmpty()
                  && (m_currentRoom.isEmpty() || m_roomJoinAcked);
    // A re-join clears m_participantCallFlags, so the next participants update
    // re-emits participantJoinedCall for every peer already in a call -- and an
    // Idle CallManager rings on that (onParticipantJoinedCall -> Idle branch).
    // Never re-home while anyone in the viewed room is in a call.
    for (auto it = m_participantCallFlags.constBegin(); it != m_participantCallFlags.constEnd(); ++it) {
        if (it.value() > 0) { g.roomCallActive = true; break; }
    }
    g.canChoose = m_idleRehomeEnabled && !manualHpbPin() && hpbCandidateUrls().size() > 1;
    return g;
}

void SignalingClient::maybeStartRehomeProbe()
{
    const talq::SigClock now = sigNow();
    // Cheap check first: the gates read QSettings and rebuild the candidate
    // list, so pay for them only on the tick a probe is actually due.
    if (!m_rehome.probeDue(now) || !m_rehome.startProbe(now, rehomeGates()))
        return;

    const QString fromHost = hpbHostOf(m_signalingUrl);
    probeHpbPool(hpbCandidateUrls(),
                 [this, fromHost](const QStringList &urls,
                                  const std::vector<talq::HpbProbeSample> &measured) {
        std::vector<talq::HpbProbeSample> samples = measured;
        const std::vector<std::string> hosts = hpbHostKeys(urls);
        m_rehome.observeProbe(sigNow(), hosts.data(), samples.data(), int(samples.size()));
        const talq::HpbPick pick = talq::pickHpb(samples.data(), int(samples.size()));
        talq::HpbRehomeGates g = rehomeGates();
        // The probe measured against `fromHost` as incumbent. A reconnect
        // in the meantime may have moved us; its own selection already ran.
        if (hpbHostOf(m_signalingUrl) != fromHost)
            g.connected = false;
        const auto verdict = m_rehome.onProbeResult(sigNow(), pick, g);
        const bool verify = (verdict == talq::HpbRehomePolicy::Verdict::Verify);
        const QString chosenHost = pick.index >= 0 ? hpbHostOf(urls.at(pick.index)) : QString();

        {
            auto line = qInfo().nospace();
            line << "Signaling: HPB re-home check — " << talq::hpbPickReasonText(pick.reason)
                 << " current=" << fromHost
                 << " best=" << chosenHost
                 << " incumbentRtt=" << pick.incumbentRttMs
                 << " bestChallengerRtt=" << pick.bestChallengerRttMs
                 << " anyChallengerRtt=" << pick.anyChallengerRttMs;
            if (pick.heldDownRttMs >= 0)
                line << " heldDownRtt=" << pick.heldDownRttMs;
            line << " allAnswered=" << pick.allAnswered
                 << " busy=" << m_callBusy << " roomCall=" << g.roomCallActive
                 << " -> " << (verify ? "VERIFY" : "stay");
            if (!verify)
                line << " (next: " << (m_rehome.mode() == talq::HpbRehomePolicy::Mode::Recovering
                                           ? "recovering" : "settled") << ")";
        }
        if (!verify)
            return;

        const QString targetUrl = hpbBaseUrl(urls.at(pick.index));
        const int targetRtt = samples[size_t(pick.index)].minRttMs;
        verifyHpbSignaling(targetUrl, [this, fromHost, targetUrl, targetRtt](bool ok, const QString &why) {
            const QString targetHost = hpbHostOf(targetUrl);
            if (!ok) {
                talq::HpbRehomeGates g2 = rehomeGates();
                if (hpbHostOf(m_signalingUrl) != fromHost)
                    g2.connected = false;
                m_rehome.observeConnectFailure(sigNow(), targetHost.toStdString());
                m_rehome.onVerifyResult(sigNow(), false, g2);
                qInfo().nospace() << "Signaling: HPB re-home verify — " << targetHost
                                  << ": FAILED, held down (" << why << ")"
                                  << " busy=" << m_callBusy << " roomCall=" << g2.roomCallActive
                                  << " -> stay";
                return;
            }
            // The target's signaling answers. The new connection also needs a
            // fresh ticket from Nextcloud, and the switch ends this session
            // (bye), so fetch it BEFORE giving anything up: if Nextcloud cannot
            // answer right now, staying costs nothing, while switching would
            // leave an idle, healthy client with no signaling until it recovers.
            // A failure here is not the target's fault: no hold-down.
            m_api->get("apps/spreed/api/v3/signaling/settings",
                [this, fromHost, targetUrl, targetRtt, targetHost](bool restOk, const QJsonObject &data, int) {
                    talq::HpbRehomeGates g2 = rehomeGates();
                    if (hpbHostOf(m_signalingUrl) != fromHost)
                        g2.connected = false;
                    const bool ready = restOk && !data.isEmpty();
                    const auto v = m_rehome.onVerifyResult(sigNow(), ready, g2);
                    const bool moving = (v == talq::HpbRehomePolicy::Verdict::Switch);
                    qInfo().nospace() << "Signaling: HPB re-home verify — " << targetHost << ": signaling answered, "
                                      << (ready ? "settings fetched" : "settings fetch FAILED (Nextcloud)")
                                      << " busy=" << m_callBusy << " roomCall=" << g2.roomCallActive
                                      << " -> " << (moving ? "SWITCH" : "stay");
                    if (moving)
                        switchHpbTo(targetUrl, targetRtt, data);
                });
        });
    });
}

// Before an idle re-home gives up a working connection, prove the target's
// signaling service answers, not just its web front. TCP:443 is Caddy/Apache,
// which keeps answering while the signaling container behind it restarts or
// crash-loops. The server sends `welcome` as soon as it accepts a WebSocket
// (server/hub.go processNewClient -> sendWelcome), so one throw-away handshake
// through the same proxy decision tests the path the real connect will take.
// No hello is sent, so no session is created; the socket is closed at once
// (the server would drop it after its 2 s hello timeout anyway).
void SignalingClient::verifyHpbSignaling(const QString &baseUrl, HpbVerifyDone done)
{
    const QUrl url(hpbSocketUrl(baseUrl));
    auto *ws = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
    // Not talq::watchProxyAuthentication(): its handlers capture the socket by
    // reference with no context object, which this short-lived socket would
    // leave dangling. A proxy that challenges fails the check -> we stay.
    talq::applyWebSocketProxy(*ws, url);

    auto finished = std::make_shared<bool>(false);
    auto finish = [ws, finished, done = std::move(done)](bool ok, const QString &why) {
        if (*finished) return;
        *finished = true;
        QObject::disconnect(ws, nullptr, nullptr, nullptr);
        // Close with a close frame (the server logs no abnormal closure) and
        // delete once closed, or after 2 s whatever happens.
        QObject::connect(ws, &QWebSocket::disconnected, ws, &QObject::deleteLater);
        QTimer::singleShot(2000, ws, &QObject::deleteLater);
        if (ws->state() == QAbstractSocket::ConnectedState) ws->close();
        else ws->abort();
        done(ok, why);
    };
    connect(ws, &QWebSocket::textMessageReceived, this, [finish](const QString &msg) {
        const QString type = QJsonDocument::fromJson(msg.toUtf8()).object()
                                 .value(QStringLiteral("type")).toString();
        finish(type == QLatin1String("welcome"),
               QStringLiteral("first message was \"%1\", not welcome").arg(type));
    });
    connect(ws, &QWebSocket::disconnected, this, [finish, ws]() {
        finish(false, QStringLiteral("closed before welcome: ") + ws->errorString());
    });
    connect(ws, &QWebSocket::errorOccurred, this, [finish, ws](QAbstractSocket::SocketError) {
        finish(false, ws->errorString());
    });
    QTimer::singleShot(int(talq::kHpbVerifyTimeoutMs), ws, [finish]() {
        finish(false, QStringLiteral("no welcome within %1 s").arg(talq::kHpbVerifyTimeoutMs / 1000));
    });
    ws->open(url);
}

// Graceful idle move to a nearer, verified HPB, through the normal reconnect
// path: bye (the server closes the session at once, so the room sees a clean
// leave, not a 30 s ghost), close, then reconnect() -> start() -> fetchSettings()
// connects to m_rehomeUrl with the ticket in `settings` (fetched just before
// this call) -> fresh hello -> joinRoom(force)
// re-enters the current room (same token, so the peer maps survive) ->
// sessionReset, which CallManager ignores unless Connecting/Active/Reconnecting
// (and the policy only allowed this while no call of ours was busy). If that
// connect fails before hello, onDisconnected() returns to m_rehomeReturnUrl.
void SignalingClient::switchHpbTo(const QString &url, int rttMs, const QJsonObject &settings)
{
    const QString base = hpbBaseUrl(url);
    qInfo().nospace() << "Signaling: HPB re-home — leaving " << hpbHostOf(m_signalingUrl)
                      << " (ping rtt " << m_signalingRttMs << " ms) for " << hpbHostOf(base)
                      << " (probe rtt " << rttMs << " ms)";
    m_rehomeReturnUrl = m_signalingUrl;
    m_rehomeUrl = base;
    m_rehomeSettings = settings;
    m_signalingRttMs = rttMs;
    sendBye();
    m_resumeId.clear();          // bye ended the session; a resume could only be rejected
    m_resuming = false;
    m_fastResumePending = false;
    m_resumeViaSettings = false;
    m_ws.close();                // -> disconnected -> onDisconnected -> reconnect()
}
