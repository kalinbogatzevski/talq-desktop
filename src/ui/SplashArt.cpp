#include "ui/SplashArt.h"

#include "core/Organisation.h"
#include "core/Version.h"

#include <QFont>
#include <QPainter>
#include <QRadialGradient>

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
    {
        const QString slug = QString::fromLatin1(talq::codename()).toLower()
                                 .replace(QLatin1Char(' '), QLatin1Char('-'));
        const QPixmap bg(QStringLiteral(":/splash/%1.jpg").arg(slug));
        if (!bg.isNull()) {
            p.drawPixmap(QRectF(0, 0, 380, 280), bg, QRectF(bg.rect()));
            // A soft dark wash behind the logo and the text, whatever the
            // picture puts there: a bright part of it must not wash the name,
            // the version or "Connecting..." out.
            QRadialGradient wash(QPointF(190, 165), 175);
            wash.setColorAt(0.0, QColor(0x12, 0x12, 0x10, 200));
            wash.setColorAt(0.55, QColor(0x12, 0x12, 0x10, 150));
            wash.setColorAt(1.0, QColor(0x12, 0x12, 0x10, 0));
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
    p.setPen(QColor("#e4e0da"));
    p.drawText(QRect(0, 170, 380, 30), Qt::AlignCenter, talq::appDisplayName());

    // Version
    QFont verFont;
    verFont.setPixelSize(12);
    p.setFont(verFont);
    p.setPen(QColor("#8a8680"));
    p.drawText(QRect(0, 200, 380, 20), Qt::AlignCenter, versionText);
    // Under the version: the moving waveform AnimatedSplash draws (no text).
    p.end();
    return splashCanvas;
}

} // namespace talq
