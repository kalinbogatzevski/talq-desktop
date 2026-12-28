#include "ui/CallsList.h"

#include "core/TooltipText.h"
#include "models/ConversationListModel.h"
#include "painter/ChatClock.h"
#include "painter/SidebarPainter.h"

#include <QDateTime>
#include <QHash>
#include <QHelpEvent>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QToolTip>
#include <QWheelEvent>

using talq::CallEntry;
using talq::CallKind;
using talq::CallLog;

static QFont iconFont(int px)
{
    QFont f;
    f.setFamilies({ QStringLiteral("Segoe Fluent Icons"), QStringLiteral("Segoe MDL2 Assets"), QStringLiteral("Segoe UI Symbol") });
    f.setPixelSize(px);
    return f;
}

static const QString kPhone = QStringLiteral("\uE717");

CallsList::CallsList(CallLog *log, ConversationListModel *chats, SidebarPainter *pictures, QWidget *parent)
    : QWidget(parent), m_log(log), m_chats(chats), m_pictures(pictures), m_theme(PainterTheme::Theme::Vivid, 1.0)
{
    setMouseTracking(true);
    connect(m_log, &CallLog::changed, this, &CallsList::rebuild);
    connect(m_log, &CallLog::changed, this, &CallsList::noteLooked, Qt::QueuedConnection);
    connect(m_chats, &QAbstractItemModel::modelReset, this, &CallsList::rebuild);
    connect(m_chats, &QAbstractItemModel::dataChanged, this, &CallsList::rebuild);
    connect(m_chats, &QAbstractItemModel::rowsInserted, this, &CallsList::rebuild);
    connect(m_chats, &QAbstractItemModel::rowsRemoved, this, &CallsList::rebuild);
    connect(m_pictures, &SidebarPainter::pictureLoaded, this, qOverload<>(&QWidget::update));
    rebuild();
}

void CallsList::setTheme(PainterTheme::Theme t)
{
    m_theme = PainterTheme(t, 1.0);
    update();
}

void CallsList::setCallsAvailable(bool on)
{
    if (m_available == on) return;
    m_available = on;
    rebuild();
}

void CallsList::setReading(bool on)
{
    m_reading = on;
    if (m_rows.isEmpty()) update();
}

void CallsList::rebuild()
{
    struct Chat { QString name, userId; int type; bool mayStart, running; };
    QHash<QString, Chat> chats;
    const int n = m_chats->rowCount();
    chats.reserve(n);
    for (int i = 0; i < n; ++i) {
        const QModelIndex at = m_chats->index(i, 0);
        const QString token = at.data(ConversationListModel::TokenRole).toString();
        chats.insert(token, { at.data(ConversationListModel::DisplayNameRole).toString(),
                              at.data(ConversationListModel::ActorIdRole).toString(),
                              at.data(ConversationListModel::TypeRole).toInt(),
                              m_chats->canStartCallForToken(token),
                              at.data(ConversationListModel::HasCallRole).toBool() });
    }

    const QLocale english(QLocale::English);   // the language of the app's texts
    const QDate today = QDate::currentDate();
    m_rows.clear();
    int missed = 0;
    QDate day;
    for (const CallEntry &e : m_log->entries()) {
        const auto chat = chats.constFind(e.token);
        if (chat == chats.constEnd()) continue;   // left or deleted: nobody to call back
        if (e.kind == CallKind::Missed && e.at > m_log->lookedAt()) ++missed;
        const QDateTime when = QDateTime::fromSecsSinceEpoch(e.at);
        if (when.date() != day) {
            day = when.date();
            Row head;
            head.h = kHeading;
            head.day = day == today ? tr("Today") : day == today.addDays(-1) ? tr("Yesterday")
                     : english.toString(day, day.year() == today.year() ? QStringLiteral("dddd, d MMMM") : QStringLiteral("d MMMM yyyy"));
            m_rows.append(head);
        } else if (m_rows.last().token == e.token && m_rows.last().kind == e.kind) {
            ++m_rows.last().count;
            continue;
        }
        Row r;
        r.h = kRow;
        r.token = e.token;
        r.name = chat->name;
        r.userId = chat->userId;
        r.type = chat->type;
        r.kind = e.kind;
        r.seconds = e.seconds;
        r.time = QLocale::system().toString(when.time(), QLocale::ShortFormat);
        r.running = chat->running;
        r.canCall = m_available && (chat->mayStart || chat->running);
        m_rows.append(r);
    }
    m_height = PainterTheme::spacingSmall;
    for (Row &r : m_rows) {
        r.y = m_height;
        m_height += r.h;
    }
    clampScroll();
    m_hovered = m_pressed = -1;
    if (underMouse() && isVisible()) hoverAt(mapFromGlobal(QCursor::pos()));
    update();
    if (missed != m_newMissed) {
        m_newMissed = missed;
        emit newMissedChanged();
    }
}

