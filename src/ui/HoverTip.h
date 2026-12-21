#pragma once

#include <QEvent>
#include <QPointer>
#include <QTimer>
#include <QToolTip>
#include <QWidget>

namespace talq {

// A button's tooltip under the button itself, shortly after the mouse comes to it, as the chat header's are: it does
// not wait for the mouse to stand still, and a button that is laid out or styled anew keeps it.
class HoverTip : public QObject
{
public:
    explicit HoverTip(QWidget *button) : QObject(button), m_button(button)
    {
        m_wait.setSingleShot(true);
        m_wait.setInterval(350);
        connect(&m_wait, &QTimer::timeout, this, [this]() {
            if (!m_button || !m_button->isVisible()) return;
            const QRect r = m_button->rect();
            QToolTip::showText(m_button->mapToGlobal(QPoint(r.center().x(), r.bottom())), m_button->toolTip(), m_button, r);
        });
        button->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject *, QEvent *e) override
    {
        switch (e->type()) {
        case QEvent::Enter:   m_wait.start(); break;
        case QEvent::Leave:
        case QEvent::Hide:
        case QEvent::MouseButtonPress:
            if (m_wait.isActive()) m_wait.stop(); else QToolTip::hideText();
            break;
        case QEvent::ToolTip: return true;   // this one is enough
        default: break;
        }
        return false;
    }

private:
    QPointer<QWidget> m_button;
    QTimer m_wait;
};

} // namespace talq
