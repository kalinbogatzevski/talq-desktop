#pragma once

#include <QEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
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

// A sticker of the chat, large over the darkened window. A click anywhere, or a key, closes it. One of a public set that was
// not added here can bring the whole set to the person's own stickers.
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
        // Dark: the words stand on whatever the chat shows.
        p.fillRect(rect(), QColor(0, 0, 0, 215));
        auto &store = talq::stickers::Store::instance();
        const QRect at = picture();
        const int side = at.width();
        if (side <= 0) return;
        const QPixmap pm = store.pixmap(m_key, qRound(side * devicePixelRatioF()));
        if (!pm.isNull()) p.drawPixmap(QRectF(at), pm, QRectF(pm.rect()));
        const auto *s = store.find(m_key);
        QFont f = font();
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(Qt::white);
        const QRect line(24, at.bottom() + 9, width() - 48, 32);
        p.drawText(line, Qt::AlignCenter, p.fontMetrics().elidedText(s ? s->name : QString(), Qt::ElideRight, line.width()));
        if (!m_add) return;
        if (m_add->isHidden()) p.drawText(m_add->geometry().adjusted(-200, 0, 200, 0), Qt::AlignCenter, tr("Added to your stickers"));
        p.setFont(font());
        p.setPen(QColor(255, 255, 255, 205));
        const QRect under(24, line.bottom() + 1, width() - 48, 24);
        p.drawText(under, Qt::AlignCenter, p.fontMetrics().elidedText(m_from, Qt::ElideRight, under.width()));
    }
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        placeAdd();
    }
    // Between the button and the sticker, never to the window behind.
    bool focusNextPrevChild(bool) override
    {
        if (m_add && !m_add->isHidden() && !m_add->hasFocus()) m_add->setFocus(Qt::TabFocusReason);
        else setFocus(Qt::TabFocusReason);
        return true;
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
        auto &store = talq::stickers::Store::instance();
        const QString set = key.section(QLatin1Char('/'), 0, 0);
        if (store.isAdded(set)) return;
        for (const auto &s : store.sets()) {
            if (s.id != set || !s.fromCollection) continue;
            const int n = int(s.stickers.size());
            m_from = s.author.isEmpty() ? s.name : tr("%1 by %2").arg(s.name, s.author);
            m_add = new QPushButton(n == 1 ? tr("Add this sticker") : tr("Add all %1 stickers").arg(n), this);
            m_add->setProperty("variant", "primary");
            m_add->setCursor(Qt::PointingHandCursor);
            m_add->setAutoDefault(true);   // Enter, too
            connect(m_add, &QAbstractButton::clicked, this, [this, set]() {
                setFocus();
                m_add->hide();
                talq::stickers::Store::instance().addSet(set);
                update();
            });
            placeAdd();
            break;
        }
    }
    QRect picture() const
    {
        const int below = m_add ? 40 + 24 + 12 + m_add->sizeHint().height() : 40;
        const int side = qMax(0, qMin(kMost, qMin(width() - 48, height() - 56 - below)));
        return QRect((width() - side) / 2, (height() - side - below) / 2, side, side);
    }
    void placeAdd()
    {
        if (!m_add) return;
        const QSize size = m_add->sizeHint();
        const QRect at = picture();
        m_add->setGeometry(QRect(QPoint((width() - size.width()) / 2, at.top() + at.height() + 40 + 24 + 12), size));
    }
    void leave()
    {
        hide();
        if (m_before) m_before->setFocus();
        deleteLater();
    }

    static constexpr int kMost = 400;
    QString m_key;
    QPushButton *m_add = nullptr;   // hidden once it was used
    QString m_from;                 // the set, and who made it
    QPointer<QWidget> m_before;
};
