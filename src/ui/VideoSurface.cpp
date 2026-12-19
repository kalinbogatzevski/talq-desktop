#include "ui/VideoSurface.h"

#include <QApplication>
#include <QCloseEvent>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QVBoxLayout>

#include "core/VideoPlayer.h"
#include "painter/ChatClock.h"

namespace {
// The ink and scrim of the play mark and of the time over a photo: legible over any picture
// in any theme, and never pure black or white.
const QColor kInk(248, 248, 248);
const QColor kBack(12, 11, 10);
QColor scrim(int alpha) { return QColor(0, 0, 0, alpha); }

void drawPlay(QPainter &p, const QRectF &r)
{
    const QPointF c = r.center();
    const qreal s = r.height();
    QPainterPath tri;
    tri.moveTo(c.x() - s * 0.36, c.y() - s * 0.48);
    tri.lineTo(c.x() + s * 0.5, c.y());
    tri.lineTo(c.x() - s * 0.36, c.y() + s * 0.48);
    tri.closeSubpath();
    p.drawPath(tri);
}

void drawPause(QPainter &p, const QRectF &r)
{
    const qreal w = r.width() * 0.28;
    p.drawRoundedRect(QRectF(r.center().x() - w * 1.4, r.top(), w, r.height()), 1, 1);
    p.drawRoundedRect(QRectF(r.center().x() + w * 0.4, r.top(), w, r.height()), 1, 1);
}

void drawReplay(QPainter &p, const QRectF &r, const QColor &ink)
{
    p.save();
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(ink, qMax(1.6, r.width() * 0.13), Qt::SolidLine, Qt::RoundCap));
    const QRectF ring = r.adjusted(1, 1, -1, -1);
    p.drawArc(ring, 60 * 16, 300 * 16);
    p.setPen(Qt::NoPen);
    p.setBrush(ink);
    const QPointF tip(ring.center().x() + ring.width() * 0.5 * 0.5, ring.center().y() - ring.height() * 0.5 * 0.866);
    const qreal s = r.width() * 0.26;
    QPainterPath head;
    head.moveTo(tip + QPointF(s * 0.9, -s * 1.0));
    head.lineTo(tip + QPointF(s * 0.9, s * 0.8));
    head.lineTo(tip + QPointF(-s * 0.9, s * 0.4));
    head.closeSubpath();
    p.drawPath(head);
    p.restore();
}

void drawSound(QPainter &p, const QRectF &r, const QColor &ink, bool muted)
{
    p.save();
    const qreal w = r.width(), h = r.height();
    QPainterPath horn;
    horn.moveTo(r.left(), r.top() + h * 0.34);
    horn.lineTo(r.left() + w * 0.22, r.top() + h * 0.34);
    horn.lineTo(r.left() + w * 0.5, r.top() + h * 0.08);
    horn.lineTo(r.left() + w * 0.5, r.top() + h * 0.92);
    horn.lineTo(r.left() + w * 0.22, r.top() + h * 0.66);
    horn.lineTo(r.left(), r.top() + h * 0.66);
    horn.closeSubpath();
    p.drawPath(horn);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(ink, qMax(1.4, w * 0.1), Qt::SolidLine, Qt::RoundCap));
    if (muted) {
        p.drawLine(QPointF(r.left() + w * 0.66, r.top() + h * 0.34), QPointF(r.left() + w * 0.98, r.top() + h * 0.66));
        p.drawLine(QPointF(r.left() + w * 0.98, r.top() + h * 0.34), QPointF(r.left() + w * 0.66, r.top() + h * 0.66));
    } else {
        p.drawArc(QRectF(r.left() + w * 0.36, r.top() + h * 0.28, w * 0.44, h * 0.44), -50 * 16, 100 * 16);
        p.drawArc(QRectF(r.left() + w * 0.24, r.top() + h * 0.12, w * 0.76, h * 0.76), -50 * 16, 100 * 16);
    }
    p.restore();
}

