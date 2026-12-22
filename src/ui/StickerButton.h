#pragma once

#include <QAbstractButton>
#include <QPainter>
#include <QScrollArea>

#include "core/StickerStore.h"

// What the sticker picker and the sticker browser are drawn with.
namespace talq::stickerui {

inline const QString kAdd = QStringLiteral("+");   // the way to more sets; no set can be called that

inline QColor wash(const QPalette &pal, qreal a)
{
    QColor c = pal.color(QPalette::Highlight);
    c.setAlphaF(float(a));
    return c;
}

// A picture that can be clicked: a sticker, or a set's tab (its first sticker; an empty key is the clock of "used last",
// kAdd a plus).
class PictureButton : public QAbstractButton
{
public:
    PictureButton(const QString &key, int side, int picture, QWidget *parent) : QAbstractButton(parent), m_key(key), m_picture(picture)
    {
        setFixedSize(side, side);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFocusPolicy(Qt::TabFocus);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        p.setPen(Qt::NoPen);
        if (isChecked() || underMouse() || isDown()) {
            p.setBrush(wash(palette(), isChecked() ? 0.24 : 0.14));
            p.drawRoundedRect(rect().adjusted(1, 1, -1, -1), 10, 10);
        }
        const qreal side = isDown() ? m_picture - 4 : m_picture;
        const QRectF r((width() - side) / 2.0, (height() - side) / 2.0, side, side);
        if (m_key == kAdd) {
            p.setPen(QPen(palette().color(QPalette::WindowText), 1.7, Qt::SolidLine, Qt::RoundCap));
            const qreal arm = side * 0.27;
            p.drawLine(r.center() - QPointF(arm, 0), r.center() + QPointF(arm, 0));
            p.drawLine(r.center() - QPointF(0, arm), r.center() + QPointF(0, arm));
        } else if (m_key.isEmpty()) {
            const QRectF c = r.adjusted(4, 4, -4, -4);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(palette().color(QPalette::WindowText), 1.7, Qt::SolidLine, Qt::RoundCap));
            p.drawEllipse(c);
            p.drawLine(c.center(), c.center() - QPointF(0, c.height() * 0.3));
            p.drawLine(c.center(), c.center() + QPointF(c.width() * 0.22, 0));
        } else {
            const QPixmap pm = talq::stickers::Store::instance().pixmap(m_key, qRound(m_picture * devicePixelRatioF()));
            p.drawPixmap(r, pm, QRectF(pm.rect()));
        }
        if (hasFocus()) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(palette().color(QPalette::Highlight), 2));
            p.drawRoundedRect(QRectF(rect()).adjusted(1.5, 1.5, -1.5, -1.5), 10, 10);
        }
    }

private:
    QString m_key;
    int m_picture;
};

// Puts a new page into the area. The old one goes a moment later: the click that asked for the new page may come from it.
inline void turnPage(QScrollArea *area, QWidget *page)
{
    if (QWidget *old = area->takeWidget()) {
        old->hide();
        old->deleteLater();
    }
    area->setWidget(page);
}

} // namespace talq::stickerui