// Seen: the list is on the screen of a window the user is in.
void CallsList::noteLooked()
{
    if (isVisible() && window()->isActiveWindow()) m_log->looked();
}

void CallsList::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    m_scroll = 0;
    window()->removeEventFilter(this);
    window()->installEventFilter(this);
    rebuild();   // "Today" may have been yesterday
    noteLooked();
}

bool CallsList::eventFilter(QObject *watched, QEvent *e)
{
    if (e->type() == QEvent::WindowActivate) noteLooked();
    return QWidget::eventFilter(watched, e);
}

void CallsList::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    clampScroll();
}

void CallsList::clampScroll() { m_scroll = qBound(0.0, m_scroll, qMax(0.0, qreal(m_height - height()))); }

int CallsList::rowAt(qreal y) const
{
    for (int i = 0; i < m_rows.size(); ++i) {
        const Row &r = m_rows[i];
        if (y + m_scroll >= r.y && y + m_scroll < r.y + r.h) return r.day.isEmpty() ? i : -1;
    }
    return -1;
}

QRectF CallsList::buttonRect(const Row &r) const
{
    return QRectF(width() - PainterTheme::spacingNormal - kButton, r.y - m_scroll + (r.h - kButton) / 2.0, kButton, kButton);
}

QRectF CallsList::thumbRect() const
{
    const qreal view = height();
    if (m_height <= view) return {};
    const qreal h = qMax(28.0, view / m_height * view);
    return QRectF(width() - 6, m_scroll / (m_height - view) * (view - h), 4, h);
}

