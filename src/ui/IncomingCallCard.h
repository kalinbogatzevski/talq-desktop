#pragma once

#include "painter/PainterTheme.h"

#include <QPixmap>
#include <QWidget>

class QPushButton;

/**
 * The card of an incoming call: who rings, and Answer / Decline, in the corner of the screen in use, over every
 * other program, for as long as it rings. It never takes the keyboard, so a key meant for the program in front
 * can neither answer nor decline. The call window opens only once the call is answered. Owned and shown by MainWindow.
 */
class IncomingCallCard : public QWidget
{
    Q_OBJECT
public:
    explicit IncomingCallCard(QWidget *parent = nullptr);

    // `caller`: who started a group call, when it is known and not the group's own name.
    // `account`: which of the user's accounts is called, when it is not the one on screen.
    void ring(const QString &name, const QString &id, bool group, const QString &caller, bool video,
              const QString &account = QString());
    void setPicture(const QImage &picture);
    void setTheme(PainterTheme::Theme theme);

    static constexpr int kMargin = 16;   // from the screen's edges, as the toasts

signals:
    void answered(bool withVideo);
    void declined();
    void shown(int roomTaken);           // px the toasts leave free at the bottom; 0 = gone

protected:
    void paintEvent(QPaintEvent *) override;
    void showEvent(QShowEvent *) override;
    void hideEvent(QHideEvent *) override;

private:
    PainterTheme::Theme m_theme = PainterTheme::Theme::Vivid;
    QString m_name, m_id, m_line;
    bool m_group = false;
    QImage m_picture;
    QPushButton *m_decline, *m_voice, *m_video;
};
