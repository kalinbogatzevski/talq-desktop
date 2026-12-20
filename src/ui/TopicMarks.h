#pragma once

#include <QColor>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>

namespace talq {

// The mark of a topic whose notifications are off: a bell with a slash through it,
// drawn on a 14x14 grid in the chip's own ink. A painted shape, not a glyph or an
// emoji: a glyph's size and baseline change with the font (an emoji would also be
// drawn in colour, by a different engine than the rest of the chip).
inline QPixmap mutedBellPixmap(const QColor &ink, int size, qreal dpr)
{
    QPixmap pm(QSize(size, size) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.scale(size / 14.0, size / 14.0);
    p.setPen(QPen(ink, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    QPainterPath bell;
    bell.moveTo(2.8, 10.2);
    bell.cubicTo(4.0, 9.2, 4.3, 8.0, 4.3, 6.4);
    bell.cubicTo(4.3, 4.5, 5.5, 3.2, 7.0, 3.2);
    bell.cubicTo(8.5, 3.2, 9.7, 4.5, 9.7, 6.4);
    bell.cubicTo(9.7, 8.0, 10.0, 9.2, 11.2, 10.2);
    bell.closeSubpath();
    p.drawPath(bell);
    p.drawArc(QRectF(5.6, 10.6, 2.8, 2.2), 180 * 16, 180 * 16);   // the clapper
    p.drawLine(QPointF(2.2, 2.0), QPointF(11.8, 12.2));            // the slash
    return pm;
}

} // namespace talq
