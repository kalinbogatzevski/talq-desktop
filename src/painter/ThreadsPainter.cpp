#include "ThreadsPainter.h"

#include "EmojiTextRenderer.h"
#include "core/TooltipText.h"
#include "core/TopicOrder.h"
#include "core/TopicTitle.h"
#include "models/ThreadListModel.h"
#include "ui/TopicMarks.h"

#include <QContextMenuEvent>
#include <QFontMetrics>
#include <QHash>
#include <QHelpEvent>
#include <QHoverEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QToolTip>
#include <QWheelEvent>

// Half way between two grounds: the hover, which on Paper is the list's own ground otherwise.
static QColor mid(const QColor &a, const QColor &b)
{
    return QColor((a.red() + b.red()) / 2, (a.green() + b.green()) / 2, (a.blue() + b.blue()) / 2);
}

ThreadsPainter::ThreadsPainter(QWidget *parent)
    : QWidget(parent)
    , m_theme(m_themeId, 1.0)
{
    setAttribute(Qt::WA_Hover);
    setMouseTracking(true);
}

void ThreadsPainter::setModel(ThreadListModel *model)
{
    if (model == m_model) return;
    if (m_model) disconnect(m_model, nullptr, this, nullptr);
    m_model = model;
    if (m_model) {
        connect(m_model, &QAbstractItemModel::dataChanged, this, &ThreadsPainter::rebuildLayouts);
        connect(m_model, &QAbstractItemModel::modelReset, this, &ThreadsPainter::rebuildLayouts);
        connect(m_model, &QAbstractItemModel::rowsInserted, this, &ThreadsPainter::rebuildLayouts);
        connect(m_model, &QAbstractItemModel::rowsRemoved, this, &ThreadsPainter::rebuildLayouts);
        connect(m_model, &ThreadListModel::tokenChanged, this, [this]() {
            m_scrollY = 0;
            m_markedId = -1;
        });
    }
    rebuildLayouts();
}

void ThreadsPainter::setTheme(PainterTheme::Theme t)
{
    m_themeId = t;
    m_theme = PainterTheme(t, 1.0);
    update();
}

void ThreadsPainter::setSelectedThreadId(int id)
{
    if (m_selectedThreadId == id) return;
    m_selectedThreadId = id;
    revealSelected();
    update();
}

void ThreadsPainter::revealSelected()
{
    if (!isVisible()) return;   // no height to judge by yet; showEvent does it
    for (int i = 0; i < m_layouts.size(); ++i)
        if (m_layouts[i].threadId == m_selectedThreadId) reveal(i);
}

void ThreadsPainter::setFilterText(const QString &text)
{
    const QString wanted = text.trimmed();
    if (m_filter == wanted) return;
    m_filter = wanted;
    m_scrollY = 0;
    rebuildLayouts();
    // Enter opens the first hit: mark it, so it shows which one that is.
    m_markedId = m_filter.isEmpty() || m_layouts.isEmpty() ? -1 : m_layouts.first().threadId;
    update();
}

void ThreadsPainter::setCountMuted(bool on)
{
    if (m_countMuted == on) return;
    m_countMuted = on;
    update();
}

void ThreadsPainter::setHoldOrder(bool hold)
{
    if (m_holdOrder == hold) return;
    m_holdOrder = hold;
    if (!hold) rebuildLayouts();
}

void ThreadsPainter::rebuildLayouts()
{
    m_layouts.clear();
    const int count = m_model ? m_model->rowCount() : 0;
    QVector<int> wanted;
    QHash<int, int> rowOf;
    for (int i = 0; i < count; ++i) {
        const QModelIndex idx = m_model->index(i);
        const int id = idx.data(ThreadListModel::IsAllMessagesRole).toBool()
            ? 0 : idx.data(ThreadListModel::ThreadIdRole).toInt();
        wanted.append(id);
        rowOf.insert(id, i);
    }
    const bool hold = m_holdOrder || (isVisible() && underMouse());
    m_order = talq::topicorder::held(m_order, wanted, hold);
    m_orderHeld = m_order != wanted;

    for (int id : std::as_const(m_order)) {
        const QModelIndex idx = m_model->index(rowOf.value(id));
        ThreadLayout tl;
        tl.threadId = id;
        tl.isAllMessages = id == 0;
        tl.title = tl.isAllMessages ? tr("Main chat") : idx.data(ThreadListModel::TitleRole).toString();
        if (tl.title.isEmpty()) tl.title = tr("Thread %1").arg(id);
        if (!m_filter.isEmpty() && !tl.title.contains(m_filter, Qt::CaseInsensitive))
            continue;
        const talq::TopicTitle parts = tl.isAllMessages ? talq::TopicTitle{ {}, tl.title }
                                                        : talq::splitTopicTitle(tl.title);
        tl.icon = parts.icon;
        tl.name = parts.name;
        tl.timeString = PainterTheme::formatRelativeTime(idx.data(ThreadListModel::LastActivityRole).toLongLong());
        tl.previewText = PainterTheme::formatPreviewText(idx.data(ThreadListModel::LastAuthorRole).toString(),
                                                         idx.data(ThreadListModel::LastMessageRole).toString());
        tl.iconColor = idx.data(ThreadListModel::IconColorRole).toInt();
        tl.unreadCount = idx.data(ThreadListModel::UnreadCountRole).toInt();
        tl.notificationLevel = tl.isAllMessages ? 0 : idx.data(ThreadListModel::NotificationLevelRole).toInt();
        m_layouts.append(tl);
    }
    m_pressedRow = -1;   // it names a row, and the rows are new
    clampScroll();
    update();
}

