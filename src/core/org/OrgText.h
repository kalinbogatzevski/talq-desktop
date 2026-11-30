#pragma once

// Text primitives that read untrusted input as the Android app does, or stricter
// where Qt differs: a brand file the phone refuses must never open here.

#include <QByteArray>
#include <QString>
#include <QStringView>

#include <optional>

namespace talq::org {

// The Android app's white space: U+0009..U+000D, U+001C..U+001F and every
// Zs/Zl/Zp separator, no-break spaces included (not QChar::isSpace()).
bool isKotlinWhitespace(char16_t c);

// Empty, or white space (isKotlinWhitespace) only.
bool isKotlinBlank(QStringView s);

// White space (isKotlinWhitespace) off both ends.
QString kotlinTrim(QStringView s);

// Well-formed UTF-8 only (no overlong, surrogate, past-U+10FFFF or truncated forms).
// A leading BOM is kept as U+FEFF, so the JSON reader refuses it.
std::optional<QString> decodeStrictUtf8(const QByteArray &bytes);

// Canonical standard Base64 only: padding required, pad bits zero, no white
// space or URL alphabet (QByteArray::fromBase64 takes more).
std::optional<QByteArray> decodeStrictBase64(QStringView text);

// Lower-case hex of bytes.
QString lowerHex(const QByteArray &bytes);

// Every character in [0-9a-f].
bool isLowerHex(QStringView s);

// A JSON number literal as a whole number: -?(0|[1-9][0-9]*), in range.
// "+1", "01" and non-ASCII digits are refused (stricter than the Android app).
std::optional<qint64> parseJsonWholeNumber(QStringView literal);

// A port number in 1..65535 in ASCII digits only, no sign (stricter than the
// Android app). refuseLeadingZero: "0443" is no canonical port.
std::optional<int> parseAsciiPort(QStringView text, bool refuseLeadingZero);

} // namespace talq::org