// Four corners, pointing out (make it big) or in (back to the chat).
void drawCorners(QPainter &p, const QRectF &r, const QColor &ink, bool in)
{
    p.save();
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(ink, qMax(1.6, r.width() * 0.12), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    const qreal a = r.width() * 0.34;
    for (int i = 0; i < 4; ++i) {
        const qreal sx = i % 2 ? -1 : 1, sy = i / 2 ? -1 : 1;
        const QPointF corner(sx > 0 ? r.left() : r.right(), sy > 0 ? r.top() : r.bottom());
        const QPointF elbow = in ? corner + QPointF(sx * a, sy * a) : corner;
        const QPointF along(in ? -sx * a : sx * a, 0), down(0, in ? -sy * a : sy * a);
        p.drawPolyline(QPolygonF({elbow + along, elbow, elbow + down}));
    }
    p.restore();
}
}

VideoSurface::VideoSurface(VideoPlayer *player, Place place, QWidget *parent)
    : QWidget(parent), m_player(player), m_place(place)
{
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMouseTracking(true);
    // In a message the typing stays in the composer.
    setFocusPolicy(Qt::NoFocus);
    setAccessibleName(tr("Video"));
    m_hideControls.setSingleShot(true);
    m_hideControls.setInterval(2500);
    connect(&m_hideControls, &QTimer::timeout, this, [this]() {
        if (!controlsShown() && m_place == Place::Window) setCursor(Qt::BlankCursor);
        update();
    });
    m_spin.setInterval(40);
    connect(&m_spin, &QTimer::timeout, this, [this]() { m_angle = (m_angle + 12) % 360; update(); });
    connect(m_player, &VideoPlayer::frameChanged, this, qOverload<>(&QWidget::update));
    connect(m_player, &VideoPlayer::changed, this, &VideoSurface::onPlayerChanged);
}

void VideoSurface::setPoster(const QImage &poster)
{
    m_poster = poster;
    update();
}

void VideoSurface::setCornerRadius(qreal radius)
{
    if (radius == m_radius) return;
    m_radius = radius;
    updateMask();
}

void VideoSurface::setHole(const QRect &hole)
{
    if (hole == m_hole) return;
    m_hole = hole;
    updateMask();
}

// The player says "changed" on every tick: repaint only when what is shown differs.
void VideoSurface::onPlayerChanged()
{
    if (!isVisible()) {
        m_spin.stop();
        return;
    }
    const bool spin = m_player->isLoading();
    if (spin != m_spin.isActive()) {
        if (spin) m_spin.start();
        else m_spin.stop();
        update();
    }
    const QString shown = QStringLiteral("%1 %2 %3 %4 %5 %6")
        .arg(int(m_player->state())).arg(m_player->positionMs() / 250).arg(m_player->durationMs())
        .arg(int(m_player->bufferedFraction() * 200)).arg(m_player->isMuted()).arg(m_player->volume());
    if (shown == m_shown) return;
    m_shown = shown;
    if (controlsShown()) update();
}

void VideoSurface::updateMask()
{
    if (m_radius <= 0 && m_hole.isEmpty()) {
        clearMask();
        return;
    }
    QPainterPath path;
    path.addRoundedRect(QRectF(rect()), m_radius, m_radius);
    setMask(QRegion(path.toFillPolygon().toPolygon()) - QRegion(m_hole, QRegion::Ellipse));
}

void VideoSurface::resizeEvent(QResizeEvent *)
{
    updateMask();
    m_player->setShownSize((QSizeF(size()) * devicePixelRatioF()).toSize());
}

void VideoSurface::showEvent(QShowEvent *)
{
    // The other view may have had the pictures made in its size.
    m_player->setShownSize((QSizeF(size()) * devicePixelRatioF()).toSize());
}

void VideoSurface::hideEvent(QHideEvent *)
{
    // Not hidden itself but with its window (to the tray, to the taskbar): a video nobody sees
    // must not play on and keep the screen awake.
    if (m_place == Place::Message && !isHidden()) m_player->pause();
    m_clickToggled = false;
    m_spin.stop();
    m_dragAt = -1.0;
    m_pressed = Part::None;
}

