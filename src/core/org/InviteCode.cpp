#include "core/org/InviteCode.h"

#include "core/org/OrgCrypto.h"
#include "core/org/OrgText.h"

#include <QRegularExpression>

namespace talq::org {

namespace {

// Upper case as the Android app does it (one-to-one, Unicode 15.0), where
// QChar::toUpper() differs; none of the differing letters is a code symbol.
char16_t upper(char16_t c)
{
    if ((c >= 0x1F80 && c <= 0x1F87) || (c >= 0x1F90 && c <= 0x1F97) || (c >= 0x1FA0 && c <= 0x1FA7))
        return char16_t(c + 8);
    if (c == 0x1FB3 || c == 0x1FC3 || c == 0x1FF3)
        return char16_t(c + 9);
    const QChar up = QChar(c).toUpper();
    if (QChar(c).unicodeVersion() > QChar::Unicode_15_0 || up.unicodeVersion() > QChar::Unicode_15_0)
        return c;
    return up.unicode();
}

// line with every unpaired surrogate as U+FFFD: one unit for one, so offsets
// into it are offsets into line.
QString withoutLoneSurrogates(const QString &line)
{
    QString out = line;
    for (qsizetype i = 0; i < out.size(); ++i) {
        const QChar c = out.at(i);
        if (c.isHighSurrogate() && i + 1 < out.size() && out.at(i + 1).isLowSurrogate()) {
            ++i;
            continue;
        }
        if (c.isSurrogate())
            out[i] = QChar(QChar::ReplacementCharacter);
    }
    return out;
}

bool isCanonical(QStringView symbols)
{
    if (symbols.size() != kCodeSymbols)
        return false;
    for (QChar c : symbols) {
        if (!isCrockfordSymbol(c))
            return false;
    }
    return true;
}

} // namespace

bool isCrockfordSymbol(QChar c)
{
    return QStringView(kCrockford).contains(c);
}

bool isCodeSeparator(QChar c)
{
    const char16_t u = c.unicode();
    return isKotlinWhitespace(u) || u == u'-' || (u >= 0x2010 && u <= 0x2015) || u == 0x2212;
}

QChar checkSymbol(const QString &symbols16)
{
    if (!isCanonical(symbols16))
        return QChar();
    const QByteArray digest = sha256(symbols16.toLatin1());
    if (digest.size() != 32)
        return QChar();
    const int first = static_cast<unsigned char>(digest.at(0));
    return QChar(kCrockford[first % 32]);
}

ParsedCode parseInviteCode(QStringView typed)
{
    // The first character in no code answers BadSymbol even while the code is
    // still short.
    QString symbols;
    symbols.reserve(kCodeSymbols + 1);
    for (QChar ch : typed) {
        if (isCodeSeparator(ch))
            continue;
        char16_t c = upper(ch.unicode());
        if (c == u'I' || c == u'L')
            c = u'1';
        else if (c == u'O')
            c = u'0';
        if (!isCrockfordSymbol(QChar(c)))
            return {CodeState::BadSymbol, {}};
        symbols.append(QChar(c));
        if (symbols.size() > kCodeSymbols + 1)
            return {CodeState::BadSymbol, {}};
    }
    if (symbols.size() < kCodeSymbols + 1)
        return {CodeState::Incomplete, {}};
    const QString body = symbols.left(kCodeSymbols);
    if (symbols.at(kCodeSymbols) != checkSymbol(body))
        return {CodeState::BadCheck, {}};
    return {CodeState::Valid, body};
}

QString formatInviteCode(const QString &symbols16)
{
    const QChar check = checkSymbol(symbols16);
    if (check.isNull())
        return QString();
    QString out;
    for (int i = 0; i < kCodeSymbols; i += 4) {
        out += symbols16.mid(i, 4);
        out += u'-';
    }
    out += check;
    return out;
}

ShapedCode shapeInviteCode(const QString &text, int caret, const QString &before)
{
    QString symbols;
    int symbolsBeforeCaret = 0;
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        if (isCodeSeparator(ch))
            continue;
        if (i < caret)
            ++symbolsBeforeCaret;
        symbols.append(QChar(upper(ch.unicode())));
    }
    QString beforeSymbols;
    for (QChar ch : before) {
        if (!isCodeSeparator(ch))
            beforeSymbols.append(QChar(upper(ch.unicode())));
    }
    const bool onlyADashWent = text.size() == before.size() - 1 && symbols == beforeSymbols;
    if (onlyADashWent && symbolsBeforeCaret > 0) {
        symbols.remove(symbolsBeforeCaret - 1, 1);
        --symbolsBeforeCaret;
    }
    QString out;
    int at = -1;
    for (qsizetype i = 0; i < symbols.size(); ++i) {
        if (i > 0 && i % 4 == 0 && i <= kCodeSymbols)
            out.append(u'-');
        if (i == symbolsBeforeCaret)
            at = int(out.size());
        out.append(symbols.at(i));
    }
    return {out, at < 0 ? int(out.size()) : at};
}

QString hideInviteCodes(const QString &line)
{
    // ASCII edges (not \b, so '_' next to a code still hides it), kept OUTSIDE the
    // caseless group: caseless, they would also match U+017F and U+212A.
    static const QRegularExpression codeLike(QStringLiteral(
        "(?<![0-9A-Za-z])(?i:[0-9a-z]{4}"
        "(?:[\\s\\x{1C}-\\x{1F}\\p{Z}\\-\\x{2010}-\\x{2015}\\x{2212}]*[0-9a-z]{4}){3}"
        "[\\s\\x{1C}-\\x{1F}\\p{Z}\\-\\x{2010}-\\x{2015}\\x{2212}]*[0-9a-z])(?![0-9A-Za-z])"));
    // QRegularExpression silently matches nothing in invalid UTF-16 (skipping the
    // check is undefined), so match a copy with lone surrogates as U+FFFD.
    const QString subject = withoutLoneSurrogates(line);
    QString out;
    qsizetype last = 0;
    auto it = codeLike.globalMatch(subject);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        out += QStringView(line).mid(last, m.capturedStart() - last);
        const QStringView found = QStringView(line).mid(m.capturedStart(), m.capturedLength());
        const CodeState state = parseInviteCode(found).state;
        if (state == CodeState::Valid || state == CodeState::BadCheck)
            out += QStringLiteral("<hidden>");
        else
            out += found;
        last = m.capturedEnd();
    }
    out += QStringView(line).mid(last);
    return out;
}

} // namespace talq::org
