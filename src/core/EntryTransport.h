#pragma once

// EntryTransport -- the transport half of "one account, several ways in" (#185).
// Spec: docs/superpowers/specs/2026-12-07-server-entry-failover-design.md, 5.1, 5.6
// and 5.8 (U1, U3, U4). The rules themselves are in EntryPointPolicy.h.
//
// The account's server URL stays canonical everywhere: keys, caches, credentials,
// the HPB hello, links for people. Requests are built against it as always, and ONE
// hook, in the QNetworkAccessManager every Nextcloud request goes through
// (ApiClient's), swaps the origin of a request aimed at the canonical origin for
// the active entry's, just before it leaves. Path, query, headers and body stay.
// Doing it here, and not by making the server URL the active one, keeps every key
// built from the server URL from silently forking on a switch.
//
// With home alone (no doors) every hook below returns at its first line: requests,
// cookies and redirects are exactly what they were before.

#include "core/EntryPointPolicy.h"

#include <QList>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QString>
#include <QUrl>

#include <functional>

namespace talq::entry {

// What ApiClient shares with its manager and its cookie jar. ApiClient owns it and
// declares it before the manager, so it outlives both.
struct Route {
    QList<QUrl> entries;    // [0] = home (the canonical server), then the doors; empty = home alone
    int active = 0;         // where requests aimed at the canonical origin go
    bool authHold = false;  // a door's 401 is not confirmed yet (D10): authenticated requests wait
    bool hasDoors() const { return entries.size() > 1; }
};

// ---- request attributes (the QNetworkRequest::User range)

// Send to this entry (int, 0 = home) and never to the active one: a health check or
// the door-401 probe has to reach the entry it is asking about.
inline constexpr QNetworkRequest::Attribute kPinEntryAttribute =
    static_cast<QNetworkRequest::Attribute>(QNetworkRequest::User + 185);
// The sender reads this reply itself (a /status.php check, the door-401 probe). The
// generic reading of replies skips it, so one answer is never judged twice.
inline constexpr QNetworkRequest::Attribute kOwnReadingAttribute =
    static_cast<QNetworkRequest::Attribute>(QNetworkRequest::User + 186);
// The one authenticated request that may leave while a door's 401 is unconfirmed.
inline constexpr QNetworkRequest::Attribute kAuthProbeAttribute =
    static_cast<QNetworkRequest::Attribute>(QNetworkRequest::User + 187);
// Written by the hook on the request it sends: the entry it went to (int). Read
// back with reply->request().attribute(kSentToAttribute).
inline constexpr QNetworkRequest::Attribute kSentToAttribute =
    static_cast<QNetworkRequest::Attribute>(QNetworkRequest::User + 188);
// A REPLY attribute, set only on a HeldReply: refused here, it never left the device.
inline constexpr QNetworkRequest::Attribute kHeldAttribute =
    static_cast<QNetworkRequest::Attribute>(QNetworkRequest::User + 189);
// This GET is cloud/user, the one request whose 2xx proves the password gets through
// the entry it went to (spec 5.15 rule 9): AuthManager's own and the door-401 probe.
inline constexpr QNetworkRequest::Attribute kUserCheckAttribute =
    static_cast<QNetworkRequest::Attribute>(QNetworkRequest::User + 190);
// Scheduling speech-to-text (TaskProcessing) answers 401 when the server cannot
// open the voice message's FILE for this user: the password was accepted. The
// entry layer does not read such a 401 (ApiClient::onEntryReply), so it can never
// confirm a door's 401 check, and its owner gets the real status.
inline constexpr QNetworkRequest::Attribute kFileAccess401Attribute =
    static_cast<QNetworkRequest::Attribute>(QNetworkRequest::User + 192);
// ApiClient reads this request's reply itself and follows one redirect hop through the
// active entry (spec 5.15 rule 23). Only a GET or HEAD sent to a door uses it.
inline constexpr QNetworkRequest::Attribute kFollowHereAttribute =
    static_cast<QNetworkRequest::Attribute>(QNetworkRequest::User + 191);

// A dynamic property ApiClient puts on a reply that came back 401 through a door while
// a door's 401 is being confirmed (spec 5.15 rule 8). Its owner must read it as a
// transport failure, never as "the password is refused": ownerStatusOf.
inline constexpr char kHiddenDoor401Property[] = "talqHiddenDoor401";

// The HTTP status a reply's owner acts on: the real one, except 0 (no answer) for an
// unconfirmed door 401. Then nothing signs out, pauses a sync or gives a message up
// over a door that may only have dropped the Authorization header. Without doors no
// reply carries the property, so this is exactly the HTTP status, as before.
inline int ownerStatusOf(const QNetworkReply *reply)
{
    if (!reply || reply->property(kHiddenDoor401Property).toBool())
        return 0;
    return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
}

// The entry a reply was sent to; -1 when the hook did not send it to one.
inline int sentEntryOf(const QNetworkReply *reply)
{
    return reply ? reply->request().attribute(kSentToAttribute, -1).toInt() : -1;
}

// ---- the cookie jar (5.1, 5.6)

// ONE jar keyed by the canonical URL. The manager asks it with the URL the request
// really went to, which after the hook is a door's. Mapping that back to the canonical
// origin keeps the Nextcloud session across a switch: it lives in the server's Redis,
// the server sees the canonical Host through every entry, and a cold session brings
// back the measured call-join traps (CallManager.cpp, "--cold-session").
class CookieJar : public QNetworkCookieJar
{
public:
    explicit CookieJar(const Route *route, QObject *parent = nullptr)
        : QNetworkCookieJar(parent), m_route(route) {}