VideoSurface::Controls VideoSurface::layoutControls() const
{
    const bool big = m_place == Place::Window;
    const qreal h = big ? 56 : 36, pad = big ? 18 : 10, icon = big ? 18 : 13, gap = big ? 16 : 10;
    Controls c;
    c.scrim = QRectF(0, height() - h * 1.5, width(), h * 1.5);
    const qreal mid = height() - h / 2.0;
    c.play = QRectF(pad, mid - icon / 2, icon, icon);
    qreal right = width() - pad;
    c.expand = QRectF(right - icon, mid - icon / 2, icon, icon);
    right = c.expand.left() - gap;
    c.sound = QRectF(right - icon * 1.15, mid - icon / 2, icon * 1.15, icon);
    right = c.sound.left() - gap;

    const double at = m_dragAt >= 0.0 ? m_dragAt : m_player->progress();
    const QString now = talq::formatClock(qint64(at * double(m_player->durationMs())));
    const QString all = talq::formatClock(m_player->durationMs());
    QFont f = font();
    f.setPixelSize(big ? 13 : 11);
    const QFontMetricsF fm(f);
    // A narrow card (a phone held upright) has room for where it is, not for how long it is.
    c.clock = width() < 230 ? now : now + QStringLiteral(" / ") + all;
    const qreal tw = fm.horizontalAdvance(width() < 230 ? all : all + QStringLiteral(" / ") + all) + 2;
    c.time = QRectF(right - tw, mid - h / 2, tw, h);
    right = c.time.left() - gap;
    const qreal left = c.play.right() + gap;
    c.bar = QRectF(left, mid - 2, qMax<qreal>(0, right - left), big ? 4 : 3);
    return c;
}

bool VideoSurface::controlsShown() const
{
    return m_dragAt >= 0.0 || m_pressed == Part::Bar || m_player->state() == VideoPlayer::State::Paused
        || m_player->state() == VideoPlayer::State::Ended || m_hideControls.isActive();
}

void VideoSurface::poke()
{
    m_hovered = true;
    if (m_place == Place::Window) setCursor(Qt::ArrowCursor);
    const bool were = controlsShown();
    m_hideControls.start();
    if (!were) update();
}

VideoSurface::Part VideoSurface::partAt(const QPointF &pos) const
{
    if (!controlsShown()) return Part::Picture;
    const Controls c = layoutControls();
    const auto grown = [](const QRectF &r) { return r.adjusted(-7, -10, 7, 10); };
    if (grown(c.play).contains(pos)) return Part::Play;
    if (grown(c.expand).contains(pos)) return Part::Expand;
    if (grown(c.sound).contains(pos)) return Part::Sound;
    if (c.bar.width() > 8 && c.bar.adjusted(-6, -12, 6, 12).contains(pos)) return Part::Bar;
    return Part::Picture;
}

double VideoSurface::barFraction(qreal x) const
{
    const QRectF bar = layoutControls().bar;
    return bar.width() > 0 ? qBound(0.0, (x - bar.left()) / bar.width(), 1.0) : 0.0;
}

void VideoSurface::mousePressEvent(QMouseEvent *event)
{
    // A right click is the message's menu; the chat may also want the click for itself.
    if (event->button() != Qt::LeftButton || (m_pass && m_pass(event))) {
        event->ignore();
        return;
    }
    poke();
    m_clickToggled = false;
    m_pressed = partAt(event->position());
    if (m_pressed == Part::Bar && m_player->durationMs() > 0) {
        m_dragAt = barFraction(event->position().x());
        m_player->seekFraction(m_dragAt, false);
        update();
    }
    event->accept();
}

void VideoSurface::mouseMoveEvent(QMouseEvent *event)
{
    poke();
    if (m_dragAt >= 0.0 && (event->buttons() & Qt::LeftButton)) {
        m_dragAt = barFraction(event->position().x());
        m_player->seekFraction(m_dragAt, false);
        update();
    }
    event->accept();
}