void CallsList::hoverAt(const QPointF &pos)
{
    const int row = rowAt(pos.y());
    const bool button = row >= 0 && m_rows[row].canCall && buttonRect(m_rows[row]).adjusted(-4, -4, 4, 4).contains(pos);
    if (row == m_hovered && button == m_onButton) return;
    m_hovered = row;
    m_onButton = button;
    setCursor(row >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
}

void CallsList::wheelEvent(QWheelEvent *e)
{
    m_scroll -= !e->pixelDelta().isNull() ? e->pixelDelta().y() : e->angleDelta().y() / 120.0 * kRow;
    clampScroll();
    hoverAt(e->position());
    update();
    e->accept();
}

void CallsList::mousePressEvent(QMouseEvent *e)
{
    e->accept();
    if (e->button() != Qt::LeftButton) return;
    const QRectF thumb = thumbRect();
    if (!thumb.isEmpty() && e->position().x() >= thumb.left() - 2) {
        const qreal y = e->position().y();
        m_thumbGrab = y >= thumb.top() && y <= thumb.bottom() ? y - thumb.top() : thumb.height() / 2;
        mouseMoveEvent(e);
        return;
    }
    hoverAt(e->position());
    m_pressed = m_hovered;
    m_pressedButton = m_onButton;
}

void CallsList::mouseMoveEvent(QMouseEvent *e)
{
    if (m_thumbGrab < 0) { hoverAt(e->position()); return; }
    const qreal track = height() - thumbRect().height();
    if (track > 0) m_scroll = (e->position().y() - m_thumbGrab) / track * (m_height - height());
    clampScroll();
    update();
}

void CallsList::mouseReleaseEvent(QMouseEvent *e)
{
    e->accept();
    if (e->button() != Qt::LeftButton) return;
    if (m_thumbGrab >= 0) { m_thumbGrab = -1; return; }
    hoverAt(e->position());
    const bool same = m_pressed >= 0 && m_pressed == m_hovered && m_pressedButton == m_onButton;
    m_pressed = -1;
    if (!same) return;
    const QString token = m_rows[m_hovered].token;   // a copy: what follows can rebuild the rows
    if (m_onButton) emit callRequested(token);
    else            emit chatRequested(token);
}

void CallsList::leaveEvent(QEvent *e)
{
    QWidget::leaveEvent(e);
    m_hovered = -1;
    m_onButton = false;
    update();
}

bool CallsList::event(QEvent *e)
{
    if (e->type() == QEvent::ToolTip) {
        auto *he = static_cast<QHelpEvent *>(e);
        const int row = rowAt(he->pos().y());
        if (row >= 0 && m_onButton)
            QToolTip::showText(he->globalPos(), m_rows[row].running && m_rows[row].type != 1 ? tr("Join the call") : tr("Call"), this);
        else if (row >= 0)
            QToolTip::showText(he->globalPos(), talq::plainTooltipHtml(m_rows[row].name), this);   // a name is typed by people
        else
            QToolTip::hideText();
        return true;
    }
    return QWidget::event(e);
}

void CallsList::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing | QPainter::SmoothPixmapTransform);
    p.fillRect(rect(), m_theme.bgSidebar);
    const int left = PainterTheme::spacingLarge;

    if (m_rows.isEmpty()) {
        QFont f = font();
        f.setPixelSize(15);
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(m_theme.textPrimary);
        p.drawText(QRect(left, 40, width() - 2 * left, 24), Qt::AlignCenter, m_reading ? tr("Looking for your calls…") : tr("No calls yet"));
        if (m_reading) return;
        f.setPixelSize(13);
        f.setWeight(QFont::Normal);
        p.setFont(f);
        p.setPen(m_theme.textSecondary);
        p.drawText(QRect(left, 68, width() - 2 * left, 80), Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap,
                   tr("The calls you make and get show up here, on whichever device."));
        return;
    }

    for (int i = 0; i < m_rows.size(); ++i) {
        const Row &r = m_rows[i];
        const qreal top = r.y - m_scroll;
        if (top + r.h < 0) continue;
        if (top > height()) break;
        QFont f = font();
        if (!r.day.isEmpty()) {
            f.setPixelSize(11);
            f.setWeight(QFont::DemiBold);
            f.setLetterSpacing(QFont::AbsoluteSpacing, 0.5);
            p.setFont(f);
            p.setPen(m_theme.textSecondary);
            p.drawText(QRectF(left, top, width() - 2 * left, r.h - 6), Qt::AlignLeft | Qt::AlignBottom, r.day.toUpper());
            continue;
        }
        if (i == m_hovered) p.fillRect(QRectF(0, top, width(), r.h), m_theme.bgHover);

        m_pictures->paintPicture(&p, r.token, r.name, r.userId, r.type, QRectF(left, top + (r.h - kPicture) / 2.0, kPicture, kPicture));

        const bool missed = r.kind == CallKind::Missed;
        const QColor alarm = PainterTheme::readableOn(m_theme.danger, i == m_hovered ? m_theme.bgHover : m_theme.bgSidebar);
        const QRectF button = buttonRect(r);
        const qreal right = (r.canCall ? button.left() : width() - PainterTheme::spacingNormal) - 10;
        const qreal x = left + kPicture + PainterTheme::spacingNormal;

        f.setPixelSize(12);
        p.setFont(f);
        const qreal timeWidth = QFontMetricsF(f).horizontalAdvance(r.time) + 1;
        p.setPen(m_theme.textSecondary);
        p.drawText(QRectF(right - timeWidth, top, timeWidth, r.h), Qt::AlignRight | Qt::AlignVCenter, r.time);
        const qreal textRight = right - timeWidth - 8;

        f.setPixelSize(14);
        f.setWeight(QFont::Medium);
        p.setFont(f);
        p.setPen(missed ? alarm : m_theme.textPrimary);
        p.drawText(QRectF(x, top + 10, textRight - x, 20), Qt::AlignLeft | Qt::AlignVCenter,
                   QFontMetricsF(f).elidedText(r.name, Qt::ElideRight, textRight - x));

        const bool own = r.kind == CallKind::Placed || r.kind == CallKind::Unanswered;
        QString words = r.kind == CallKind::Placed ? tr("You called") : r.kind == CallKind::Unanswered ? tr("No answer")
                      : r.kind == CallKind::Joined ? tr("You joined") : missed ? tr("Missed")
                      : r.kind == CallKind::Declined ? tr("Declined") : tr("Answered");
        if (r.count > 1)        words += QStringLiteral(" (%1)").arg(r.count);
        else if (r.seconds > 0) words += QStringLiteral(" · ") + talq::formatClock(qint64(r.seconds) * 1000);
        // The way it went: up and to the right is out, down and to the left came in.
        const QColor way = missed ? alarm : m_theme.textSecondary;
        p.setPen(QPen(way, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        const QPointF a(x + 1, top + 45), b(x + 10, top + 36);
        p.drawLine(a, b);
        const QPointF tip = own ? b : a;
        const qreal d = own ? -6 : 6;
        p.drawLine(tip, tip + QPointF(d, 0));
        p.drawLine(tip, tip - QPointF(0, d));
        f.setPixelSize(13);
        f.setWeight(QFont::Normal);
        p.setFont(f);
        p.setPen(m_theme.textSecondary);
        p.drawText(QRectF(x + 17, top + 31, textRight - x - 17, 19), Qt::AlignLeft | Qt::AlignVCenter,
                   QFontMetricsF(f).elidedText(words, Qt::ElideRight, textRight - x - 17));

        if (r.canCall) {
            const bool lit = i == m_hovered && m_onButton;
            const QColor fill = lit ? m_theme.accent : m_theme.accentSoft;
            p.setPen(Qt::NoPen);
            p.setBrush(fill);
            p.drawEllipse(button);
            p.setPen(lit ? m_theme.inkOn(fill) : m_theme.accentSoftInk);
            p.setFont(iconFont(14));
            p.drawText(button, Qt::AlignCenter, kPhone);
        }
    }

    const QRectF thumb = thumbRect();
    if (!thumb.isEmpty()) {
        QColor c = m_theme.textMuted;
        c.setAlphaF(m_thumbGrab >= 0 ? 0.7f : 0.4f);
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawRoundedRect(thumb, 2, 2);
    }
}

CallsButton::CallsButton(QWidget *parent) : QPushButton(kPhone, parent), m_theme(PainterTheme::Theme::Vivid, 1.0)
{
    setFixedSize(30, 30);
    setFocusPolicy(Qt::NoFocus);
    setCursor(Qt::PointingHandCursor);
    setCheckable(true);
    setMissed(0);
}

void CallsButton::setTheme(const PainterTheme &t, bool on)
{
    m_theme = t;
    setChecked(on);
    const auto hx = [](const QColor &c) { return c.name(QColor::HexRgb); };
    const QString font = QStringLiteral("border:none;border-radius:8px;font-size:14px;"
                                        "font-family:'Segoe Fluent Icons','Segoe MDL2 Assets','Segoe UI Symbol';");
    setStyleSheet(on ? QStringLiteral("QPushButton,QPushButton:hover,QPushButton:pressed{background:%1;color:%2;%3}")
                           .arg(hx(t.accentSoft), hx(t.accentSoftInk), font)
                     : QStringLiteral("QPushButton{background:transparent;color:%1;%5}QPushButton:hover{background:%2;color:%3;}"
                                      "QPushButton:pressed{background:%4;}")
                           .arg(hx(t.textSecondary), hx(t.bgHover), hx(t.textPrimary), hx(t.bgSelected), font));
    update();
}

void CallsButton::setMissed(int count)
{
    m_missed = count;
    const QString what = count > 0 ? tr("Calls, %n missed", nullptr, count) : tr("Calls");
    setToolTip(what);
    setAccessibleName(what);
    update();
}

void CallsButton::paintEvent(QPaintEvent *e)
{
    QPushButton::paintEvent(e);
    if (m_missed <= 0) return;
    QPainter p(this);
    p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
    const QString text = m_missed > 9 ? QStringLiteral("9+") : QString::number(m_missed);
    QFont f = font();
    f.setFamilies({ QStringLiteral("Inter"), QStringLiteral("Segoe UI") });
    f.setPixelSize(9);
    f.setWeight(QFont::Bold);
    const qreal w = qMax(14.0, QFontMetricsF(f).horizontalAdvance(text) + 7);
    const QRectF badge(width() - w, 0, w, 14);
    p.setPen(Qt::NoPen);
    p.setBrush(m_theme.danger);
    p.drawRoundedRect(badge, 7, 7);
    p.setFont(f);
    p.setPen(m_theme.inkOn(m_theme.danger));
    p.drawText(badge, Qt::AlignCenter, text);
}
