#pragma once

#include <QEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QWheelEvent>
#include <QWidget>

#include "core/StickerStore.h"

// One sticker, large, with its name: beside the picker while the mouse rests on it. It takes neither mouse nor keyboard.
class StickerPreview : public QWidget
{
public:
    explicit StickerPreview(QWidget *parent)
        : QWidget(parent, Qt::ToolTip | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint | Qt::WindowTransparentForInput)
    {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setFixedSize(kSide + 28, kSide + 62);
    }
    void setSticker(const QString &key)
    {
        m_key = key;
        update();
    }

    static constexpr int kSide = 260;

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        p.setPen(palette().color(QPalette::Mid));
        p.setBrush(palette().color(QPalette::Window));
        p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 14, 14);
        auto &store = talq::stickers::Store::instance();
        const QPixmap pm = store.pixmap(m_key, qRound(kSide * devicePixelRatioF()));
        if (!pm.isNull()) p.drawPixmap(QRectF(14, 14, kSide, kSide), pm, QRectF(pm.rect()));
        const auto *s = store.find(m_key);
        QFont f = font();
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(palette().color(QPalette::WindowText));
        const QRect at(14, kSide + 20, kSide, 32);
        p.drawText(at, Qt::AlignCenter, p.fontMetrics().elidedText(s ? s->name : QString(), Qt::ElideRight, at.width()));
    }

private:
    QString m_key;
};

// A sticker of the chat, large over the darkened window. A click anywhere, or a key, closes it.
class StickerZoom : public QWidget
{
public:
    static void open(QWidget *window, const QString &key)
    {
        if (!talq::stickers::Store::instance().find(key)) return;
        auto *zoom = new StickerZoom(window, key);
        zoom->show();
        zoom->raise();
        zoom->setFocus();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        p.fillRect(rect(), QColor(0, 0, 0, 170));
        auto &store = talq::stickers::Store::instance();
        const int side = qMin(kMost, qMin(width() - 48, height() - 96));
        if (side <= 0) return;
        const QRect at((width() - side) / 2, (height() - side - 40) / 2, side, side);
        const QPixmap pm = store.pixmap(m_key, qRound(side * devicePixelRatioF()));
        if (!pm.isNull()) p.drawPixmap(QRectF(at), pm, QRectF(pm.rect()));
        const auto *s = store.find(m_key);
        QFont f = font();
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(Qt::white);
        const QRect line(24, at.bottom() + 9, width() - 48, 32);
        p.drawText(line, Qt::AlignCenter, p.fontMetrics().elidedText(s ? s->name : QString(), Qt::ElideRight, line.width()));
    }
    void mousePressEvent(QMouseEvent *event) override { event->accept(); }
    void mouseReleaseEvent(QMouseEvent *event) override
    {
        event->accept();
        leave();
    }
    void wheelEvent(QWheelEvent *event) override { event->accept(); }
    void keyPressEvent(QKeyEvent *event) override
    {
        event->accept();
        leave();
    }
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (watched == parent() && event->type() == QEvent::Resize) setGeometry(parentWidget()->rect());
        return QWidget::eventFilter(watched, event);
    }

private:
    StickerZoom(QWidget *window, const QString &key)
        : QWidget(window), m_key(key), m_before(window->focusWidget())
    {
        setFocusPolicy(Qt::StrongFocus);
        setGeometry(window->rect());
        window->installEventFilter(this);
    }
    void leave()
    {
        hide();
        if (m_before) m_before->setFocus();
        deleteLater();
    }

    static constexpr int kMost = 400;
    QString m_key;
    QPointer<QWidget> m_before;
};
