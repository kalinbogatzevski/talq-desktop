#include "core/org/OrgText.h"

#include <QChar>

namespace talq::org {

bool isKotlinWhitespace(char16_t c)
{
    // Unlike QChar::isSpace(): U+001C..U+001F are white space, U+0085 is not.
    // Neither are U+180E, U+200B and U+FEFF; U+00A0 is.
    if ((c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x1F))
        return true;
    switch (QChar::category(char32_t(c))) {
    case QChar::Separator_Space:
    case QChar::Separator_Line:
    case QChar::Separator_Paragraph:
        return true;
    default:
        return false;
    }
}

bool isKotlinBlank(QStringView s)
{
    for (QChar ch : s) {
        if (!isKotlinWhitespace(ch.unicode()))
            return false;
    }
    return true;
}

QString kotlinTrim(QStringView s)
{
    qsizetype begin = 0;
    qsizetype end = s.size();
    while (begin < end && isKotlinWhitespace(s[begin].unicode()))
        ++begin;
    while (end > begin && isKotlinWhitespace(s[end - 1].unicode()))
        --end;
    return s.mid(begin, end - begin).toString();
}

namespace {

// RFC 3629 well-formedness, decoded by hand: QString::fromUtf8 drops a leading
// BOM, which must be kept so the JSON reader refuses the text.
std::optional<QString> decodeWellFormedUtf8(const QByteArray &bytes)
{
    const auto *p = reinterpret_cast<const unsigned char *>(bytes.constData());
    const qsizetype n = bytes.size();
    QString out;
    out.reserve(n);
    qsizetype i = 0;
    while (i < n) {
        const unsigned c = p[i];
        if (c < 0x80) {
            out.append(QChar(char16_t(c)));
            ++i;
            continue;
        }
        int length = 0;
        char32_t cp = 0;
        char32_t lowest = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            length = 2; cp = c & 0x1F; lowest = 0x80;
        } else if (c >= 0xE0 && c <= 0xEF) {
            length = 3; cp = c & 0x0F; lowest = 0x800;
        } else if (c >= 0xF0 && c <= 0xF4) {
            length = 4; cp = c & 0x07; lowest = 0x10000;
        } else {
            return std::nullopt;   // a continuation byte first, C0/C1, F5..FF
        }
        if (n - i < length)
            return std::nullopt;   // truncated
        for (int k = 1; k < length; ++k) {
            const unsigned cc = p[i + k];
            if ((cc & 0xC0) != 0x80)
                return std::nullopt;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (cp < lowest || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return std::nullopt;   // overlong, out of range, an encoded surrogate
        if (cp >= 0x10000) {
            out.append(QChar(QChar::highSurrogate(cp)));
            out.append(QChar(QChar::lowSurrogate(cp)));
        } else {
            out.append(QChar(char16_t(cp)));
        }
        i += length;
    }
    return out;
}

bool isAsciiDigit(char16_t c) { return c >= u'0' && c <= u'9'; }

} // namespace

std::optional<QString> decodeStrictUtf8(const QByteArray &bytes)
{
    return decodeWellFormedUtf8(bytes);
}

std::optional<QByteArray> decodeStrictBase64(QStringView text)
{
    QByteArray ascii;
    ascii.reserve(text.size());
    for (QChar ch : text) {
        if (ch.unicode() > 0x7F)
            return std::nullopt;
        ascii.append(char(ch.unicode()));
    }
    auto result = QByteArray::fromBase64Encoding(
        ascii, QByteArray::Base64Encoding | QByteArray::AbortOnBase64DecodingErrors);
    if (result.decodingStatus != QByteArray::Base64DecodingStatus::Ok)
        return std::nullopt;
    // Qt accepts non-canonical forms; only the canonical one round-trips.
    if (result.decoded.toBase64(QByteArray::Base64Encoding) != ascii)
        return std::nullopt;
    return result.decoded;
}

QString lowerHex(const QByteArray &bytes)
{
    return QString::fromLatin1(bytes.toHex());
}

bool isLowerHex(QStringView s)
{
    for (QChar ch : s) {
        const char16_t c = ch.unicode();
        if (!isAsciiDigit(c) && !(c >= u'a' && c <= u'f'))
            return false;
    }
    return true;
}

std::optional<qint64> parseJsonWholeNumber(QStringView literal)
{
    qsizetype i = 0;
    if (i < literal.size() && literal[i] == u'-')
        ++i;
    if (i >= literal.size())
        return std::nullopt;
    if (literal[i] == u'0') {
        if (i + 1 != literal.size())
            return std::nullopt;   // "01", "0.5", "0e1"
    } else {
        for (qsizetype k = i; k < literal.size(); ++k) {
            if (!isAsciiDigit(literal[k].unicode()))
                return std::nullopt;   // "1.0", "1e0"
        }
    }
    bool ok = false;
    const qint64 v = literal.toLongLong(&ok, 10);
    if (!ok)
        return std::nullopt;   // out of range
    return v;
}

std::optional<int> parseAsciiPort(QStringView text, bool refuseLeadingZero)
{
    if (text.isEmpty())
        return std::nullopt;
    if (refuseLeadingZero && text.front() == u'0')
        return std::nullopt;
    int value = 0;
    for (QChar ch : text) {
        if (!isAsciiDigit(ch.unicode()))
            return std::nullopt;
        value = value * 10 + (ch.unicode() - u'0');
        if (value > 65535)
            return std::nullopt;
    }
    if (value < 1)
        return std::nullopt;
    return value;
}

} // namespace talq::org
