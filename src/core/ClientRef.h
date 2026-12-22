#pragma once

#include <QCoreApplication>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QString>

// The app that sent a chat message. TalQ puts "talq-desktop/<version>/<random hex>"
// (TalQ for Android: "talq-android/...") in a message's referenceId: Talk keeps up to
// 64 characters of it and hands it to every client with the message. Other apps put
// a random hex string there, or nothing, so those read as "another app".
namespace talq::clientref {

// The app's version without its build stamp ("1.0.3" of "1.0.3-1130-1544"), as main.cpp sets it.
inline QString appVersion()
{
    const QString v = QCoreApplication::applicationVersion().section(QLatin1Char('-'), 0, 0);
    return v.isEmpty() ? QStringLiteral("0.0.0") : v;
}

inline QString make(const QString &app = QStringLiteral("desktop"), const QString &version = appVersion())
{
    const QString prefix = QStringLiteral("talq-%1/%2/").arg(app, version.left(20));
    const int n = qMax(16, 64 - int(prefix.size()));
    static const char digits[] = "0123456789abcdef";
    QString out = prefix;
    out.reserve(prefix.size() + n);
    for (int i = 0; i < n; ++i)
        out += QLatin1Char(digits[QRandomGenerator::system()->bounded(16)]);
    return out.left(64);
}

// "TalQ desktop 1.0.3" / "TalQ Android 0.13.1", or empty when the message does not say.
inline QString label(const QString &referenceId)
{
    // TalQ's automatic "on another call" reply (#80).
    if (referenceId == QLatin1String("talq/busy"))
        return QStringLiteral("TalQ (automatic reply)");
    // A sticker (core/StickerStore.h): its picture takes the room of the version.
    if (referenceId.startsWith(QLatin1String("talq-st/d/"))) return QStringLiteral("TalQ desktop");
    if (referenceId.startsWith(QLatin1String("talq-st/a/"))) return QStringLiteral("TalQ Android");
    static const QRegularExpression re(
        QStringLiteral("^talq-(desktop|android)/([0-9A-Za-z.+-]{1,20})/[0-9a-f]{8,}$"));
    const QRegularExpressionMatch m = re.match(referenceId);
    if (!m.hasMatch())
        return QString();
    return (m.captured(1) == QLatin1String("android") ? QStringLiteral("TalQ Android ")
                                                       : QStringLiteral("TalQ desktop "))
        + m.captured(2);
}

} // namespace talq::clientref
