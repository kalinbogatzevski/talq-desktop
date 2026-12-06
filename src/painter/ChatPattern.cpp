#include "painter/ChatPattern.h"
#include "painter/ChatPatternGlyphs.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QImage>
#include <QPainterPath>
#include <QPen>
#include <QSvgRenderer>
#include <QtMath>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

namespace ChatPattern {

namespace {

// ── Tile layout ──────────────────────────────────────────────────────────
// A tile is kColumns x kRows cells of kCell logical pixels, every other row
// shifted by half a cell, one drawing per cell, a little off the cell's centre,
// tilted and sized at random (the same every time: a fixed seed). Each drawing
// is also drawn one tile over on every side, so one that crosses an edge comes
// out whole on the other side and the tile repeats without a seam. Drawn
// opaque; the faintness is applied when the tile is blitted, so crossing
// strokes of one drawing do not darken where they meet.
constexpr qreal kCell = 40.0;
constexpr int kColumns = 6;
constexpr int kRows = 8;               // even, so the half-cell shift lines up across the top and bottom edge
constexpr qreal kJitter = 0.15;        // how far off its cell's centre a drawing may sit, as a share of the cell
constexpr qreal kGlyphMin = 21.0;      // logical px, side of the drawing's square
constexpr qreal kGlyphMax = 27.0;
constexpr qreal kMaxTilt = 20.0;       // degrees either way
constexpr qreal kStroke = 1.8;         // logical px, line art
constexpr int kShapeKinds = 8;
constexpr int kFestiveKinds = 12;
constexpr quint64 kSeed = 20261206;
constexpr int kMaxTiles = 4;

// A tiny deterministic generator (splitmix64): the pattern must come out the
// same on every machine and run, and std::shuffle / the standard distributions
// are not specified to.
struct Rng {
    quint64 s;
    quint32 next() {
        s += 0x9E3779B97F4A7C15ull;
        quint64 z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return quint32((z ^ (z >> 31)) >> 32);
    }
    // [0, 1)
    qreal nextReal() { return qreal(next() >> 8) / 16777216.0; }
};

// ── Line art ─────────────────────────────────────────────────────────────
// Drawn in black; the tile is tinted to the ink afterwards.

QPen linePen(qreal stroke)
{
    return QPen(Qt::black, stroke, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
}

// The Shapes pattern: plain geometric line drawings in an `s` square.
void drawShape(QPainter &p, int kind, qreal s, qreal stroke)
{
    const QPen line = linePen(stroke);
    const qreal mid = s / 2.0;
    p.setPen(line);
    p.setBrush(Qt::NoBrush);
    switch (kind) {
    case 0:
        p.drawEllipse(QPointF(mid, mid), s * 0.32, s * 0.32);
        break;
    case 1:
        p.drawLine(QPointF(s * 0.22, mid), QPointF(s * 0.78, mid));
        p.drawLine(QPointF(mid, s * 0.22), QPointF(mid, s * 0.78));
        break;
    case 2: {
        QPainterPath path;
        path.moveTo(mid, s * 0.18);
        path.lineTo(s * 0.84, s * 0.78);
        path.lineTo(s * 0.16, s * 0.78);
        path.closeSubpath();
        p.drawPath(path);
        break;
    }
    case 3: {
        QPainterPath path;
        path.moveTo(s * 0.06, mid);
        path.quadTo(s * 0.21, s * 0.24, s * 0.36, mid);
        path.quadTo(s * 0.51, s * 0.76, s * 0.66, mid);
        path.quadTo(s * 0.81, s * 0.24, s * 0.94, mid);
        p.drawPath(path);
        break;
    }
    case 4:
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::black);
        for (int k = 0; k < 3; ++k)
            p.drawEllipse(QPointF(s * (0.25 + 0.25 * k), mid), stroke * 1.4, stroke * 1.4);
        break;
    case 5:
        p.drawRoundedRect(QRectF(s * 0.22, s * 0.22, s * 0.56, s * 0.56), s * 0.12, s * 0.12);
        break;
    case 6:
        // The top half of a circle (drawArc counts 1/16 degrees, counter-clockwise).
        p.drawArc(QRectF(s * 0.16, s * 0.3, s * 0.68, s * 0.68), 180 * 16, -180 * 16);
        break;
    default: {
        QPainterPath path;
        path.moveTo(s * 0.1, s * 0.62);
        path.lineTo(s * 0.3, s * 0.38);
        path.lineTo(s * 0.5, s * 0.62);
        path.lineTo(s * 0.7, s * 0.38);
        path.lineTo(s * 0.9, s * 0.62);
        p.drawPath(path);
        break;
    }
    }
}

// Path builder in shares of the square.
struct Pb {
    QPainterPath path;
    qreal s;
    void from(qreal x, qreal y) { path.moveTo(x * s, y * s); }
    void to(qreal x, qreal y) { path.lineTo(x * s, y * s); }
    void curve(qreal x1, qreal y1, qreal x2, qreal y2, qreal x3, qreal y3)
    {
        path.cubicTo(x1 * s, y1 * s, x2 * s, y2 * s, x3 * s, y3 * s);
    }
    void close() { path.closeSubpath(); }
};

// The Festive pattern (Christmas): a tree, a bauble, a candy cane, a star, a
// snowflake, a gift, a bell, a stocking, holly, a snowman, a mitten and a
// candle, as line art in an `s` square (coordinates as shares of it).
void drawFestive(QPainter &p, int kind, qreal s, qreal stroke)
{
    const QPen line = linePen(stroke);
    auto pt = [s](qreal x, qreal y) { return QPointF(x * s, y * s); };
    auto stroked = [&](const Pb &b) {
        p.setPen(line);
        p.setBrush(Qt::NoBrush);
        p.drawPath(b.path);
    };
    auto ring = [&](qreal x, qreal y, qreal r) {
        p.setPen(line);
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(pt(x, y), r * s, r * s);
    };
    auto dot = [&](qreal x, qreal y, qreal r) {
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::black);
        p.drawEllipse(pt(x, y), r * s, r * s);
    };
    auto bar = [&](qreal x1, qreal y1, qreal x2, qreal y2) {
        p.setPen(line);
        p.drawLine(pt(x1, y1), pt(x2, y2));
    };
    auto box = [&](qreal x, qreal y, qreal w, qreal h) {
        p.setPen(line);
        p.setBrush(Qt::NoBrush);
        p.drawRect(QRectF(pt(x, y), QSizeF(w * s, h * s)));
    };