    QList<QNetworkCookie> cookiesForUrl(const QUrl &url) const override
    {
        return QNetworkCookieJar::cookiesForUrl(canonical(url));
    }
    bool setCookiesFromUrl(const QList<QNetworkCookie> &cookieList, const QUrl &url) override
    {
        return QNetworkCookieJar::setCookiesFromUrl(cookieList, canonical(url));
    }

private:
    QUrl canonical(const QUrl &url) const { return m_route ? toCanonical(url, m_route->entries) : url; }

    const Route *m_route = nullptr;
};

// ---- a request refused while a door's 401 is unconfirmed (D10)

// Nextcloud counts every 401 as a failed login against the user's address (behind a
// shared NAT, against the whole office), so while a door's 401 is unconfirmed no
// authenticated request leaves except the one probe. A refused request ends like a
// network failure that never reached anyone: its owner tries again later, as after
// any outage, and the reachability count ignores it (kHeldAttribute).
class HeldReply : public QNetworkReply
{
public:
    HeldReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent)
        : QNetworkReply(parent)
    {
        setOperation(op);
        setRequest(request);
        setUrl(request.url());
        setAttribute(kHeldAttribute, true);
        (void)QIODevice::open(QIODevice::ReadOnly);
        // From the event loop, as a real failure arrives: the caller connects to
        // finished() only after the request call has returned.
        QMetaObject::invokeMethod(this, [this]() {
            end(QNetworkReply::TemporaryNetworkFailureError,
                QStringLiteral("Not sent: a 401 through another way in to the server is being confirmed"));
        }, Qt::QueuedConnection);
    }

    void abort() override { end(QNetworkReply::OperationCanceledError, QStringLiteral("Operation canceled")); }

protected:
    qint64 readData(char *, qint64) override { return -1; }

private:
    void end(QNetworkReply::NetworkError code, const QString &why)
    {
        if (isFinished())
            return;
        setError(code, why);
        setFinished(true);
        emit errorOccurred(code);
        emit finished();
    }
};

// ---- the hook (5.1, U1, U3, U4)

class NetworkAccessManager : public QNetworkAccessManager
{
public:
    explicit NetworkAccessManager(const Route *route, QObject *parent = nullptr)
        : QNetworkAccessManager(parent), m_route(route) {}

    // Called when a reply the hook sent to an entry finishes, before any handler its
    // sender connected (those connect after the request call returns). Not for the
    // replies their sender reads itself (kOwnReadingAttribute) or a HeldReply.
    std::function<void(QNetworkReply *reply, int entry)> onEntryReply;

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &original,
                                 QIODevice *outgoingData = nullptr) override;

private:
    const Route *m_route = nullptr;
};

