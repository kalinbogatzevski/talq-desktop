#include "core/org/OrgLogin.h"

#include "core/org/OrgText.h"

#include <optional>
#include <utility>

namespace talq::org {

namespace {

// A-Z to a-z only. A full Unicode fold could equate hosts the Android app keeps
// apart; an ASCII fold can only be stricter.
QString asciiLower(QStringView s)
{
    QString out = s.toString();
    for (QChar &ch : out) {
        if (ch.unicode() >= u'A' && ch.unicode() <= u'Z')
            ch = QChar(char16_t(ch.unicode() + (u'a' - u'A')));
    }
    return out;
}

QString substringBefore(const QString &s, QStringView delimiter)
{
    const qsizetype at = s.indexOf(delimiter);
    return at < 0 ? s : s.left(at);
}

// The lower-case host and port (443 when none is written) of an https URL;
// nullopt when not https or with a user part.
std::optional<std::pair<QString, int>> httpsAuthority(const QString &url)
{
    if (!url.startsWith(u"https://", Qt::CaseInsensitive))
        return std::nullopt;
    QString authority = substringBefore(url.mid(8), u"/");
    authority = substringBefore(authority, u"?");
    authority = substringBefore(authority, u"#");
    if (authority.isEmpty() || authority.contains(u'@') || authority.contains(u'\\'))
        return std::nullopt;
    const qsizetype colon = authority.indexOf(u':');
    const QString host = asciiLower(colon < 0 ? QStringView(authority) : QStringView(authority).left(colon));
    int port = 443;
    if (colon >= 0) {
        const auto p = parseAsciiPort(QStringView(authority).mid(colon + 1), false);
        if (!p)
            return std::nullopt;
        port = *p;
    }
    if (host.isEmpty())
        return std::nullopt;
    return std::make_pair(host, port);
}

QString pathOf(const QString &normalized)
{
    // Everything from the first '/' after "https://".
    const QString rest = normalized.mid(8);
    const qsizetype slash = rest.indexOf(u'/');
    return slash < 0 ? QString() : rest.mid(slash);
}

} // namespace

QString normalizeServerUrl(const QString &input)
{
    QString s = kotlinTrim(input);
    if (s.isEmpty())
        return s;
    if (!s.startsWith(u"http://", Qt::CaseInsensitive) && !s.startsWith(u"https://", Qt::CaseInsensitive))
        s = QStringLiteral("https://") + s;
    s = substringBefore(s, u"/index.php");
    s = substringBefore(s, u"/ocs/");
    s = substringBefore(s, u"?");
    s = substringBefore(s, u"#");
    while (s.endsWith(u'/'))
        s.chop(1);
    return s;
}

bool orgFlowAllowed(const QString &fixed, const QString &loginUrl, const QString &pollEndpoint)
{
    const auto want = httpsAuthority(fixed);
    if (!want)
        return false;
    return httpsAuthority(loginUrl) == want && httpsAuthority(pollEndpoint) == want;
}

bool sameServer(const QString &a, const QString &b)
{
    const QString na = normalizeServerUrl(a);
    const QString nb = normalizeServerUrl(b);
    const auto aa = httpsAuthority(na);
    const auto ab = httpsAuthority(nb);
    if (!aa || !ab)
        return false;
    return *aa == *ab && pathOf(na) == pathOf(nb);
}

} // namespace talq::org