void VideoSurface::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton || m_pressed == Part::None) {
        event->ignore();
        return;
    }
    const Part part = std::exchange(m_pressed, Part::None);
    if (m_dragAt >= 0.0) {
        const double at = std::exchange(m_dragAt, -1.0);
        m_player->seekFraction(at, true);
    } else if (part == partAt(event->position())) {
        switch (part) {
        case Part::Play:    m_player->togglePause(); break;
        case Part::Picture:
            m_player->togglePause();
            m_clickToggled = true;
            break;
        case Part::Sound:   m_player->setMuted(!m_player->isMuted()); break;
        case Part::Expand:  emit expandRequested(); break;
        default: break;
        }
    }
    update();
    event->accept();
}

// The first click of the two paused or played it: undo that, then go big. Unless the first one was
// on the chat's own card and started the video: then this view has only just appeared.
void VideoSurface::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton || (m_pass && m_pass(event))) {
        event->ignore();
        return;
    }
    event->accept();
    const Part part = partAt(event->position());
    if (part != Part::Picture) {
        mousePressEvent(event);       // two quick clicks on a button are two clicks
        return;
    }
    if (std::exchange(m_clickToggled, false)) m_player->togglePause();
    m_pressed = Part::None;
    emit expandRequested();
}

void VideoSurface::leaveEvent(QEvent *)
{
    m_hovered = false;
    if (m_dragAt < 0.0) m_hideControls.stop();
    update();
}

void VideoSurface::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.fillRect(rect(), kBack);

    const QImage frame = m_player->frame();
    if (!frame.isNull()) {
        const int turn = m_player->rotation();
        const bool lying = turn == 90 || turn == 270;
        QSizeF shown = lying ? QSizeF(frame.height(), frame.width()) : QSizeF(frame.size());
        shown.scale(QSizeF(size()), Qt::KeepAspectRatio);
        // Within a pixel or two of the card's shape (both were rounded): fill it.
        if (qAbs(shown.width() - width()) < 3 && qAbs(shown.height() - height()) < 3) shown = size();
        p.save();
        p.translate(width() / 2.0, height() / 2.0);
        if (m_player->isMirrored()) p.scale(-1, 1);
        p.rotate(turn);
        const QSizeF s = lying ? shown.transposed() : shown;
        p.drawImage(QRectF(-s.width() / 2, -s.height() / 2, s.width(), s.height()), frame);
        p.restore();
    } else if (!m_poster.isNull()) {
        const QSizeF s = QSizeF(m_poster.size()).scaled(QSizeF(size()), Qt::KeepAspectRatio);
        p.drawImage(QRectF((width() - s.width()) / 2, (height() - s.height()) / 2, s.width(), s.height()), m_poster);
    }

    if (m_player->isLoading()) {
        const qreal d = qBound(24.0, qMin(width(), height()) * 0.22, 52.0);
        const QRectF disc(width() / 2.0 - d / 2, height() / 2.0 - d / 2, d, d);
        p.setPen(Qt::NoPen);
        p.setBrush(scrim(140));
        p.drawEllipse(disc);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(kInk, d * 0.07, Qt::SolidLine, Qt::RoundCap));
        p.drawArc(disc.adjusted(d * 0.24, d * 0.24, -d * 0.24, -d * 0.24), -m_angle * 16, 100 * 16);
    }
    if (controlsShown()) paintControls(p);
}