    switch (kind) {
    // Tree: three tiers and a trunk.
    case 0: {
        Pb t{{}, s};
        t.from(0.5, 0.06); t.to(0.29, 0.36); t.to(0.39, 0.36); t.to(0.21, 0.6); t.to(0.33, 0.6);
        t.to(0.15, 0.84); t.to(0.85, 0.84); t.to(0.67, 0.6); t.to(0.79, 0.6); t.to(0.61, 0.36);
        t.to(0.71, 0.36); t.close();
        stroked(t);
        Pb trunk{{}, s};
        trunk.from(0.44, 0.84); trunk.to(0.44, 0.95); trunk.to(0.56, 0.95); trunk.to(0.56, 0.84);
        stroked(trunk);
        break;
    }
    // Bauble: the ball, its cap and loop, a zigzag band.
    case 1: {
        ring(0.5, 0.6, 0.3);
        Pb cap{{}, s};
        cap.from(0.42, 0.31); cap.to(0.42, 0.22); cap.to(0.58, 0.22); cap.to(0.58, 0.31);
        stroked(cap);
        ring(0.5, 0.15, 0.06);
        Pb zig{{}, s};
        zig.from(0.22, 0.6); zig.to(0.33, 0.52); zig.to(0.44, 0.6); zig.to(0.56, 0.52); zig.to(0.67, 0.6); zig.to(0.78, 0.52);
        stroked(zig);
        break;
    }
    // Candy cane: its outline with the hook, and stripes across. Qt counts arc
    // angles counter-clockwise, the opposite of the drawing's own source.
    case 2: {
        Pb c{{}, s};
        c.from(0.54, 0.94); c.to(0.54, 0.32);
        c.path.arcTo(QRectF(pt(0.3, 0.2), pt(0.54, 0.44)), 0, 180);
        c.to(0.3, 0.42); c.to(0.18, 0.42); c.to(0.18, 0.32);
        c.path.arcTo(QRectF(pt(0.18, 0.08), pt(0.66, 0.56)), 180, -180);
        c.to(0.66, 0.94); c.close();
        stroked(c);
        for (qreal y : {0.52, 0.66, 0.8})
            bar(0.54, y + 0.05, 0.66, y - 0.05);
        bar(0.27, 0.14, 0.34, 0.24);
        bar(0.57, 0.13, 0.5, 0.23);
        break;
    }
    // Star: five points.
    case 3: {
        Pb st{{}, s};
        for (int i = 0; i < 10; ++i) {
            const qreal r = (i % 2 == 0) ? 0.44 : 0.19;
            const qreal a = -M_PI / 2 + i * M_PI / 5;
            const qreal x = 0.5 + r * std::cos(a);
            const qreal y = 0.54 + r * std::sin(a);
            if (i == 0) st.from(x, y); else st.to(x, y);
        }
        st.close();
        stroked(st);
        break;
    }
    // Snowflake: six arms, each with a V near its end.
    case 4:
        for (int i = 0; i < 6; ++i) {
            const qreal a = i * M_PI / 3;
            const qreal cx = std::cos(a), cy = std::sin(a);
            bar(0.5, 0.5, 0.5 + 0.42 * cx, 0.5 + 0.42 * cy);
            for (qreal turn : {-0.7, 0.7}) {
                const qreal b = a + turn;
                const qreal bx = 0.5 + 0.26 * cx;
                const qreal by = 0.5 + 0.26 * cy;
                bar(bx, by, bx + 0.13 * std::cos(b), by + 0.13 * std::sin(b));
            }
        }
        break;
    // Gift: box, lid, ribbon, bow.
    case 5: {
        box(0.18, 0.44, 0.64, 0.46);
        box(0.13, 0.32, 0.74, 0.12);
        bar(0.5, 0.32, 0.5, 0.9);
        Pb l{{}, s};
        l.from(0.5, 0.32); l.curve(0.3, 0.06, 0.14, 0.26, 0.5, 0.32);
        stroked(l);
        Pb r{{}, s};
        r.from(0.5, 0.32); r.curve(0.7, 0.06, 0.86, 0.26, 0.5, 0.32);
        stroked(r);
        break;
    }
    // Bell: the body, its clapper and hanger.
    case 6: {
        Pb b{{}, s};
        b.from(0.18, 0.76); b.curve(0.3, 0.68, 0.27, 0.5, 0.3, 0.4);
        b.curve(0.34, 0.18, 0.66, 0.18, 0.7, 0.4);
        b.curve(0.73, 0.5, 0.7, 0.68, 0.82, 0.76); b.close();
        stroked(b);
        dot(0.5, 0.84, 0.06);
        ring(0.5, 0.15, 0.05);
        break;
    }
    // Stocking: the sock and its cuff.
    case 7: {
        Pb k{{}, s};
        k.from(0.38, 0.1); k.to(0.68, 0.1); k.to(0.68, 0.56);
        k.curve(0.68, 0.7, 0.6, 0.8, 0.48, 0.86);
        k.curve(0.34, 0.93, 0.16, 0.92, 0.15, 0.79);
        k.curve(0.14, 0.68, 0.28, 0.63, 0.38, 0.56); k.close();
        stroked(k);
        bar(0.38, 0.24, 0.68, 0.24);
        break;
    }
    // Holly: two leaves and three berries.
    case 8: {
        Pb l{{}, s};
        l.from(0.5, 0.5); l.curve(0.36, 0.22, 0.14, 0.2, 0.06, 0.34); l.curve(0.2, 0.4, 0.28, 0.6, 0.5, 0.5);
        stroked(l);
        Pb r{{}, s};
        r.from(0.5, 0.5); r.curve(0.64, 0.22, 0.86, 0.2, 0.94, 0.34); r.curve(0.8, 0.4, 0.72, 0.6, 0.5, 0.5);
        stroked(r);
        dot(0.41, 0.62, 0.075);
        dot(0.59, 0.62, 0.075);
        dot(0.5, 0.76, 0.075);
        break;
    }
    // Snowman: two balls, a hat, buttons.
    case 9: {
        ring(0.5, 0.71, 0.21);
        ring(0.5, 0.37, 0.13);
        bar(0.33, 0.24, 0.67, 0.24);
        Pb h{{}, s};
        h.from(0.4, 0.24); h.to(0.4, 0.08); h.to(0.6, 0.08); h.to(0.6, 0.24);
        stroked(h);
        dot(0.5, 0.63, 0.03);
        dot(0.5, 0.75, 0.03);
        break;
    }
    // Mitten: the hand, the thumb, the cuff.
    case 10: {
        Pb m{{}, s};
        m.from(0.32, 0.9); m.to(0.32, 0.4); m.curve(0.32, 0.12, 0.74, 0.12, 0.74, 0.4);
        m.to(0.74, 0.9); m.close();
        stroked(m);
        Pb th{{}, s};
        th.from(0.32, 0.6); th.curve(0.12, 0.58, 0.1, 0.38, 0.24, 0.32);
        stroked(th);
        bar(0.32, 0.76, 0.74, 0.76);
        break;
    }
    // Candle: the candle and its flame.
    default: {
        box(0.38, 0.42, 0.24, 0.5);
        Pb f{{}, s};
        f.from(0.5, 0.08); f.curve(0.64, 0.22, 0.62, 0.34, 0.5, 0.34); f.curve(0.38, 0.34, 0.36, 0.22, 0.5, 0.08);
        stroked(f);
        break;
    }
    }
}

// ── Material glyphs ──────────────────────────────────────────────────────

using ChatPatternGlyphs::Glyph;

std::unique_ptr<QSvgRenderer> makeRenderer(const Glyph &g)
{
    QByteArray svg("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 24 24\">");
    for (const char *part : g.parts) {
        if (!part) break;
        svg += "<path fill=\"#000000\" d=\"";
        svg += part;
        svg += "\"/>";
    }
    svg += "</svg>";
    return std::make_unique<QSvgRenderer>(svg);
}

// ── Baking ───────────────────────────────────────────────────────────────

QPixmap bake(Kind kind, const QColor &ink, qreal dpr)
{
    const bool festive = kind == Kind::Festive;
    const bool shapes = kind == Kind::Shapes;
    const Glyph *glyphs = nullptr;
    int kinds = festive ? kFestiveKinds : kShapeKinds;
    if (kind == Kind::Doodles) {
        glyphs = ChatPatternGlyphs::kDoodles;
        kinds = ChatPatternGlyphs::kDoodleCount;
    } else if (kind == Kind::Nature) {
        glyphs = ChatPatternGlyphs::kNature;
        kinds = ChatPatternGlyphs::kNatureCount;
    } else if (!festive && !shapes) {
        return QPixmap();
    }

    std::vector<std::unique_ptr<QSvgRenderer>> renderers;
    if (glyphs)
        for (int i = 0; i < kinds; ++i)
            renderers.push_back(makeRenderer(glyphs[i]));

    const qreal cell = kCell * dpr;
    const int width = qRound(cell * kColumns);
    const int height = qRound(cell * kRows);
    QImage img(width, height, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);

    Rng rng{kSeed};
    // Every kind about equally often, in a shuffled order.
    std::vector<int> order(kColumns * kRows);
    for (int i = 0; i < int(order.size()); ++i)
        order[i] = i % kinds;
    for (int i = int(order.size()) - 1; i > 0; --i)
        std::swap(order[i], order[rng.next() % quint32(i + 1)]);

    const qreal stroke = kStroke * dpr;
    {
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        for (int row = 0; row < kRows; ++row) {
            for (int col = 0; col < kColumns; ++col) {
                const qreal shift = (row % 2 == 1) ? 0.5 : 0.0;
                const qreal cx = (col + 0.5 + shift + (rng.nextReal() - 0.5) * kJitter) * cell;
                const qreal cy = (row + 0.5 + (rng.nextReal() - 0.5) * kJitter) * cell;
                const qreal side = (kGlyphMin + rng.nextReal() * (kGlyphMax - kGlyphMin)) * dpr;
                const qreal tilt = (rng.nextReal() - 0.5) * 2.0 * kMaxTilt;
                const int which = order[row * kColumns + col];
                for (int dx = -1; dx <= 1; ++dx) {
                    for (int dy = -1; dy <= 1; ++dy) {
                        p.save();
                        p.translate(cx + dx * width, cy + dy * height);
                        p.rotate(tilt);
                        p.translate(-side / 2.0, -side / 2.0);
                        if (glyphs)
                            renderers[which]->render(&p, QRectF(0, 0, side, side));
                        else if (festive)
                            drawFestive(p, which, side, stroke);
                        else
                            drawShape(p, which, side, stroke);
                        p.restore();
                    }
                }
            }
        }
        // Tint: keep the drawn coverage, swap the colour for the ink (opaque).
        p.setCompositionMode(QPainter::CompositionMode_SourceIn);
        QColor solid = ink;
        solid.setAlpha(255);
        p.fillRect(img.rect(), solid);
    }

    QPixmap pix = QPixmap::fromImage(img);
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
    case Kind::Festive: return QCoreApplication::translate("ChatPattern", "Trees, gifts, snowflakes and candy canes");
    case Kind::Doodles: return QCoreApplication::translate("ChatPattern", "Little drawings: chats, music, coffee");
    case Kind::Nature:  return QCoreApplication::translate("ChatPattern", "Leaves, flowers, sun and snow");
    case Kind::Shapes:  return QCoreApplication::translate("ChatPattern", "Rings, waves and dots");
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
