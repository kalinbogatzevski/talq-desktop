#pragma once

#include <QImage>
#include <QPointer>
#include <QTimer>
#include <QWidget>

#include <functional>

class VideoPlayer;

/**
 * The picture and the controls of the one VideoPlayer. The same view plays inside a message
 * (a child laid over the video's card, see MainWindow::placeVideo) and fills VideoWindow.
 *
 * Opaque on purpose: a new picture then repaints this widget alone, never the chat under it.
 */
class VideoSurface : public QWidget
{
    Q_OBJECT
public:
    enum class Place { Message, Window };

    VideoSurface(VideoPlayer *player, Place place, QWidget *parent);

    // Shown until the first picture is here (the chat's own preview of the video).
    void setPoster(const QImage &poster);
    // Rounds the corners (a message's card). 0 = square.
    void setCornerRadius(qreal radius);
    // A part left to what is painted under this view (the chat's jump button).
    void setHole(const QRect &hole);
    // Asked on every press: true leaves the click to the widget below (the chat's selection).
    void setPassClicks(std::function<bool(const QMouseEvent *)> pass) { m_pass = std::move(pass); }

signals:
    void expandRequested();      // the corner button, or a double click

protected:
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void showEvent(QShowEvent *) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    enum class Part { None, Picture, Play, Bar, Sound, Expand };
    struct Controls {
        QRectF scrim, play, bar, time, sound, expand;
        QString clock;
    };
    Controls layoutControls() const;
    Part partAt(const QPointF &pos) const;
    double barFraction(qreal x) const;
    bool controlsShown() const;
    void poke();                 // the pointer moved: show the controls for a while
    void onPlayerChanged();
    void updateMask();
    void paintControls(QPainter &p);

    VideoPlayer *m_player;
    Place m_place;
    QImage m_poster;
    qreal m_radius = 0;
    QRect m_hole;
    bool m_clickToggled = false; // the last click on the picture played or paused it
    std::function<bool(const QMouseEvent *)> m_pass;
    QTimer m_hideControls;
    QTimer m_spin;
    int m_angle = 0;
    bool m_hovered = false;
    Part m_pressed = Part::None;
    double m_dragAt = -1.0;      // where the knob is held
    QString m_shown;             // what the controls last showed, to repaint only on a change
};

/** The video on its own: the whole screen, or a window when the chat has no card to play it in. */
class VideoWindow : public QWidget
{
    Q_OBJECT
public:
    explicit VideoWindow(VideoPlayer *player);
    VideoSurface *surface() const { return m_surface; }
    // On the screen `beside` is on.
    void open(const QString &title, const QImage &poster, bool fullScreen, const QWidget *beside);

signals:
    void closed();

protected:
    void keyPressEvent(QKeyEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private:
    void toggleFullScreen();

    VideoPlayer *m_player;
    VideoSurface *m_surface;
    bool m_openedFull = false;
};
