#pragma once

#include <QPainter>
#include <QPixmap>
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

} // namespace talq
