#include "ui/HomeScene.h"

#include "painter/PainterTheme.h"

#include <QAccessible>
#include <QApplication>
#include <QEasingCurve>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QRadialGradient>
#include <QStyle>
#include <QTime>
#include <QtMath>
#include <QVBoxLayout>
#include <QVariantAnimation>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace talq {

namespace {

// The painting and what is where in it (pixels of the original).
constexpr double kArtW = 2560, kArtH = 1440;
struct Spot { double x, y, r; };
constexpr Spot kSpots[HomeScene::PlanetCount] = {
    { 1541, 604, 50 }, { 1746, 494, 40 }, { 1955, 404, 53 }, { 2151, 347, 40 }, { 2321, 337, 35 }
};

const QColor kInk(0xFB, 0xF4, 0xE6);          // on the night sky: 9:1 or better everywhere it is used
const QColor kInkSoft(0xD3, 0xDC, 0xDF);
const QColor kLight(0xFF, 0xD9, 0x95);        // the line of light
const QColor kOnLight(0x23, 0x1A, 0x0C);
const QColor kAmber(0xFF, 0xB4, 0x54);
const QColor kWell(0x8F, 0xE3, 0xB4);
const QColor kNight(0x0B, 0x1D, 0x2E);

QFont sized(int px, QFont::Weight w = QFont::Normal)
{
    QFont f = QApplication::font();
    f.setPixelSize(px);
    f.setWeight(w);
    return f;
}

bool motionWanted()
{
#ifdef Q_OS_WIN
    BOOL on = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0);
    return on;
#else
    return true;
#endif
}

} // namespace

// A place in the scene that can be clicked: a real button, so keyboard and screen reader work, that paints
// whatever the scene gives it.
class SceneButton : public QPushButton
{
public:
    explicit SceneButton(QWidget *parent) : QPushButton(parent)
    {
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFocusPolicy(Qt::TabFocus);
        setAutoDefault(false);
        setStyleSheet(QStringLiteral("QPushButton { background: transparent; border: none; }"));
    }
    std::function<void(QPainter &, const QRect &, bool over)> look;
    int radius = 10;

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        const bool over = underMouse() || isDown();
        if (over) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(255, 255, 255, isDown() ? 36 : 24));
            p.drawRoundedRect(rect(), radius, radius);
        }
        if (look) look(p, rect(), over);
        if (hasFocus() && ring) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(kLight, 2));
            p.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), radius, radius);
        }
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        switch (e->key()) {
        case Qt::Key_Return: case Qt::Key_Enter: if (!e->isAutoRepeat()) click(); return;
        case Qt::Key_Down: case Qt::Key_Right:   focusNextPrevChild(true); return;
        case Qt::Key_Up: case Qt::Key_Left:      focusNextPrevChild(false); return;
        default: QPushButton::keyPressEvent(e);
        }
    }
    void focusInEvent(QFocusEvent *e) override
    {
        ring = e->reason() == Qt::TabFocusReason || e->reason() == Qt::BacktabFocusReason;
        QPushButton::focusInEvent(e);
        update();
    }
    void focusOutEvent(QFocusEvent *e) override { QPushButton::focusOutEvent(e); update(); }

private:
    bool ring = false;
};

