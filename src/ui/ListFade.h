#pragma once

#include <QCoreApplication>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QPointer>
#include <QSplitter>
#include <QWidget>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace talq {

// Moving things are off for this user: TalQ's own switch, or "Animation effects" in Windows.
inline bool animationsOff(bool talqReduceMotion)
{
    if (talqReduceMotion) return true;
#ifdef Q_OS_WIN
    BOOL on = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0)) return !on;
#endif
    return false;
}

// The chat list as it looked before it changes between whole and icons, laid over the new one and fading
// out while the width glides: the names melt away instead of vanishing.
class ListFade : public QWidget
{
public:
    ListFade(const QPixmap &before, const QColor &ground, QWidget *over)
        : QWidget(over), m_before(before), m_ground(ground)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setGeometry(over->rect());
        show();
        raise();
    }
    void setProgress(qreal t)
    {
        m_opacity = qBound(0.0, 1.0 - t * 1.25, 1.0);
        setGeometry(parentWidget()->rect());
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        if (m_opacity <= 0) return;
        QPainter p(this);
        p.setOpacity(m_opacity);
        p.fillRect(rect(), m_ground);
        p.drawPixmap(0, 0, m_before);
    }

private:
    QPixmap m_before;
    QColor m_ground;
    qreal m_opacity = 1;
};

// The list lies over its pane of the splitter and covers the two pixels of it where the splitter's thin edge can be
// grabbed: this stands there and hands the mouse on to that edge.
class EdgeGrip : public QWidget
{
public:
    EdgeGrip(QSplitter *splitter, QWidget *parent) : QWidget(parent), m_splitter(splitter) { setCursor(Qt::SplitHCursor); }
    static constexpr int kWidth = 2;

protected:
    bool event(QEvent *e) override
    {
        switch (e->type()) {
        case QEvent::MouseButtonPress:
            // The edge right of the list: the next pane's, or with that one hidden the one after.
            m_handle = nullptr;
            for (int i = 1; i < m_splitter->count() && !m_handle; ++i)
                if (m_splitter->handle(i)->isVisible()) m_handle = m_splitter->handle(i);
            [[fallthrough]];
        case QEvent::MouseButtonRelease:
        case QEvent::MouseMove: {
            if (!m_handle) return true;
            auto *m = static_cast<QMouseEvent *>(e);
            QMouseEvent on(m->type(), m_handle->mapFromGlobal(m->globalPosition()), m->globalPosition(),
                           m->button(), m->buttons(), m->modifiers(), m->pointingDevice());
            QCoreApplication::sendEvent(m_handle, &on);
            return true;
        }
        default:
            return QWidget::event(e);
        }
    }

private:
    QSplitter *m_splitter;
    QPointer<QWidget> m_handle;
};

// The soft edge of a list that lies over what is beside it.
class EdgeShadow : public QWidget
{
public:
    explicit EdgeShadow(QWidget *parent) : QWidget(parent)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        hide();
    }
    static constexpr int kWidth = 14;

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        QLinearGradient g(0, 0, width(), 0);
        g.setColorAt(0, QColor(0, 0, 0, 64));
        g.setColorAt(0.4, QColor(0, 0, 0, 22));
        g.setColorAt(1, QColor(0, 0, 0, 0));
        p.fillRect(rect(), g);
    }
};

} // namespace talq
