#include "core/org/BrandPayload.h"

#include "core/org/OrgJson.h"
#include "core/org/OrgLogin.h"
#include "core/org/OrgText.h"

#include <QChar>
#include <QDebug>

namespace talq::org {

namespace {

constexpr int kNameMax = 40;
constexpr int kWelcomeMax = 80;
constexpr int kLogoMaxSide = 1024;
constexpr int kHpbMax = 16;         // desktop-only "hpb"
constexpr int kEntriesMax = 8;      // "entries" (doors to the same server)
constexpr int kLogToMax = 4;        // "logTo" (debug-log receivers)
constexpr int kLogUserIdMax = 64;
constexpr int kMaxDepth = 4;

// The keys v1 understands; a "crit" entry outside them refuses the file.
// Deliberately WITHOUT the desktop-only keys, and without "entries": older builds
// refuse a file whose "crit" names it, so it must never be named there, and a new
// build refusing it too keeps every desktop version reading such a file alike.
bool isKnownKey(QStringView key)
{
    static const QStringView known[] = {u"v", u"id", u"issued", u"name", u"welcome",
                                        u"server", u"erp", u"accent", u"theme", u"logo"};
    for (QStringView k : known) {
        if (k == key)
            return true;
    }
    return false;
}

bool isTheme(QStringView t)
{
    return t == u"ember" || t == u"warm" || t == u"vivid" || t == u"paper" || t == u"system";
}

// [a-z0-9]{8,32}, whole string. Written as a loop: QRegularExpression's $ would
// also match before a trailing newline.
bool isBrandId(QStringView s)
{
    if (s.size() < 8 || s.size() > 32)
        return false;
    for (QChar ch : s) {
        const char16_t c = ch.unicode();
        if (!(c >= u'a' && c <= u'z') && !(c >= u'0' && c <= u'9'))
            return false;
    }
    return true;
}

// #[0-9A-Fa-f]{6}, whole string.
bool isAccent(QStringView s)
{
    if (s.size() != 7 || s.front() != u'#')
        return false;
    for (qsizetype i = 1; i < 7; ++i) {
        const char16_t c = s[i].unicode();
        if (!(c >= u'0' && c <= u'9') && !(c >= u'a' && c <= u'f') && !(c >= u'A' && c <= u'F'))
            return false;
    }
    return true;
}

// The member when it is a string.
const QString *textOf(const JsonValue &o, QStringView key)
{
    const JsonValue *m = o.member(key);
    return (m && m->isString()) ? &m->text : nullptr;
}

// A JSON number (never a string that looks like one) as a whole number.
std::optional<qint64> numberOf(const JsonValue &o, QStringView key)
{
    const JsonValue *m = o.member(key);
    if (!m || m->kind != JsonValue::Kind::Number)
        return std::nullopt;
    return parseJsonWholeNumber(m->text);
}

bool isOrgAuthority(QStringView authority)
{
    if (authority.isEmpty())
        return false;
    for (QChar ch : authority) {
        if (QStringView(u"@\\?#[]").contains(ch))
            return false;
    }
    const qsizetype colon = authority.indexOf(u':');
    const QStringView host = colon < 0 ? authority : authority.left(colon);
    if (colon >= 0 && !parseAsciiPort(authority.mid(colon + 1), true))
        return false;
    if (host.size() > 253 || !host.contains(u'.'))
        return false;
    if (host == u"localhost" || host.endsWith(u".local") || host.endsWith(u".localhost"))
        return false;
    const auto labels = host.split(u'.');
    for (QStringView label : labels) {
        if (label.isEmpty() || label.size() > 63)
            return false;
        for (QChar ch : label) {
            const char16_t c = ch.unicode();
            if (!(c >= u'a' && c <= u'z') && !(c >= u'0' && c <= u'9') && c != u'-')
                return false;
        }
        if (label.startsWith(u'-') || label.endsWith(u'-'))
            return false;
        if (label.startsWith(u"xn--"))
            return false;
    }
    // An IP literal: the last label all digits (IPv4); IPv6 needs brackets,
    // refused above.
    bool allDigits = true;
    for (QChar ch : labels.last()) {
        if (!(ch.unicode() >= u'0' && ch.unicode() <= u'9'))
            allDigits = false;
    }
    return !allDigits;
}

// Every '%' in text followed by two hex digits, as the Android app's decoding of
// a query and a fragment demands.
bool percentEscapesWellFormed(QStringView text)
{
    auto isHex = [](QChar ch) {
        const char16_t c = ch.unicode();
        return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f') || (c >= u'A' && c <= u'F');
    };
    for (qsizetype i = 0; i < text.size(); ++i) {
        if (text[i] != u'%')
            continue;
        if (i + 2 >= text.size() || !isHex(text[i + 1]) || !isHex(text[i + 2]))
            return false;
        i += 2;
    }
    return true;
}

void dropDesktopKey(const char *key, const char *why)
{
    // The key and the reason only: payload values stay out of logs.
    qWarning("org: brand payload: desktop key \"%s\" %s, ignored", key, why);
}

// As dropDesktopKey, for an optional key both apps read.
void dropSharedKey(const char *key, const char *why)
{
    qWarning("org: brand payload: key \"%s\" %s, ignored", key, why);
}

// The path of a canonicalOrgServer address: everything from the first '/' after
// the host, "" when none.
QString orgPathOf(const QString &canonical)
{
    const QString rest = canonical.mid(8);
    const qsizetype slash = rest.indexOf(u'/');
    return slash < 0 ? QString() : rest.mid(slash);
}

} // namespace

bool isLogUserId(QStringView id)
{
    if (id.isEmpty() || id.size() > kLogUserIdMax)
        return false;
    if (id.front() == u' ' || id.back() == u' ')
        return false;
    for (QChar ch : id) {
        const char16_t c = ch.unicode();
        const bool alnum = (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9');
        if (!alnum && !QStringView(u" _.@'-").contains(ch))
            return false;
    }
    return true;
}

std::optional<QString> cleanOrgText(QStringView text, int max)
{
    int count = 0;
    qsizetype i = 0;
    while (i < text.size()) {
        const QChar c = text[i];
        if (c.isHighSurrogate()) {
            if (i + 1 >= text.size())
                return std::nullopt;
            const QChar low = text[i + 1];
            if (!low.isLowSurrogate())
                return std::nullopt;
            const char32_t cp = QChar::surrogateToUcs4(c, low);
            if (cp >= 0xE0000 && cp <= 0xE007F)
                return std::nullopt;   // tag characters
            if (cp >= 0xF0000)
                return std::nullopt;   // private use planes
            i += 2;
        } else {
            if (c.isLowSurrogate())
                return std::nullopt;
            // Only BMP units get a category check, as on Android.
            switch (c.category()) {
            case QChar::Other_Control:
            case QChar::Other_Format:
            case QChar::Separator_Line:
            case QChar::Separator_Paragraph:
            case QChar::Other_PrivateUse:
            case QChar::Other_NotAssigned:
                return std::nullopt;
            default:
                break;
            }
            // Newer than Unicode 15.0 is unassigned to the Android app: refused.
            if (c.unicodeVersion() > QChar::Unicode_15_0)
                return std::nullopt;
            ++i;
        }
        ++count;
        if (count > max)
            return std::nullopt;
    }
    return text.toString();
}

QString canonicalOrgServer(const QString &text)
{
    if (!text.startsWith(u"https://"))
        return QString();
    const QStringView rest = QStringView(text).mid(8);
    const qsizetype slash = rest.indexOf(u'/');
    const QStringView authority = slash < 0 ? rest : rest.left(slash);
    const QStringView path = rest.mid(authority.size());
    if (!isOrgAuthority(authority))
        return QString();
    for (QChar ch : path) {
        const char16_t c = ch.unicode();
        const bool alnum = (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9');
        if (!alnum && !QStringView(u"-._~/%").contains(ch))
            return QString();
    }
    if (path.endsWith(u'/') || path.contains(u"//"))
        return QString();
    if (normalizeServerUrl(text) != text)
        return QString();
    return text;
}

QString orgErp(const QString &text)
{
    if (!text.startsWith(u"https://"))
        return QString();
    // The Android app trims and drops trailing slashes, then wants the text
    // unchanged.
    if (kotlinTrim(text) != text || text.endsWith(u'/'))
        return QString();
    const QStringView rest = QStringView(text).mid(8);
    const qsizetype slash = rest.indexOf(u'/');
    const QStringView authority = slash < 0 ? rest : rest.left(slash);
    if (!isOrgAuthority(authority))
        return QString();
    // Printable ASCII only after the host (stricter than the Android app), so an
    // address never carries a hidden character.
    const QStringView afterHost = rest.mid(authority.size());
    for (QChar ch : afterHost) {
        if (ch.unicode() < 0x21 || ch.unicode() > 0x7E)
            return QString();
    }
    // The Android app decodes the query and the fragment (from the first '?' or
    // '#'), so a '%' there needs two hex digits; a bad '%' in the path passes on both.
    for (qsizetype i = 0; i < afterHost.size(); ++i) {
        if (afterHost[i] == u'?' || afterHost[i] == u'#') {
            if (!percentEscapesWellFormed(afterHost.mid(i)))
                return QString();
            break;
        }
    }
    return text;
}

std::optional<std::pair<int, int>> pngSize(const QByteArray &bytes)
{
    static const char signature[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1A', '\n'};
    if (bytes.size() < 24)
        return std::nullopt;
    for (int i = 0; i < 8; ++i) {
        if (bytes.at(i) != signature[i])
            return std::nullopt;
    }
    if (bytes.mid(12, 4) != QByteArrayLiteral("IHDR"))
        return std::nullopt;
    auto be32 = [&bytes](int at) {
        const quint32 v = (quint32(quint8(bytes.at(at))) << 24) | (quint32(quint8(bytes.at(at + 1))) << 16)
            | (quint32(quint8(bytes.at(at + 2))) << 8) | quint32(quint8(bytes.at(at + 3)));
        return qint32(v);   // signed, as on Android: 0x80000000 and up are negative
    };
    const qint32 w = be32(16);
    const qint32 h = be32(20);
    if (w <= 0 || h <= 0)
        return std::nullopt;
    return std::make_pair(int(w), int(h));
}

std::optional<BrandPayload> parseBrandPayload(const QByteArray &payloadBytes)
{
    if (payloadBytes.size() != kPayloadSize)
        return std::nullopt;
    const auto text = decodeStrictUtf8(payloadBytes);
    if (!text)
        return std::nullopt;
    if (jsonDeeperThan(*text, kMaxDepth))
        return std::nullopt;
    const auto doc = parseStrictJson(*text, kMaxDepth);
    if (!doc || doc->kind != JsonValue::Kind::Object)
        return std::nullopt;
    const JsonValue &o = *doc;

    const auto v = numberOf(o, u"v");
    if (!v || *v != 1)
        return std::nullopt;
    if (const JsonValue *crit = o.member(u"crit")) {
        if (crit->kind != JsonValue::Kind::Array)
            return std::nullopt;
        for (const JsonValue &e : crit->items) {
            if (!e.isString() || !isKnownKey(e.text))
                return std::nullopt;
        }
    }

    BrandPayload p;
    const QString *id = textOf(o, u"id");
    if (!id || !isBrandId(*id))
        return std::nullopt;
    p.id = *id;

    const auto issued = numberOf(o, u"issued");
    if (!issued || *issued < 0)
        return std::nullopt;
    p.issued = *issued;

    const QString *name = textOf(o, u"name");
    const auto cleanName = name ? cleanOrgText(*name, kNameMax) : std::nullopt;
    if (!cleanName || isKotlinBlank(*cleanName))
        return std::nullopt;
    p.name = *cleanName;

    // Optional keys: absent is fine, present must be valid; a JSON null is
    // "present" and refused.
    if (const JsonValue *w = o.member(u"welcome")) {
        const auto clean = w->isString() ? cleanOrgText(w->text, kWelcomeMax) : std::nullopt;
        if (!clean)
            return std::nullopt;
        // A present "" (an empty line on the phone) stays apart from none (its
        // default sentence): an empty but non-null QString.
        p.welcome = clean->isEmpty() ? QString::fromLatin1("", 0) : *clean;
    }

    const QString *server = textOf(o, u"server");
    p.server = server ? canonicalOrgServer(*server) : QString();
    if (p.server.isEmpty())
        return std::nullopt;

    if (const JsonValue *e = o.member(u"erp")) {
        p.erp = e->isString() ? orgErp(e->text) : QString();
        if (p.erp.isEmpty())
            return std::nullopt;
    }

    const QString *accent = textOf(o, u"accent");
    if (!accent || !isAccent(*accent))
        return std::nullopt;
    p.accent = *accent;

    if (const JsonValue *t = o.member(u"theme")) {
        if (!t->isString() || !isTheme(t->text))
            return std::nullopt;
        p.theme = t->text;
    }

    const QString *logo = textOf(o, u"logo");
    const auto logoBytes = logo ? decodeStrictBase64(*logo) : std::nullopt;
    if (!logoBytes)
        return std::nullopt;
    const auto size = pngSize(*logoBytes);
    if (!size || size->first > kLogoMaxSide || size->second > kLogoMaxSide)
        return std::nullopt;
    p.logoPng = *logoBytes;

    // ---- "entries": dropped whole when invalid, never a refusal (as "hpb"), so a
    // door can never go missing from the list unnoticed and a bad list never costs
    // the rest of the brand. Every entry receives the app password, hence the
    // strict address rules.
    if (const JsonValue *en = o.member(u"entries")) {
        QStringList list;
        bool ok = en->kind == JsonValue::Kind::Array && !en->items.empty() && en->items.size() <= size_t(kEntriesMax);
        if (ok) {
            const QString serverPath = orgPathOf(p.server);
            for (const JsonValue &e : en->items) {
                const QString url = e.isString() ? canonicalOrgServer(e.text) : QString();
                // With equal paths, sameServer says "same host and port" (443 when
                // none is written), so ":443" cannot pass as another door.
                bool own = !url.isEmpty() && orgPathOf(url) == serverPath && !sameServer(url, p.server);
                for (const QString &prev : std::as_const(list))
                    own = own && !sameServer(url, prev);
                if (!own) {
                    ok = false;
                    break;
                }
                list.append(url);
            }
        }
        if (ok)
            p.entries = list;
        else
            dropSharedKey("entries", "is not a list of 1 to 8 other addresses of the server");
    }

    // ---- "logTo" and "logRoom" (#193): dropped when invalid, never a refusal, as "entries".
    // logTo all or nothing: a receiver can never go missing from the list unnoticed.
    if (const JsonValue *lt = o.member(u"logTo")) {
        QStringList list;
        bool ok = lt->kind == JsonValue::Kind::Array && !lt->items.empty() && lt->items.size() <= size_t(kLogToMax);
        if (ok) {
            for (const JsonValue &e : lt->items) {
                // Repeats compared case-sensitively, as on Android.
                if (!e.isString() || !isLogUserId(e.text) || list.contains(e.text)) {
                    ok = false;
                    break;
                }
                list.append(e.text);
            }
        }
        if (ok)
            p.logTo = list;
        else
            dropSharedKey("logTo", "is not a list of 1 to 4 user ids");
    }
    if (const JsonValue *lr = o.member(u"logRoom")) {
        const auto clean = lr->isString() ? cleanOrgText(lr->text, kNameMax) : std::nullopt;
        if (clean && !isKotlinBlank(*clean))
            p.logRoom = *clean;
        else
            dropSharedKey("logRoom", "is not a room name of at most 40 characters");
    }

    // ---- desktop-only keys: dropped when invalid, never a refusal
    if (const JsonValue *c = o.member(u"cti")) {
        p.cti = c->isString() ? orgErp(c->text) : QString();
        if (p.cti.isEmpty())
            dropDesktopKey("cti", "is not an https address an organisation may set");
    }
    if (const JsonValue *h = o.member(u"hpb")) {
        // All or nothing: a list with one bad entry is dropped whole, so a
        // signaling server can never go missing from the list unnoticed.
        QStringList list;
        bool ok = h->kind == JsonValue::Kind::Array && h->items.size() <= size_t(kHpbMax);
        if (ok) {
            for (const JsonValue &e : h->items) {
                const QString url = e.isString() ? canonicalOrgServer(e.text) : QString();
                if (url.isEmpty()) {
                    ok = false;
                    break;
                }
                list.append(url);
            }
        }
        if (ok)
            p.hpb = list;
        else
            dropDesktopKey("hpb", "is not a list of at most 16 server addresses");
    }
    if (const JsonValue *u = o.member(u"updates")) {
        p.updates = u->isString() ? orgErp(u->text) : QString();
        if (p.updates.isEmpty())
            dropDesktopKey("updates", "is not an https address an organisation may set");
    }

    p.raw = payloadBytes;
    return p;
}

} // namespace talq::org