HomeScene::HomeScene(QWidget *parent) : QWidget(parent), m_painting(QStringLiteral(":/home/home.jpg"))
{
    setObjectName(QStringLiteral("homeScene"));
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMinimumSize(260, 260);
    setFocusPolicy(Qt::ClickFocus);

    m_planets.resize(PlanetCount);
    for (int i = 0; i < PlanetCount; ++i) {
        auto *b = new SceneButton(this);
        connect(b, &QPushButton::clicked, this, [this, i]() { m_detailsOf == i ? closeDetails() : openDetails(i); });
        m_planetButtons << b;
    }
    m_more = new SceneButton(this);
    m_more->look = [this](QPainter &p, const QRect &r, bool over) {
        p.setFont(sized(14, QFont::DemiBold));
        p.setPen(over ? kInk : kLight);
        p.drawText(r.adjusted(10, 0, -10, 0), Qt::AlignLeft | Qt::AlignVCenter, m_more->text());
    };
    connect(m_more, &QPushButton::clicked, this, [this]() { if (onShowUnread) onShowUnread(); });
    const auto link = [this](SceneButton *&b) {
        b = new SceneButton(this);
        b->look = [b](QPainter &p, const QRect &r, bool over) {
            p.setFont(sized(13));
            p.setPen(over ? kInk : kInkSoft);
            p.drawText(r, Qt::AlignCenter, b->text());
        };
    };
    link(m_releaseButton);
    link(m_newsButton);
    link(m_feedbackButton);
    link(m_starButton);
    m_newsButton->setText(QObject::tr("What's new"));
    m_feedbackButton->setText(QObject::tr("Tell us what you think"));
    m_starButton->setText(QObject::tr("Like TalQ? Give it a star"));
    m_starButton->look = [this](QPainter &p, const QRect &r, bool over) {
        QPolygonF star;
        for (int i = 0; i < 10; ++i) {
            const double turn = -M_PI / 2 + i * M_PI / 5, arm = i % 2 ? 3.1 : 7.2;
            star << QPointF(r.left() + 18 + arm * qCos(turn), r.center().y() + 0.5 + arm * qSin(turn));
        }
        p.setPen(QPen(kLight, 1.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(over ? QBrush(kLight) : QBrush(Qt::NoBrush));
        p.drawPolygon(star);
        p.setFont(sized(13));
        p.setPen(over ? kInk : kLight);
        p.drawText(r.adjusted(31, 0, 0, 0), Qt::AlignLeft | Qt::AlignVCenter, m_starButton->text());
    };
    connect(m_feedbackButton, &QPushButton::clicked, this, [this]() { if (onFeedback) onFeedback(); });
    connect(m_starButton, &QPushButton::clicked, this, [this]() { if (onStar) onStar(); });
    connect(m_releaseButton, &QPushButton::clicked, this, [this]() { if (onAbout) onAbout(); });
    connect(m_newsButton, &QPushButton::clicked, this, [this]() { if (onWhatsNew) onWhatsNew(); });

    // The line of light, a smooth curve through points read off the painting.
    const QVector<QPointF> pts = {
        { 870, 1440 }, { 905, 1290 }, { 962, 1170 }, { 1062, 1005 }, { 1200, 850 }, { 1350, 728 }, { 1497, 634 },
        { 1541, 604 }, { 1746, 494 }, { 1955, 404 }, { 2151, 347 }, { 2321, 337 }, { 2400, 366 }, { 2436, 430 },
        { 2400, 530 }, { 2300, 632 }, { 2150, 728 }, { 1990, 800 }, { 1890, 872 }, { 1853, 940 }, { 1875, 992 },
        { 1948, 1019 } };
    for (int i = 0; i + 1 < pts.size(); ++i) {
        const QPointF a = pts[qMax(0, i - 1)], b = pts[i], c = pts[i + 1], d = pts[qMin(int(pts.size()) - 1, i + 2)];
        for (int k = 0; k < 12; ++k) {
            const double t = k / 12.0, t2 = t * t, t3 = t2 * t;
            m_line << 0.5 * ((2 * b) + (c - a) * t + (2 * a - 5 * b + 4 * c - d) * t2 + (3 * b - a - 3 * c + d) * t3);
        }
    }
    m_line << pts.last();

    m_light = new QVariantAnimation(this);
    m_light->setStartValue(0.0);
    m_light->setEndValue(1.0);
    m_light->setDuration(2600);
    m_light->setEasingCurve(QEasingCurve::InOutSine);
    connect(m_light, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        // Only where the light was and is.
        const auto spot = [this](double t) {
            if (t < 0) return QRect();
            const QPointF c = m_line[qBound(0, int(t * (m_line.size() - 1)), int(m_line.size()) - 1)];
            const QPointF h = at(c.x(), c.y());
            return QRectF(h.x() - 34, h.y() - 34, 68, 68).toAlignedRect();
        };
        const QRect was = spot(m_lightAt);
        m_lightAt = v.toDouble() < 1 ? v.toDouble() : -1;
        update(was.united(spot(m_lightAt)));
    });

    m_smooth.setSingleShot(true);
    m_smooth.setInterval(140);
    connect(&m_smooth, &QTimer::timeout, this, [this]() { renderBackdrop(true); update(); });
}

QPointF HomeScene::at(double x, double y) const { return m_origin + QPointF(x, y) * m_scale; }

// Where things are. A wide pane is covered by the painting, held at its right side: the planets and the house are
// there, the open sky on the left is for words. A tall or narrow one keeps the planets whole at its bottom and
// lets the sky go on above.
void HomeScene::arrange()
{
    const double w = width(), h = height();
    m_scale = qMax(w / kArtW, h / kArtH);
    constexpr double kFrom = 1440;                       // left of the first planet
    if (w / m_scale < kArtW - kFrom + 300)               // too narrow to show the planets and some sky
        m_scale = w / (kArtW - kFrom);
    m_origin = QPointF(w - kArtW * m_scale, h - kArtH * m_scale);

    const int margin = w < 620 ? 24 : 48;
    const int foot = 58, big = w < 620 ? 24 : 32;
    int logo = m_logo.isNull() ? 0 : 36;
    int y = h < 460 ? 18 : margin - 8;
    const int logoGap = h < 560 ? 12 : 26;
    // The words stand above the planets when there is no sky beside them. A pane too low for both: the planets
    // hang lower, and the house may sink out of sight; then the logo goes, and last the planets' names.
    const bool above = at(kSpots[0].x - kSpots[0].r * 2, 0).x() < margin + 230;
    m_head = m_named = true;
    if (above) {
        const auto wordsEnd = [&]() { return y + (logo ? logo + logoGap : 0) + qRound(big * 1.35) + 14 + 24 + 10 + 32 + 14; };
        const auto drop = [&]() {
            return qMax(0.0, wordsEnd() - at(0, kSpots[Video].y - kSpots[Video].r).y() + (m_named ? 46 : 8));
        };
        const auto room = [&]() {
            return h - foot + 6 - at(0, kSpots[Fifth].y + kSpots[Fifth].r).y() - (m_named ? 50 : 6);
        };
        if (drop() > room()) { m_head = false; logo = 0; }
        if (drop() > room()) m_named = false;
        m_origin.ry() += qMax(0.0, qMin(drop(), room()));
    }
    m_logoRect = QRect(margin, y, logo, logo);
    if (logo) y += logo + logoGap;

    // The words' column ends before the first planet, or takes the width when it is all above them.
    const double planetsTop = qMin(at(0, 250).y(), at(0, kSpots[Notifications].y - kSpots[Notifications].r).y() - (m_named ? 46 : 0));
    const int column = above ? int(w) - 2 * margin
                             : qMin(390, int(at(kSpots[0].x - kSpots[0].r * 2, 0).x()) - margin);
    // The greeting stands higher than the first planets and may be wider than the chats under it, but not reach the
    // planets that hang as high as it does.
    int wide = w < 620 ? int(w) - 2 * margin : qMax(column, int(w * 0.6) - margin);
    if (y + big * 1.35 > at(0, 190).y()) wide = qMin(wide, int(at(kSpots[Server].x - kSpots[Server].r * 2.2, 0).x()) - margin);
    m_greetingRect = QRect(margin, y, qMax(wide, 140), qRound(big * 1.35));
    y = m_greetingRect.bottom() + (m_waiting.isEmpty() ? 6 : 14);   // the chats' ground begins between the two

    // As many chats as fit between the words and the line of light (or the planets), six at the most.
    constexpr int kRow = 60, kMost = 6;
    const int waiting = int(m_waiting.size());
    int left = margin, rowsWidth = column, top = y + 24 + 10;
    double bottom = qMin(h - foot - 12.0, above ? planetsTop : lineBottom(margin + column) - 14);
    int fits = qMax(0, int((bottom - top) / kRow));
    m_low = false;
    if (fits < qMin(2, waiting)) {
        // No room up there: they stand at the foot, left of the house, with their own line of words.
        const double under = at(0, kSpots[Fifth].y + kSpots[Fifth].r).y() + 8 + 36 + 12;
        const int room = int(at(1853, 0).x()) - 26 - margin;
        const int low = int((h - foot - 14 - under - 34) / kRow);
        if (room >= 220 && low > fits) {
            m_low = true;
            fits = qMin(low, 3);
            rowsWidth = qMin(room, 390);
            bottom = h - foot - 14;
        }
    }
    m_rows = qMin(qMin(waiting, kMost), fits);
    if (m_low) {
        const bool more = m_rows < waiting;
        if (more && m_rows > 1) --m_rows;      // the last place says how many more
        top = int(bottom) - m_rows * kRow - (more ? 36 : 0);
        m_leadRect = QRect(margin, top - 30, rowsWidth, 24);
    } else {
        if (m_rows < waiting && m_rows > 0 && bottom - top - m_rows * kRow < 36) --m_rows;   // room for "and 3 more"
        m_leadRect = QRect(margin, y, waiting ? rowsWidth : m_greetingRect.width(), 24);
    }
    y = top;
    while (m_rowButtons.size() < m_rows) {
        const int i = m_rowButtons.size();
        auto *b = new SceneButton(this);
        b->look = [this, i](QPainter &p, const QRect &r, bool over) { drawWaiting(p, r, i, over); };
        connect(b, &QPushButton::clicked, this, [this, i]() {
            if (i < m_waiting.size() && onOpenChat) onOpenChat(m_waiting[i].token);
        });
        m_rowButtons << b;
        // Tab: the chats first, then the planets along the line, then the foot.
        QWidget *before = nullptr;
        const auto next = [&before](QWidget *w) { if (before) QWidget::setTabOrder(before, w); before = w; };
        for (auto *r : std::as_const(m_rowButtons)) next(r);
        next(m_more);
        for (auto *p : std::as_const(m_planetButtons)) next(p);
        next(m_starButton);
        next(m_feedbackButton);
        next(m_releaseButton);
        next(m_newsButton);
    }
    for (int i = 0; i < m_rowButtons.size(); ++i) {
        const bool on = i < m_rows;
        m_rowButtons[i]->setVisible(on);
        if (!on) continue;
        m_rowButtons[i]->setGeometry(left - 10, y + i * kRow, rowsWidth + 20, kRow - 4);
        const Waiting &c = m_waiting[i];
        m_rowButtons[i]->setAccessibleName(QObject::tr("%1, %2 unread. %3").arg(c.title).arg(c.count).arg(c.preview));
    }
    const int rest = waiting - m_rows;
    m_more->setVisible(rest > 0);
    if (rest > 0) {
        m_more->setText(m_rows == 0 ? QObject::tr("Show them") : QObject::tr("and %1 more").arg(rest));
        m_more->setGeometry(margin - 10, y + m_rows * kRow, QFontMetrics(sized(14, QFont::DemiBold)).horizontalAdvance(m_more->text()) + 22, 32);
    }

    const int end = rest > 0 ? m_more->geometry().bottom() : y + m_rows * kRow - 4;
    m_ground = QRect(QPoint(margin - 14, m_leadRect.top() - 8), QPoint(margin + rowsWidth + 13, end + 7));

    // Each planet's button: the planet and its two lines of words. They start under it and run to the right, where
    // the line of light never is; those of the notifications stand above theirs, or they would meet the next ones.
    const QFontMetrics nameM(sized(13, QFont::DemiBold)), wordM(sized(12));
    for (int i = 0; i < PlanetCount; ++i) {
        const QPointF c = at(kSpots[i].x, kSpots[i].y);
        const double r = kSpots[i].r * m_scale;
        const int words = qMax(nameM.horizontalAdvance(m_planets[i].name), wordM.horizontalAdvance(m_planets[i].word) + 13) + 4;
        QRectF text;
        if (i == Notifications) {
            text = QRectF(c.x() - words * 0.62, c.y() - r - 46, words, 36);
        } else {
            const double x = c.x() - r * 0.6;
            text = QRectF(x, c.y() + r + 8, qMin(double(words), w - 8 - x), 36);   // each stands lower than the next one's
        }
        m_words[i] = text;
        const QRectF planet(c.x() - r, c.y() - r, 2 * r, 2 * r);
        m_planetButtons[i]->setGeometry((m_named ? text.united(planet) : planet).adjusted(-8, -6, 8, 6).toAlignedRect());
        m_planetButtons[i]->setToolTip(m_named ? QString() : m_planets[i].name + QStringLiteral(": ") + m_planets[i].word);
        m_planetButtons[i]->setAccessibleName(QObject::tr("%1: %2").arg(m_planets[i].name, m_planets[i].word));
        m_planetButtons[i]->setAccessibleDescription(m_planets[i].meaning);
    }

    // The foot: how it is, and which TalQ this is.
    const QFontMetrics fm(sized(13));
    const int fy = int(h) - foot + 12;
    int x = margin;
    const QString said = sentence();
    m_sentenceRect = QRect(x, fy, fm.horizontalAdvance(said) + 20, 30);
    const int newsW = fm.horizontalAdvance(m_newsButton->text()) + 20, relW = fm.horizontalAdvance(m_releaseButton->text()) + 20;
    int rx = int(w) - margin + 10 - newsW;
    m_newsButton->setGeometry(rx, fy, newsW, 30);
    rx -= relW + 4;
    m_releaseButton->setVisible(rx > m_sentenceRect.right() + 8);
    m_releaseButton->setGeometry(rx, fy, relW, 30);
    m_newsButton->setVisible(m_newsButton->x() > m_sentenceRect.right() + 8);
    // The two that ask something of the reader: only where there is room beside those.
    const auto ask = [&](SceneButton *b, int w) {
        rx -= w + 4;
        b->setVisible(rx > m_sentenceRect.right() + 8);
        b->setGeometry(rx, fy, w, 30);
    };
    ask(m_feedbackButton, fm.horizontalAdvance(m_feedbackButton->text()) + 20);
    ask(m_starButton, fm.horizontalAdvance(m_starButton->text()) + 41);
    placeDetails();
    tell();
}

double HomeScene::lineBottom(double x) const
{
    for (const QPointF &p : m_line) {
        const QPointF h = at(p.x(), p.y());
        if (h.x() >= x) return p == m_line.first() ? height() : h.y();
    }
    return height();
}

void HomeScene::renderBackdrop(bool smooth)
{
    if (width() <= 0 || height() <= 0) return;
    const qreal dpr = devicePixelRatioF();
    m_backdropAt = m_origin;
    m_backdrop = QPixmap(size() * dpr);
    m_backdrop.setDevicePixelRatio(dpr);
    QPainter p(&m_backdrop);
    p.setRenderHint(QPainter::SmoothPixmapTransform, smooth);
    // The sky above the painting, where the pane is taller than it.
    p.fillRect(rect(), QColor(0x0C, 0x2A, 0x3F));
    const QRectF src(0, 0, m_painting.width(), m_painting.height());
    const QRectF dst(m_origin, QSizeF(kArtW, kArtH) * m_scale);
    if (smooth && !m_painting.isNull()) {
        // Scaled down in one careful step: the painter's own filter shimmers on stars this small.
        const QRectF seen = dst.intersected(QRectF(rect()));
        const double k = m_painting.width() / dst.width();
        const QRect cut = QRectF((seen.topLeft() - dst.topLeft()) * k, seen.size() * k).toAlignedRect() & m_painting.rect();
        const QImage part = m_painting.copy(cut).toImage().scaled((seen.size() * dpr).toSize(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        p.drawImage(seen, part);
    } else {
        p.drawPixmap(dst, m_painting, src);
    }
    if (m_origin.y() > 0) {   // the painting's upper edge melts into that sky
        QLinearGradient g(0, m_origin.y(), 0, m_origin.y() + 90 * m_scale + 40);
        g.setColorAt(0, QColor(0x0C, 0x2A, 0x3F));
        g.setColorAt(1, QColor(0x0C, 0x2A, 0x3F, 0));
        p.fillRect(QRectF(0, m_origin.y() - 1, width(), 90 * m_scale + 42), g);
    }
    // Quiet ground for the words, at the left and at the foot.
    QLinearGradient left(0, 0, qMin(width() * 0.62, 760.0), 0);
    left.setColorAt(0, QColor(kNight.red(), kNight.green(), kNight.blue(), 150));
    left.setColorAt(0.6, QColor(kNight.red(), kNight.green(), kNight.blue(), 90));
    left.setColorAt(1, QColor(kNight.red(), kNight.green(), kNight.blue(), 0));
    p.fillRect(rect(), left);
    QLinearGradient foot(0, height() - 110, 0, height());
    foot.setColorAt(0, QColor(6, 14, 22, 0));
    foot.setColorAt(1, QColor(6, 14, 22, 190));
    p.fillRect(QRect(0, height() - 110, width(), 110), foot);
}

QString HomeScene::sentence() const
{
    // The one the others hang on first.
    for (const State state : { State::Trouble, State::Connecting })
        for (const int i : { int(Server), int(Calls), int(Notifications), int(Fifth), int(Video) })
            if (m_planets[i].state == state)
                return state == State::Trouble ? m_planets[i].meaning : QObject::tr("Connecting\u2026");
    return QObject::tr("Everything works");
}

QString HomeScene::greeting() const
{
    const int hour = QTime::currentTime().hour();
    const QString hello = hour < 5 ? QObject::tr("Good night") : hour < 12 ? QObject::tr("Good morning")
                        : hour < 18 ? QObject::tr("Good afternoon") : QObject::tr("Good evening");
    return m_name.isEmpty() ? hello : QObject::tr("%1, %2").arg(hello, m_name);
}

QString HomeScene::lead() const
{
    const int n = int(m_waiting.size());
    return !m_waitingKnown ? QObject::tr("Looking for new messages\u2026")
         : n == 0 ? QObject::tr("You have read everything. Pick a chat on the left.")
         : n == 1 ? QObject::tr("One chat is waiting for you.")
                  : QObject::tr("%1 chats are waiting for you.").arg(n);
}

void HomeScene::tell()
{
    const QString words = greeting() + QStringLiteral(". ") + lead() + QLatin1Char(' ') + sentence();
    if (words == accessibleName()) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    if (isVisible() && !accessibleName().isEmpty()) {
        QAccessibleAnnouncementEvent said(this, lead() + QLatin1Char(' ') + sentence());
        QAccessible::updateAccessibility(&said);
    }
#endif
    setAccessibleName(words);
}

void HomeScene::drawPlanet(QPainter &p, int i, bool lit)
{
    const PlanetInfo &info = m_planets[i];
    const QPointF c = at(kSpots[i].x, kSpots[i].y);
    const double r = kSpots[i].r * m_scale;
    if (!lit) {
        // Gone dark: the glow around it too.
        QRadialGradient shade(c, r * 1.9);
        shade.setColorAt(0, QColor(8, 20, 32, 215));
        shade.setColorAt(0.55, QColor(8, 20, 32, 205));
        shade.setColorAt(1, QColor(8, 20, 32, 0));
        p.setPen(Qt::NoPen);
        p.setBrush(shade);
        p.drawEllipse(c, r * 1.9, r * 1.9);
        // Still a planet, in shadow, with a thin light on its edge.
        QRadialGradient body(c + QPointF(-r * 0.45, -r * 0.5), r * 1.9);
        body.setColorAt(0, QColor(0x5B, 0x70, 0x80));
        body.setColorAt(0.45, QColor(0x2C, 0x3F, 0x4F));
        body.setColorAt(1, QColor(0x10, 0x1E, 0x2B));
        p.setBrush(body);
        p.drawEllipse(c, r, r);
        if (info.state == State::Trouble) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(kAmber, 2));
            p.drawEllipse(c, r + 4, r + 4);
        }
    }
    if (!m_named) return;
    const QRectF t = m_words[i];
    const auto words = [&p](double x, double y, const QFont &f, const QColor &ink, const QString &text, double room) {
        p.setFont(f);
        const QString cut = QFontMetrics(f).elidedText(text, Qt::ElideRight, qCeil(room));
        p.setPen(QColor(5, 15, 24, 170));
        p.drawText(QPointF(x + 0.7, y + 1), cut);
        p.setPen(ink);
        p.drawText(QPointF(x, y), cut);
    };
    words(t.x(), t.y() + 13, sized(13, QFont::DemiBold), kInk, info.name, t.width());
    p.setPen(Qt::NoPen);
    p.setBrush(info.state == State::Well ? kWell : info.state == State::Trouble ? kAmber : QColor(0xA9, 0xB6, 0xBE));
    p.drawEllipse(QPointF(t.x() + 3.5, t.y() + 26.5), 3.5, 3.5);
    words(t.x() + 12, t.y() + 31, sized(12), kInk, info.word, t.width() - 12);
}

void HomeScene::drawWaiting(QPainter &p, const QRect &r, int i, bool)
{
    if (i >= m_waiting.size()) return;
    const Waiting &w = m_waiting[i];
    const QRect pic(r.left() + 10, r.top() + (r.height() - 40) / 2, 40, 40);
    if (const auto held = m_pictures.constFind(w.token); held != m_pictures.cend()) {
        p.drawPixmap(pic, *held);
    } else {
        const QColor fill = PainterTheme::authorColor(w.title);
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        w.group ? p.drawRoundedRect(pic, 10, 10) : p.drawEllipse(pic);
        p.setFont(sized(17, QFont::DemiBold));
        p.setPen(PainterTheme(PainterTheme::Theme::Vivid).inkOn(fill));
        p.drawText(pic, Qt::AlignCenter, w.title.left(1).toUpper());
        if (!m_asked.contains(w.token)) {
            m_asked.insert(w.token);
            QTimer::singleShot(0, this, [this, token = w.token]() { if (onPictureNeeded) onPictureNeeded(token); });
        }
    }
    const int x = pic.right() + 13, right = r.right() - 10;
    // The count, and an "@" when somebody named the reader.
    const QString count = (w.mention ? QStringLiteral("@ ") : QString()) + (w.count > 999 ? QStringLiteral("999+") : QString::number(w.count));
    const QFont cf = sized(12, QFont::Bold);
    const int cw = qMax(22, QFontMetrics(cf).horizontalAdvance(count) + 14);
    const QRect badge(right - cw, r.top() + (r.height() - 22) / 2, cw, 22);
    p.setPen(Qt::NoPen);
    p.setBrush(kLight);
    p.drawRoundedRect(badge, 11, 11);
    p.setFont(cf);
    p.setPen(kOnLight);
    p.drawText(badge, Qt::AlignCenter, count);

    const int room = badge.left() - 12 - x;
    const QFont tf = sized(12);
    const int tw = QFontMetrics(tf).horizontalAdvance(w.time);
    p.setFont(sized(15, QFont::DemiBold));
    p.setPen(kInk);
    const QString title = p.fontMetrics().elidedText(w.title, Qt::ElideRight, room - tw - 12);
    p.drawText(QRect(x, r.top() + 7, room, 22), Qt::AlignLeft | Qt::AlignVCenter, title);
    const int tx = x + p.fontMetrics().horizontalAdvance(title) + 10;
    p.setFont(tf);
    p.setPen(kInkSoft);
    p.drawText(QRect(tx, r.top() + 8, tw + 4, 22), Qt::AlignLeft | Qt::AlignVCenter, w.time);
    p.setFont(sized(13));
    p.drawText(QRect(x, r.top() + 29, room, 20), Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(w.preview, Qt::ElideRight, room));
}

void HomeScene::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    if (m_backdrop.isNull() || m_backdropAt != m_origin) renderBackdrop(true);
    p.drawPixmap(0, 0, m_backdrop);
    p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);

    if (m_lightAt >= 0) {
        const double fade = qMin(1.0, qMin(m_lightAt, 1 - m_lightAt) * 12);
        const QPointF c = m_line[qBound(0, int(m_lightAt * (m_line.size() - 1)), int(m_line.size()) - 1)];
        const QPointF h = at(c.x(), c.y());
        QRadialGradient glow(h, 30);
        glow.setColorAt(0, QColor(255, 244, 214, int(255 * fade)));
        glow.setColorAt(0.18, QColor(255, 226, 160, int(210 * fade)));
        glow.setColorAt(1, QColor(255, 200, 120, 0));
        p.setPen(Qt::NoPen);
        p.setBrush(glow);
        p.drawEllipse(h, 30, 30);
    }

    for (int i = 0; i < PlanetCount; ++i) drawPlanet(p, i, m_planets[i].state == State::Well);

    if (m_head && !m_logo.isNull() && !m_orgName.isEmpty()) {   // an organisation's logo is made for a light ground
        p.setPen(Qt::NoPen);
        p.setBrush(kInk);
        p.drawRoundedRect(m_logoRect.adjusted(-5, -5, 5, 5), 10, 10);
    }
    if (m_head && !m_logo.isNull()) p.drawPixmap(m_logoRect, m_logo);
    if (m_head && !m_orgName.isEmpty()) {
        p.setFont(sized(14, QFont::DemiBold));
        p.setPen(kInkSoft);
        p.drawText(m_logoRect.translated(m_logoRect.width() + 16, 0).adjusted(0, 0, 400, 0), Qt::AlignLeft | Qt::AlignVCenter, m_orgName);
    }
    p.setFont(sized(width() < 620 ? 24 : 32, QFont::DemiBold));
    p.setPen(kInk);
    p.drawText(m_greetingRect, Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(greeting(), Qt::ElideRight, m_greetingRect.width()));
    if (!m_waiting.isEmpty()) {   // the chats' own ground: their words read on any picture, a white one too (4.5:1)
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(8, 22, 34, 190));
        p.drawRoundedRect(m_ground, 14, 14);
    }
    p.setFont(sized(15));
    p.setPen(kInkSoft);
    p.drawText(m_leadRect, Qt::AlignLeft | Qt::AlignVCenter, p.fontMetrics().elidedText(lead(), Qt::ElideRight, m_leadRect.width()));

    bool trouble = false;
    for (const PlanetInfo &i : m_planets) trouble |= i.state == State::Trouble;
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(6, 14, 22, 150));      // the line of light ends here
    p.drawRoundedRect(m_sentenceRect.adjusted(-10, 1, 6, -1), 14, 14);
    const bool connecting = !trouble && sentence() != QObject::tr("Everything works");
    p.setBrush(trouble ? kAmber : connecting ? QColor(0xA9, 0xB6, 0xBE) : kWell);
    p.drawEllipse(QPointF(m_sentenceRect.left() + 4, m_sentenceRect.center().y() + 0.5), 4, 4);
    p.setFont(sized(13));
    p.setPen(kInk);
    p.drawText(m_sentenceRect.adjusted(16, 0, 60, 0), Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(sentence(), Qt::ElideRight, width() - m_sentenceRect.left() - 24));
}

