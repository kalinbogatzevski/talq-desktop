#include "ui/SplashArt.h"

#include "core/Organisation.h"
#include "core/Version.h"

#include <QFont>
#include <QPainter>
#include <QRadialGradient>

#include <cmath>

namespace talq {

QPixmap splashArt(const QPixmap &logo, const QString &versionText, qreal dpr)
{
    QPixmap splashCanvas(QSize(kSplashW, kSplashH) * dpr);
    splashCanvas.setDevicePixelRatio(dpr);
    splashCanvas.fill(QColor("#121210"));
    QPainter p(&splashCanvas);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.setRenderHint(QPainter::Antialiasing);

    // The release line's own background, when it has one (one picture per
    // codename, Kalin 2026-12-11): ":/splash/<codename, lower case, spaces as
    // dashes>.jpg". It keeps its centre dark for the logo and the name.
    bool onPicture = false;
    {
        const QString slug = QString::fromLatin1(talq::codename()).toLower()
                                 .replace(QLatin1Char(' '), QLatin1Char('-'));
        const QPixmap bg(QStringLiteral(":/splash/%1.jpg").arg(slug));
        if (!bg.isNull()) {
            onPicture = true;
            p.drawPixmap(QRectF(0, 0, 380, 280), bg, QRectF(bg.rect()));
            // A light shade behind the name and the version only. The pictures keep their middle
            // calm and dark enough for white text; a wash over the whole of it made a bright
            // picture gloomy.
            QRadialGradient wash(QPointF(190, 200), 105);
            wash.setColorAt(0.0, QColor(0x08, 0x16, 0x38, 95));
            wash.setColorAt(1.0, QColor(0x08, 0x16, 0x38, 0));
            p.fillRect(QRectF(0, 0, 380, 280), wash);
        }
    }

    // Draw logo centered
    const QPixmap scaledLogo = logo.scaled(96, 96, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    p.drawPixmap((380 - scaledLogo.width()) / 2, 60, scaledLogo);

    // App name
    QFont nameFont;
    nameFont.setPixelSize(24);
    nameFont.setWeight(QFont::DemiBold);
    p.setFont(nameFont);
    p.setPen(QColor(onPicture ? "#ffffff" : "#e4e0da"));
    p.drawText(QRect(0, 170, 380, 30), Qt::AlignCenter, talq::appDisplayName());

    // Version
    QFont verFont;
    verFont.setPixelSize(12);
    p.setFont(verFont);
    p.setPen(QColor(onPicture ? "#e4e0da" : "#8a8680"));
    p.drawText(QRect(0, 200, 380, 20), Qt::AlignCenter, versionText);
    // Under the version: the moving part AnimatedSplash draws (no text).
    p.end();
    return splashCanvas;
}

bool drawSplashPair(QPainter &p, double seconds)
{
    // Read once: the codename of a build never changes, and a start-up repaints this 30 times a second.
    static const QPair<QPixmap, QPixmap> pair = [] {
        const QString slug = QString::fromLatin1(talq::codename()).toLower()
                                 .replace(QLatin1Char(' '), QLatin1Char('-'));
        return qMakePair(QPixmap(QStringLiteral(":/splash/%1-left.png").arg(slug)),
                         QPixmap(QStringLiteral(":/splash/%1-right.png").arg(slug)));
    }();
    if (pair.first.isNull() || pair.second.isNull())
        return false;
    // One goes up while the other goes down, about once a second.
    const double lift = kPairSwing * std::sin(seconds * 2.0 * 3.14159265358979 / 1.1);
    const double top = kPairTop + kPairSwing;
    const double wl = kPairH * pair.first.width() / pair.first.height();
    const double wr = kPairH * pair.second.width() / pair.second.height();
    const double x = (kSplashW - wl - kPairGap - wr) / 2.0;
    p.save();
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.drawPixmap(QRectF(x, top - lift, wl, kPairH), pair.first, QRectF(pair.first.rect()));
    p.drawPixmap(QRectF(x + wl + kPairGap, top + lift, wr, kPairH), pair.second, QRectF(pair.second.rect()));
    p.restore();
    return true;
}

} // namespace talq