inline QNetworkReply *NetworkAccessManager::createRequest(Operation op, const QNetworkRequest &original,
                                                          QIODevice *outgoingData)
{
    // Home alone: exactly as before.
    if (!m_route || !m_route->hasDoors())
        return QNetworkAccessManager::createRequest(op, original, outgoingData);

    const QList<QUrl> &entries = m_route->entries;
    QNetworkRequest request(original);
    int sentTo = -1;
    const QVariant pin = original.attribute(kPinEntryAttribute);
    if (pin.isValid()) {
        const int i = pin.toInt();
        if (i >= 0 && i < entries.size() && sameOrigin(original.url(), entries.first())) {
            sentTo = i;
            request.setUrl(toActive(original.url(), entries, i));
        }
    } else {
        // U3: an address on a listed door's origin is read as the canonical one first,
        // then U1 sends it to the active entry like everything else.
        const QUrl canonical = toCanonical(original.url(), entries);
        if (sameOrigin(canonical, entries.first())) {
            sentTo = m_route->active;
            request.setUrl(toActive(canonical, entries, sentTo));
        }
    }
    // Not the server (HPB, TURN, ERP, CTI, update and brand sources): never rewritten.
    if (sentTo < 0)
        return QNetworkAccessManager::createRequest(op, original, outgoingData);

    if (m_route->authHold && request.hasRawHeader("Authorization")
        && !request.attribute(kAuthProbeAttribute).toBool())
        return new HeldReply(op, request, this);

    request.setAttribute(kSentToAttribute, sentTo);

    // U4: Qt follows a redirect inside the reply, without coming back here, to the
    // Location as written. The GETs whose reply ApiClient reads itself (its callback
    // helpers, kFollowHereAttribute) get the hop back instead, and ApiClient sends a hop
    // to home or a listed door on through the active entry (spec 5.15 rule 23). Through a door that is right only for a hop on that door's
    // own origin (a relative Location, or one naming the door). In Mode A Nextcloud
    // writes absolute Locations with the canonical host, and Qt would take that hop
    // straight to home, the address this network may not reach, and count its failure
    // against the door; a hop anywhere else could carry the password off the entry
    // list (C1). So a request to a door that did not choose a policy has every hop
    // checked, and only a GET or HEAD hop on the origin it was sent to is followed. A
    // hop of any other method (POST, PUT, DELETE, WebDAV) is not followed even there,
    // since only a GET is ever sent again (spec 5.15 rule 23). Any other hop
    // ends the reply as cancelled, which the reachability count ignores; its owner
    // sees a failed request. Sending such a hop on through the active entry would need
    // a reply object that replaces the one Qt is following and the caller holds; none
    // of the Nextcloud requests TalQ makes (OCS, WebDAV, avatars, previews without
    // mimeFallback) is known to be redirected. Doors themselves never redirect (S5).
    // Requests to home keep Qt's default, as before.
    bool verifyHops = false;
    if (sentTo > 0 && !request.attribute(QNetworkRequest::RedirectPolicyAttribute).isValid()) {
        if (request.attribute(kFollowHereAttribute).toBool()
            && (op == QNetworkAccessManager::GetOperation || op == QNetworkAccessManager::HeadOperation)) {
            request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        } else {
            request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::UserVerifiedRedirectPolicy);
            verifyHops = true;
        }
    }

    QNetworkReply *reply = QNetworkAccessManager::createRequest(op, request, outgoingData);
    if (verifyHops) {
        // The URL as sent, kept now: by the time redirected() fires, reply->url() may
        // already name the hop.
        const QUrl sentUrl = request.url();
        const bool mayFollow = op == QNetworkAccessManager::GetOperation || op == QNetworkAccessManager::HeadOperation;
        QObject::connect(reply, &QNetworkReply::redirected, reply, [reply, sentUrl, mayFollow](const QUrl &to) {
            if (mayFollow && sameOrigin(sentUrl.resolved(to), sentUrl))
                emit reply->redirectAllowed();
            else
                reply->abort();
        });
    }
    if (!request.attribute(kOwnReadingAttribute).toBool()) {
        QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, sentTo]() {
            if (onEntryReply)
                onEntryReply(reply, sentTo);
        });
    }
    return reply;
}

} // namespace talq::entry