void HomeScene::openDetails(int planet)
{
    closeDetails();
    const PlanetInfo &info = m_planets[planet];
    m_detailsOf = planet;
    auto *box = new QFrame(this);
    m_details = box;
    box->setObjectName(QStringLiteral("planetDetails"));
    box->setAttribute(Qt::WA_NoMousePropagation);   // a click in it does not close it
    box->setAccessibleName(info.name);
    box->setStyleSheet(QStringLiteral(
        "QFrame#planetDetails { background: #10283A; border: 1px solid #4F6A7B; border-radius: 12px; }"
        "QLabel { background: transparent; color: #FBF4E6; font-size: 13px; }"
        "QLabel#title { font-size: 17px; font-weight: 600; }"
        "QLabel[fact=\"name\"] { color: #B9C7CE; font-size: 12px; }"
        "QLabel[fact=\"value\"] { font-size: 12px; }"
        "QPushButton { background: #FFD995; color: #231A0C; border: 2px solid #FFD995; border-radius: 8px; padding: 6px 16px;"
        "  font-size: 13px; font-weight: 600; }"
        "QPushButton:hover { background: #FFE6B8; }"
        "QPushButton#shut { background: transparent; color: #D3DCDF; border: 2px solid transparent; padding: 0; font-weight: 400; }"
        "QPushButton#shut:hover { background: #24425A; color: #FBF4E6; }"
        "QPushButton:focus { border-color: #FBF4E6; }"));
    auto *lay = new QVBoxLayout(box);
    lay->setContentsMargins(20, 16, 20, 18);
    lay->setSpacing(6);
    const auto label = [box](const QString &text) {
        auto *l = new QLabel(text, box);
        l->setTextFormat(Qt::PlainText);
        l->setWordWrap(true);
        l->setFont(QApplication::font());
        return l;
    };
    auto *title = label(info.name);
    title->setObjectName(QStringLiteral("title"));
    auto *head = new QHBoxLayout;
    head->addWidget(title, 1);
    auto *shut = new QPushButton(QStringLiteral("\u2715"), box);
    shut->setObjectName(QStringLiteral("shut"));
    shut->setAccessibleName(QObject::tr("Close"));
    shut->setToolTip(QObject::tr("Close (Esc)"));
    shut->setCursor(Qt::PointingHandCursor);
    shut->setAutoDefault(false);
    shut->setFixedSize(28, 28);
    connect(shut, &QPushButton::clicked, this, &HomeScene::closeDetails);
    head->addWidget(shut, 0, Qt::AlignTop);
    lay->addLayout(head);
    lay->addWidget(label(info.meaning + (info.meaning.endsWith(QLatin1Char('.')) ? QString() : QStringLiteral("."))));
    if (info.state == State::Trouble && !info.help.isEmpty()) lay->addWidget(label(info.help));
    if (!info.facts.isEmpty()) {
        auto *grid = new QGridLayout;
        grid->setContentsMargins(0, 8, 0, 0);
        grid->setHorizontalSpacing(16);
        grid->setVerticalSpacing(5);
        int row = 0;
        for (const auto &[name, value] : info.facts) {
            auto *n = label(name), *v = label(value);
            n->setProperty("fact", "name");
            n->setWordWrap(false);
            v->setProperty("fact", "value");
            v->setTextInteractionFlags(Qt::TextSelectableByMouse);
            grid->addWidget(n, row, 0, Qt::AlignTop);
            grid->addWidget(v, row++, 1, Qt::AlignTop);
        }
        grid->setColumnStretch(1, 1);
        lay->addLayout(grid);
    }
    if (!info.action.isEmpty()) {
        auto *b = new QPushButton(info.action, box);
        b->setCursor(Qt::PointingHandCursor);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, [this, planet]() {
            closeDetails();
            if (onPlanetAction) onPlanetAction(planet);
        });
        lay->addSpacing(6);
        lay->addWidget(b, 0, Qt::AlignLeft);
    }
    const int w = qMin(340, width() - 24);
    box->setFixedWidth(w);
    box->ensurePolished();
    const int h = qMax(lay->totalHeightForWidth(w), lay->sizeHint().height());
    box->setFixedHeight(h);
    placeDetails();
    box->show();
    box->raise();
}

