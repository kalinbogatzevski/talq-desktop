#pragma once

// Invite codes, as in the Android app: 16 Crockford base32 symbols (80 random bits,
// the whole secret: never stored or logged, no QDebug operator) and a check symbol.

#include <QChar>
#include <QString>
#include <QStringView>

namespace talq::org {

inline constexpr char16_t kCrockford[] = u"0123456789ABCDEFGHJKMNPQRSTVWXYZ";
inline constexpr int kCodeSymbols = 16;

enum class CodeState { Valid, Incomplete, BadSymbol, BadCheck };

// symbols: the 16 canonical symbols, set only when Valid. Never log it.
struct ParsedCode {
    CodeState state = CodeState::Incomplete;
    QString symbols;
};

// Reads a typed or pasted code: case, white space and dashes do not matter; I and
// L read as 1, O as 0. Any other character, or an 18th symbol, is BadSymbol.
ParsedCode parseInviteCode(QStringView typed);

// "XXXX-XXXX-XXXX-XXXX-C" with the check symbol, or "" when symbols16 is not
// 16 canonical symbols.
QString formatInviteCode(const QString &symbols16);

// CROCKFORD[sha256(symbols16)[0] mod 32], only a typo check; null when not canonical.
QChar checkSymbol(const QString &symbols16);

bool isCrockfordSymbol(QChar c);

// Separators a pasted code may carry: isKotlinWhitespace and the dashes
// U+002D, U+2010..U+2015, U+2212.
bool isCodeSeparator(QChar c);

// The code field's text and caret (UTF-16): capitals, a dash after every 4th symbol;
// backspace on a dash (before = the previous text) also deletes the symbol before it.
struct ShapedCode {
    QString text;
    int caret = 0;
};
ShapedCode shapeInviteCode(const QString &text, int caret, const QString &before = QString());

// line with each invite code (4-4-4-4-1 symbols, a wrong check symbol included)
// replaced by "<hidden>", for logs. Hides more than the Android app, never less.
QString hideInviteCodes(const QString &line);

} // namespace talq::org
