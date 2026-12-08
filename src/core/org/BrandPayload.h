#pragma once

// The brand payload (v1, same rules as the Android app), read only after the
// signature checks out and still strictly: where Qt differs, it refuses more.

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QStringView>

#include <optional>
#include <utility>

namespace talq::org {

// Every payload is padded to this size, so a brand file's size says nothing.
inline constexpr int kPayloadSize = 163840;

struct BrandPayload {
    QString id;          // [a-z0-9]{8,32}: the storage key, never the name
    qint64 issued = 0;   // epoch seconds of issue: a version that only goes forward
    QString name;        // at most 40 code points, plain single-line text
    QString welcome;     // at most 80 code points; a null QString when none, an empty
                         // non-null one for a present "" (shown differently)
    QString server;      // the fixed Nextcloud server (canonicalOrgServer)
    QString erp;         // the ERP base for shift status (orgErp); "" when none
    QString accent;      // "#RRGGBB" exactly as written in the payload
    QString theme;       // ember | warm | vivid | paper | system (Android ids); "" when none
    QByteArray logoPng;  // a PNG of at most 1024 x 1024 (by its IHDR header only)
    // "entries" (shared with the Android app, never in "crit"): 1 to 8 other https
    // addresses of the SAME Nextcloud (doors at other POPs, #185), each passing
    // canonicalOrgServer, with the server's path, each on a host:port of its own.
    // List order is the preference among the doors. Empty when absent; an invalid
    // list is dropped whole with a qWarning naming the key, the file still applies.
    // Listed is not usable: only the doors the user has accepted are ever used
    // (talq::org::acceptedEntries, Organisation::usableEntries).
    QStringList entries;
    // Desktop-only optional keys (the Android app ignores them). Never in "crit":
    // a "crit" naming one is refused on both.
    QString cti;         // "cti": https URL of the organisation's CTI service, orgErp rules
    QStringList hpb;     // "hpb": at most 16 https signaling URLs, canonicalOrgServer rules
    QString updates;     // "updates": https URL of the update manifest, orgErp rules
    // "logTo" and "logRoom" (#193, shared with the Android app, never in "crit"): who receives
    // "Send debug log" and what its rooms are called. logTo: 1 to 4 Nextcloud user ids
    // (isLogUserId, no repeats); an invalid list is dropped whole with a qWarning naming the
    // key, the file still applies. Empty = the organisation has no receiver = no button.
    // logRoom: the room-name prefix, "name" rules; "TalQ Debug" when absent or invalid.
    QStringList logTo;
    QString logRoom = QStringLiteral("TalQ Debug");
    QByteArray raw;      // the exact payload bytes (decideReplay compares them)
};

// The payload, or nullopt when it breaks the v1 rules. An invalid desktop-only key
// is dropped with a qWarning naming the key (never its value), not refused.
std::optional<BrandPayload> parseBrandPayload(const QByteArray &payloadBytes);

// One "logTo" user id: 1 to 64 of [A-Za-z0-9 _.@'-] (ASCII letters and digits only), not
// starting or ending with a space.
bool isLogUserId(QStringView id);

// text if single-line, at most max code points, without control, format, separator,
// private-use, tag, lone surrogate or unassigned (Unicode 15.0) chars; never cleaned.
std::optional<QString> cleanOrgText(QStringView text, int max);

// text if it is https with a lower-case ASCII dotted host (no xn--, IP, localhost,
// *.local), no user, query or fragment, already as normalizeServerUrl gives; else "".
QString canonicalOrgServer(const QString &text);

// text if it is https with the same host rules, no trailing slash or white space,
// printable ASCII after the host, and '%' + two hex digits after '?' or '#'; else "".
QString orgErp(const QString &text);

// A PNG's width and height from its IHDR chunk, or nullopt when bytes is not a
// PNG or a side is not positive. Only the header is read, as on Android.
std::optional<std::pair<int, int>> pngSize(const QByteArray &bytes);

} // namespace talq::org