// Under its planet, inside the pane; over it when there is no room below.
void HomeScene::placeDetails()
{
    if (!m_details || m_detailsOf < 0) return;
    const QRect from = m_planetButtons[m_detailsOf]->geometry();
    const int w = m_details->width(), h = m_details->height();
    const int x = qBound(12, from.left(), qMax(12, width() - w - 12));
    int y = from.bottom() + 6;
    if (y + h > height() - 12) y = qMax(12, from.top() - h - 6);
    m_details->move(x, y);
}

void HomeScene::closeDetails()
{
    if (m_details) {
        m_details->hide();
        m_details->deleteLater();
    }
    m_details = nullptr;
    m_detailsOf = -1;
}

void HomeScene::sendLight()
{
    if (!isVisible() || !motionWanted()) return;
    m_light->stop();
    m_lightAt = -1;
    m_light->start();
}

void HomeScene::setPlanets(const QVector<PlanetInfo> &planets)
{
    if (planets.size() != PlanetCount || planets == m_planets) return;
    // Open details are written again only when they say something else.
    const int open = m_detailsOf;
    const bool stale = open >= 0 && !(planets[open] == m_planets[open]);
    m_planets = planets;
    arrange();
    if (stale) openDetails(open);
    update();
}

void HomeScene::setWaiting(const QVector<Waiting> &chats, bool known)
{
    int total = 0;
    for (const Waiting &w : chats) total += w.count;
    // Something new came while home is on screen: its light comes to the house.
    const bool arrived = m_waitingKnown && known && total > m_waitingTotal;
    m_waiting = chats;
    m_waitingKnown = known;
    m_waitingTotal = total;
    arrange();
    update();
    if (arrived) sendLight();
}