void VideoSurface::paintControls(QPainter &p)
{
    const Controls c = layoutControls();
    QLinearGradient shade(c.scrim.topLeft(), c.scrim.bottomLeft());
    shade.setColorAt(0, scrim(0));
    shade.setColorAt(0.5, scrim(130));
    shade.setColorAt(1, scrim(190));
    p.fillRect(c.scrim, shade);

    p.setPen(Qt::NoPen);
    p.setBrush(kInk);
    const auto state = m_player->state();
    if (state == VideoPlayer::State::Ended) drawReplay(p, c.play, kInk);
    else if (m_player->wantsToPlay()) drawPause(p, c.play);
    else drawPlay(p, c.play);
    drawSound(p, c.sound, kInk, m_player->isMuted() || m_player->volume() <= 0.0);
    drawCorners(p, c.expand, kInk, m_place == Place::Window && window()->isFullScreen());

    if (c.bar.width() > 8) {
        const qreal r = c.bar.height() / 2;
        const double at = m_dragAt >= 0.0 ? m_dragAt : m_player->progress();
        const auto part = [&](double to, int alpha) {
            QColor ink = kInk;
            ink.setAlpha(alpha);
            p.setBrush(ink);
            p.drawRoundedRect(QRectF(c.bar.left(), c.bar.top(), c.bar.width() * to, c.bar.height()), r, r);
        };
        p.setPen(Qt::NoPen);
        part(1.0, 70);
        part(qMax(at, m_player->bufferedFraction()), 90);
        part(at, 255);
        const qreal k = m_place == Place::Window ? 6.5 : 5;
        p.setBrush(kInk);
        p.drawEllipse(QPointF(c.bar.left() + c.bar.width() * at, c.bar.center().y()), k, k);
    }
    QFont f = font();
    f.setPixelSize(m_place == Place::Window ? 13 : 11);
    p.setFont(f);
    p.setPen(kInk);
    p.drawText(c.time, Qt::AlignRight | Qt::AlignVCenter, c.clock);
}

// ─── The video on its own ───────────────────────────

VideoWindow::VideoWindow(VideoPlayer *player)
    : QWidget(nullptr, Qt::Window), m_player(player),
      m_surface(new VideoSurface(player, VideoSurface::Place::Window, this))
{
    auto *box = new QVBoxLayout(this);
    box->setContentsMargins(0, 0, 0, 0);
    box->addWidget(m_surface);
    setFocusPolicy(Qt::StrongFocus);
    // With TalQ in the tray this may be its last window: closing it must not quit TalQ.
    setAttribute(Qt::WA_QuitOnClose, false);
    setMinimumSize(320, 220);
    connect(m_surface, &VideoSurface::expandRequested, this, &VideoWindow::toggleFullScreen);
}

void VideoWindow::open(const QString &title, const QImage &poster, bool fullScreen, const QWidget *beside)
{
    // A file name is the sender's: no "[*]" of Qt's own in it.
    QString plain = title;
    setWindowTitle(plain.replace(QLatin1String("[*]"), QLatin1String("[ ]")));
    m_surface->setPoster(poster);
    m_openedFull = fullScreen;
    if (!isVisible()) {
        QScreen *on = beside && beside->screen() ? beside->screen() : QGuiApplication::primaryScreen();
        const QRect room = on->availableGeometry();
        QRect place(QPoint(), QSize(960, 560).boundedTo(room.size() * 0.9));
        place.moveCenter(room.center());
        setGeometry(place);
    }
    if (fullScreen) showFullScreen();
    else showNormal();
    raise();
    activateWindow();
    setFocus();
}

void VideoWindow::toggleFullScreen()
{
    if (!isFullScreen()) showFullScreen();
    else if (m_openedFull) close();         // back into the message
    else showNormal();
}

void VideoWindow::keyPressEvent(QKeyEvent *event)
{
    switch (event->key()) {
    case Qt::Key_Escape:
        if (isFullScreen() && !m_openedFull) showNormal();
        else close();
        return;
    case Qt::Key_Space:
    case Qt::Key_K:     if (!event->isAutoRepeat()) m_player->togglePause(); return;
    case Qt::Key_Left:  m_player->seekBy(-5000); return;
    case Qt::Key_Right: m_player->seekBy(5000); return;
    case Qt::Key_Up:    m_player->setVolume(m_player->volume() + 0.1); return;
    case Qt::Key_Down:  m_player->setVolume(m_player->volume() - 0.1); return;
    case Qt::Key_M:     m_player->setMuted(!m_player->isMuted()); return;
    case Qt::Key_F:
    case Qt::Key_F11:   toggleFullScreen(); return;
    default: QWidget::keyPressEvent(event);
    }
}

void VideoWindow::closeEvent(QCloseEvent *event)
{
    event->accept();
    hide();
    emit closed();
}
