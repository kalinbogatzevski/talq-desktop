#include "painter/ChatPattern.h"

#include <QCoreApplication>
#include <QDate>
#include <QImage>
#include <QtMath>

namespace ChatPattern {

namespace {

constexpr int kTileSize = 360;  // logical pixels
constexpr int kMaxTiles = 4;

const QImage &maskFor(Kind kind)
{
    // Keep the source masks so changing the ink or display scale does not reload them.
    static const QImage masks[] = {
        QImage(QStringLiteral(":/patterns/festive.png")),
        QImage(QStringLiteral(":/patterns/doodles.png")),
        QImage(QStringLiteral(":/patterns/nature.png")),
        QImage(QStringLiteral(":/patterns/shapes.png"))
    };
    return masks[static_cast<int>(kind)];
}

QPixmap bake(Kind kind, const QColor &ink, qreal dpr)
{
    if (kind != Kind::Festive && kind != Kind::Doodles &&
        kind != Kind::Nature && kind != Kind::Shapes)
        return QPixmap();
    const QImage &mask = maskFor(kind);
    if (mask.isNull()) return QPixmap();

    const int side = qRound(kTileSize * dpr);
    if (side <= 0) return QPixmap();

    // Neighboring copies supply wrap-around pixels to every scaling filter.
    // A whole-tile margin also keeps the final crop exactly periodic at any DPR.
    const QImage source = mask.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    QImage padded(source.width() * 3, source.height() * 3,
                  QImage::Format_ARGB32_Premultiplied);
    padded.fill(Qt::transparent);
    {
        QPainter p(&padded);
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                p.drawImage(col * source.width(), row * source.height(), source);
    }

    // Each filtered reduction is at most 2x, preserving the thin source lines.
    while (padded.width() > side * 6 || padded.height() > side * 6)
        padded = padded.scaled(padded.width() / 2, padded.height() / 2,
                               Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    const QImage scaled = padded.scaled(side * 3, side * 3,
                                        Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QImage tileImage = scaled.copy(side, side, side, side);
    {
        QPainter p(&tileImage);
        p.setCompositionMode(QPainter::CompositionMode_SourceIn);
        QColor solid = ink;
        solid.setAlpha(255);
        p.fillRect(tileImage.rect(), solid);
    }

    QPixmap pix = QPixmap::fromImage(tileImage);
    pix.setDevicePixelRatio(dpr);
    return pix;
}

struct Entry {
    Kind kind;
    QRgb ink;
    qreal dpr;
    QPixmap pix;
};

// The last few tiles made. Deliberately never freed: a static QPixmap destroyed
// after the application object is a known shutdown hazard.
QList<Entry> &cache()
{
    static QList<Entry> *c = new QList<Entry>;
    return *c;
}

}  // namespace

Kind seasonalKind(int month, int day)
{
    return (month == 12 || (month == 1 && day <= 6)) ? Kind::Festive : Kind::Doodles;
}

Kind defaultKind()
{
    const QDate today = QDate::currentDate();
    return seasonalKind(today.month(), today.day());
}

QList<Kind> all()
{
    return {Kind::Festive, Kind::Doodles, Kind::Nature, Kind::Shapes, Kind::Plain};
}

QString id(Kind k)
{
    switch (k) {
    case Kind::Festive: return QStringLiteral("festive");
    case Kind::Doodles: return QStringLiteral("doodles");
    case Kind::Nature:  return QStringLiteral("nature");
    case Kind::Shapes:  return QStringLiteral("shapes");
    case Kind::Plain:   return QStringLiteral("plain");
    }
    return QStringLiteral("festive");
}

Kind fromId(const QString &s)
{
    for (Kind k : all())
        if (id(k) == s) return k;
    return defaultKind();
}

QString label(Kind k)
{
    switch (k) {
    case Kind::Festive: return QCoreApplication::translate("ChatPattern", "Festive");
    case Kind::Doodles: return QCoreApplication::translate("ChatPattern", "Doodles");
    case Kind::Nature:  return QCoreApplication::translate("ChatPattern", "Nature");
    case Kind::Shapes:  return QCoreApplication::translate("ChatPattern", "Shapes");
    case Kind::Plain:   return QCoreApplication::translate("ChatPattern", "Plain");
    }
    return QString();
}

QString description(Kind k)
{
    switch (k) {
    case Kind::Festive: return QCoreApplication::translate("ChatPattern", "Trees, gifts, snowmen, candy canes, bells, baubles, stockings, candles and snowflakes");
    case Kind::Doodles: return QCoreApplication::translate("ChatPattern", "Speech bubbles, headphones, cameras, envelopes, potted plants, hearts, light bulbs and stars");
    case Kind::Nature:  return QCoreApplication::translate("ChatPattern", "Leaves, flowers, clouds, sun, snowflakes and butterflies");
    case Kind::Shapes:  return QCoreApplication::translate("ChatPattern", "Spirals, rings, dots and squiggles");
    case Kind::Plain:   return QCoreApplication::translate("ChatPattern", "No pattern");
    }
    return QString();
}

qreal inkAlpha(bool lightTheme)
{
    return lightTheme ? 0.07 : 0.055;
}

QPixmap tile(Kind k, const QColor &ink, qreal dpr)
{
    if (k == Kind::Plain || dpr <= 0.0) return QPixmap();
    QList<Entry> &c = cache();
    for (int i = 0; i < c.size(); ++i) {
        if (c[i].kind == k && c[i].ink == ink.rgb() && qFuzzyCompare(c[i].dpr, dpr)) {
            c.move(i, c.size() - 1);          // most recently used last
            return c.last().pix;
        }
    }
    const QPixmap pix = bake(k, ink, dpr);
    if (pix.isNull()) return pix;
    c.append(Entry{k, ink.rgb(), dpr, pix});
    while (c.size() > kMaxTiles) c.removeFirst();
    return pix;
}

void paint(QPainter &p, const QSizeF &logicalSize, Kind k, const QColor &ink,
           qreal alpha, qreal dpr)
{
    const QPixmap t = tile(k, ink, dpr);
    if (t.isNull()) return;
    const qreal tw = t.width() / dpr;
    const qreal th = t.height() / dpr;
    p.save();
    p.setOpacity(p.opacity() * alpha);
    for (qreal y = 0; y < logicalSize.height(); y += th)
        for (qreal x = 0; x < logicalSize.width(); x += tw)
            p.drawPixmap(QPointF(x, y), t);
    p.restore();
}

}  // namespace ChatPattern