void ThreadsPainter::clampScroll()
{
    m_scrollY = qBound(0.0, m_scrollY, qMax(0.0, qreal(contentHeight() - height())));
}

void ThreadsPainter::reveal(int row)
{
    const qreal top = row * RowHeight;
    if (top < m_scrollY) m_scrollY = top;
    else if (top + RowHeight > m_scrollY + height()) m_scrollY = top + RowHeight - height();
    clampScroll();
}

int ThreadsPainter::rowAtY(qreal y) const
{
    if (y < 0 || y >= height()) return -1;
    const int row = int((y + m_scrollY) / RowHeight);
    return row < m_layouts.size() ? row : -1;
}

void ThreadsPainter::moveMark(int delta)
{
    if (m_layouts.isEmpty()) return;
    int at = -1;
    for (int i = 0; i < m_layouts.size(); ++i)
        if (m_layouts[i].threadId == m_markedId) at = i;
    if (at < 0) {
        // The first press starts from the open topic.
        for (int i = 0; i < m_layouts.size(); ++i)
            if (m_layouts[i].threadId == m_selectedThreadId) at = i;
    }
    at = qBound(0, at < 0 ? (delta > 0 ? 0 : rowCount() - 1) : at + delta, rowCount() - 1);
    m_markedId = m_layouts[at].threadId;
    reveal(at);
    update();
}

void ThreadsPainter::openMarked()
{
    for (const ThreadLayout &tl : std::as_const(m_layouts)) {
        if (tl.threadId != m_markedId) continue;
        const int id = tl.threadId;        // a copy: the slot can rebuild the rows
        const QString title = tl.title;
        emit threadClicked(id, title);
        return;
    }
}

void ThreadsPainter::clearMark()
{
    m_markedId = -1;
    update();
}

// ── Input ──────────────────────────────────────────────

void ThreadsPainter::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    clampScroll();
}

// From the top, where the topics with something new are, unless the open one is further down.
void ThreadsPainter::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    m_scrollY = 0;
    revealSelected();
}

void ThreadsPainter::wheelEvent(QWheelEvent *event)
{
    // A touchpad says how many pixels; a wheel only its notches.
    const qreal dy = !event->pixelDelta().isNull() ? event->pixelDelta().y()
                                                   : event->angleDelta().y() / 120.0 * RowHeight;
    m_scrollY -= dy;
    clampScroll();
    m_hoveredRow = rowAtY(event->position().y());
    update();
    event->accept();
}

void ThreadsPainter::mousePressEvent(QMouseEvent *event)
{
    event->accept();
    if (event->button() != Qt::LeftButton) return;
    const QRectF thumb = thumbRect();
    if (!thumb.isEmpty() && event->position().x() >= thumb.left() - 4) {
        const qreal y = event->position().y();
        m_thumbGrab = y >= thumb.top() && y <= thumb.bottom() ? y - thumb.top() : thumb.height() / 2;
        mouseMoveEvent(event);
        return;
    }
    m_pressedRow = rowAtY(event->position().y());
}

void ThreadsPainter::mouseMoveEvent(QMouseEvent *event)
{
    if (m_thumbGrab < 0) { QWidget::mouseMoveEvent(event); return; }
    const qreal track = height() - thumbRect().height();
    if (track > 0)
        m_scrollY = (event->position().y() - m_thumbGrab) / track * (contentHeight() - height());
    clampScroll();
    update();
}