void HomeScene::setGreeting(const QString &name) { m_name = name; tell(); update(); }

void HomeScene::setIdentity(const QPixmap &logo, const QString &name, const QString &release)
{
    m_logoSource = logo;
    const qreal dpr = devicePixelRatioF();
    m_logo = logo.isNull() ? QPixmap() : logo.scaled(QSize(36, 36) * dpr, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    if (!m_logo.isNull() && m_logo.width() != m_logo.height()) {
        QPixmap square(QSize(36, 36) * dpr);
        square.fill(Qt::transparent);
        QPainter p(&square);
        p.drawPixmap((square.width() - m_logo.width()) / 2, (square.height() - m_logo.height()) / 2, m_logo);
        p.end();
        m_logo = square;
    }
    m_logo.setDevicePixelRatio(dpr);
    m_orgName = name;
    m_release = release;
    m_releaseButton->setText(release);
    arrange();
    update();
}

void HomeScene::setPicture(const QString &token, const QImage &image)
{
    if (image.isNull()) return;
    bool group = true;
    for (const Waiting &w : std::as_const(m_waiting)) if (w.token == token) group = w.group;
    const qreal dpr = devicePixelRatioF();
    const int px = qRound(40 * dpr);
    QPixmap pm = QPixmap::fromImage(PainterTheme::cropToRoundedSquare(image, px, group ? px / 4 : px / 2));
    pm.setDevicePixelRatio(dpr);
    m_pictures.insert(token, pm);
    update();
}

void HomeScene::pictureFailed(const QString &token)
{
    QTimer::singleShot(60'000, this, [this, token]() { m_asked.remove(token); update(); });
}

bool HomeScene::event(QEvent *e)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    if (e->type() == QEvent::DevicePixelRatioChange) {   // moved to a finer or coarser screen
        renderBackdrop(true);
        setIdentity(m_logoSource, m_orgName, m_release);
        forgetPictures();
    }
#endif
    return QWidget::event(e);
}

void HomeScene::forgetPictures()
{
    m_pictures.clear();
    m_asked.clear();
    update();
}

void HomeScene::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    arrange();
    renderBackdrop(false);   // quick while the window is dragged, careful when it rests
    m_smooth.start();
}

void HomeScene::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    QTimer::singleShot(0, this, [this]() { if (onShown) onShown(); });
    QTimer::singleShot(400, this, &HomeScene::sendLight);
}

void HomeScene::hideEvent(QHideEvent *e)
{
    QWidget::hideEvent(e);
    m_light->stop();
    m_lightAt = -1;
    closeDetails();
}

void HomeScene::mousePressEvent(QMouseEvent *e)
{
    closeDetails();
    QWidget::mousePressEvent(e);
}

void HomeScene::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Escape && m_details) {
        const int back = m_detailsOf;
        closeDetails();
        m_planetButtons[back]->setFocus(Qt::TabFocusReason);
        return;
    }
    QWidget::keyPressEvent(e);
}

} // namespace talq