void ThreadsPainter::mouseReleaseEvent(QMouseEvent *event)
{
    event->accept();
    if (event->button() != Qt::LeftButton) return;
    if (m_thumbGrab >= 0) { m_thumbGrab = -1; return; }
    // Opened on release, over the row that was pressed.
    const int row = rowAtY(event->position().y());
    const bool same = row >= 0 && row == m_pressedRow;
    m_pressedRow = -1;
    if (!same) return;
    const int id = m_layouts[row].threadId;
    const QString title = m_layouts[row].title;
    emit threadClicked(id, title);
}

void ThreadsPainter::contextMenuEvent(QContextMenuEvent *event)
{
    const int row = rowAtY(event->pos().y());
    if (row < 0) return;
    const int id = m_layouts[row].threadId;
    const QString title = m_layouts[row].title;
    emit menuRequested(id, title, event->globalPos());
}

bool ThreadsPainter::event(QEvent *e)
{
    switch (e->type()) {
    case QEvent::ToolTip: {
        auto *he = static_cast<QHelpEvent *>(e);
        const int row = rowAtY(he->pos().y());
        // A topic's title is typed by whoever started it; a tooltip is rich text.
        if (row >= 0 && m_layouts[row].nameElided && m_layouts[row].nameRect.contains(he->pos()))
            QToolTip::showText(he->globalPos(), talq::plainTooltipHtml(m_layouts[row].title), this);
        else
            QToolTip::hideText();
        return true;
    }
    case QEvent::HoverMove: {
        const int row = rowAtY(static_cast<QHoverEvent *>(e)->position().y());
        if (row != m_hoveredRow) {
            m_hoveredRow = row;
            setCursor(row >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
            update();
        }
        return true;
    }
    case QEvent::HoverLeave:
        m_hoveredRow = -1;
        setCursor(Qt::ArrowCursor);
        update();
        break;
    case QEvent::Leave:
        // The order that waited for the pointer to go.
        if (m_orderHeld && !m_holdOrder) rebuildLayouts();
        break;
    default:
        break;
    }
    return QWidget::event(e);
}

// ── Painting ───────────────────────────────────────────

void ThreadsPainter::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing | QPainter::SmoothPixmapTransform);
    // One step off the chat list beside it, so the two lists read as two.
    p.fillRect(rect(), m_theme.bgSecondary);

    if (m_layouts.isEmpty()) {
        paintEmptyState(&p);
        return;
    }
    for (int i = qMax(0, int(m_scrollY / RowHeight)); i < m_layouts.size(); ++i) {
        if (i * RowHeight - m_scrollY > height()) break;
        paintRow(&p, m_layouts[i], i);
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

void ThreadsPainter::paintRow(QPainter *p, const ThreadLayout &tl, int row)
{
    const qreal top = row * RowHeight - m_scrollY;
    const qreal w = width();
    const bool selected = tl.threadId == m_selectedThreadId;
    const bool marked = tl.threadId == m_markedId && m_markedId >= 0;
    const bool silenced = tl.notificationLevel == 3;
    const bool mentionsOnly = tl.notificationLevel == 2;
    const bool loud = tl.unreadCount > 0 && !silenced;

    if (selected)                  p->fillRect(QRectF(0, top, w, RowHeight), m_theme.accentSoft);
    else if (row == m_hoveredRow)  p->fillRect(QRectF(0, top, w, RowHeight), mid(m_theme.bgSecondary, m_theme.bgSelected));
    if (marked) {
        p->setBrush(Qt::NoBrush);
        p->setPen(QPen(m_theme.accentText, 1.5));
        p->drawRoundedRect(QRectF(4, top + 2, w - 8, RowHeight - 4),
                           PainterTheme::radiusControl, PainterTheme::radiusControl);
    }

    // The mark: the title's own emoji, or a "#" in the topic's colour. Never on a tile: that is a chat's picture.
    const QRectF tile(PainterTheme::spacingNormal, top + (RowHeight - IconSize) / 2.0, IconSize, IconSize);
    QFont iconFont = font();
    if (!tl.icon.isEmpty()) {
        iconFont.setPixelSize(16);
        p->setFont(iconFont);
        p->setPen(m_theme.textPrimary);
        p->drawText(tile, Qt::AlignCenter, tl.icon);
    } else {
        if (tl.isAllMessages)
            iconFont.setFamilies({ QStringLiteral("Segoe Fluent Icons"), QStringLiteral("Segoe MDL2 Assets") });
        else
            iconFont.setWeight(QFont::DemiBold);
        iconFont.setPixelSize(16);
        p->setFont(iconFont);
        p->setPen(tl.isAllMessages ? m_theme.textSecondary
                                   : PainterTheme::readableOn(PainterTheme::topicColor(tl.iconColor),
                                                              selected ? m_theme.accentSoft : m_theme.bgSecondary));
        p->drawText(tile, Qt::AlignCenter, tl.isAllMessages ? QStringLiteral("\uE8F2") : QStringLiteral("#"));
    }

    if (w < 130) return;   // sliding in or out: no room for words yet

    const qreal left = tile.right() + 10;
    const qreal right = w - PainterTheme::spacingNormal;
    const qreal line1 = top + 7, h1 = 20, line2 = top + 27, h2 = 18;

    // Line 1: name, the notification mark, time.
    QFont timeFont = font();
    timeFont.setPixelSize(m_theme.fontSizeTiny);
    const qreal timeW = QFontMetrics(timeFont).horizontalAdvance(tl.timeString);
    p->setFont(timeFont);
    p->setPen(loud || selected ? m_theme.textSecondary : m_theme.textTime);
    p->drawText(QRectF(right - timeW, line1, timeW, h1), Qt::AlignRight | Qt::AlignVCenter, tl.timeString);

    QFont nameFont = font();
    nameFont.setPixelSize(m_theme.fontSizeNormal);
    nameFont.setWeight(selected || loud ? QFont::DemiBold : QFont::Normal);
    const bool marks = silenced || mentionsOnly;
    const qreal nameMax = right - timeW - PainterTheme::spacingSmall - left - (marks ? 18 : 0);
    const QFontMetrics nameFm(nameFont);
    const QString shown = nameFm.elidedText(tl.name, Qt::ElideRight, int(nameMax));
    tl.nameRect = QRectF(left, line1, nameMax, h1);
    tl.nameElided = shown != tl.name;
    p->setFont(nameFont);
    p->setPen(silenced && !selected ? m_theme.textSecondary : m_theme.textPrimary);
    p->drawText(tl.nameRect, Qt::AlignLeft | Qt::AlignVCenter, shown);
    if (marks) {
        const QRectF at(left + nameFm.horizontalAdvance(shown) + 5, line1 + 3, 14, 14);
        if (silenced) {
            p->drawPixmap(at.topLeft(), talq::mutedBellPixmap(m_theme.textSecondary, 14, devicePixelRatioF()));
        } else {
            QFont atFont = font();
            atFont.setPixelSize(12);
            atFont.setWeight(QFont::DemiBold);
            p->setFont(atFont);
            p->setPen(m_theme.textSecondary);
            p->drawText(at, Qt::AlignCenter, QStringLiteral("@"));
        }
    }

    // Line 2: the last message, the unread count.
    qreal previewRight = right;
    if (tl.unreadCount > 0) {
        const QString count = tl.unreadCount > 99 ? QStringLiteral("99+") : QString::number(tl.unreadCount);
        QFont badgeFont = font();
        badgeFont.setPixelSize(PainterTheme::badgeFontSize);
        badgeFont.setWeight(QFont::DemiBold);
        const qreal bh = PainterTheme::badgeHeight;
        const qreal bw = qMax(bh, QFontMetrics(badgeFont).horizontalAdvance(count) + 10.0);
        const QRectF badge(right - bw, line2, bw, bh);
        const QColor bfill = silenced && !m_countMuted ? m_theme.mutedBadge : m_theme.unreadBadge;
        p->setPen(Qt::NoPen);
        p->setBrush(bfill);
        p->drawRoundedRect(badge, bh / 2, bh / 2);
        p->setFont(badgeFont);
        p->setPen(m_theme.inkOn(bfill));
        p->drawText(badge, Qt::AlignCenter, count);
        previewRight = badge.left() - PainterTheme::spacingSmall;
    }
    QFont previewFont = font();
    previewFont.setPixelSize(m_theme.fontSizeSmall);
    p->setFont(previewFont);
    p->setPen(m_theme.textSecondary);
    EmojiTextRenderer::drawElided(p, QRectF(left, line2, previewRight - left, h2), tl.previewText, Qt::ElideRight);
}

void ThreadsPainter::paintEmptyState(QPainter *p)
{
    if (m_filter.isEmpty()) return;   // a chat without topics never shows this list
    QFont f = font();
    f.setPixelSize(m_theme.fontSizeSmall);
    p->setFont(f);
    p->setPen(m_theme.textSecondary);
    p->drawText(rect().adjusted(16, 16, -16, 0), Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap,
                tr("No topic with that name"));
}

QRectF ThreadsPainter::thumbRect() const
{
    const qreal content = contentHeight(), view = height();
    if (content <= view) return {};
    const qreal h = qMax(28.0, view / content * view);
    return QRectF(width() - 6, m_scrollY / (content - view) * (view - h), 4, h);
}
