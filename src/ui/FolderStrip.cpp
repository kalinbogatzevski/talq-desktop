#include "FolderStrip.h"

#include "core/TooltipText.h"
#include "painter/SidebarPainter.h"

#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QHelpEvent>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QToolTip>
#include <QWheelEvent>

FolderStrip::FolderStrip(QWidget *parent) : QWidget(parent)
{
    setMouseTracking(true);
    setAcceptDrops(true);
    setCursor(Qt::PointingHandCursor);
    setAccessibleName(tr("Folders"));
}

void FolderStrip::setTheme(PainterTheme::Theme t)
{
    m_theme = PainterTheme(t);
    update();
}

void FolderStrip::setItems(const QVector<Item> &items, const QString &shown, const QString &openIn)
{
    m_items = items;
    m_shown = shown;
    m_openIn = openIn;
    if (m_hovered >= m_items.size()) m_hovered = -1;
    scrollTo(m_scroll);
    update();
}

int FolderStrip::itemAt(const QPointF &pos) const
{
    const int y = int(pos.y()) + m_scroll - kTop;
    if (y < 0 || pos.x() < 0 || pos.x() >= width()) return -1;
    const int i = y / kItemHeight;
    return i < m_items.size() ? i : -1;
}

void FolderStrip::scrollTo(int y)
{
    m_scroll = qBound(0, y, qMax(0, 2 * kTop + int(m_items.size()) * kItemHeight - height()));
}

// A name that does not fit is broken once, at a space; what is still too long ends in "…".
static QString inTwoLines(const QString &name, const QFontMetrics &fm, int width)
{
    if (fm.horizontalAdvance(name) <= width) return name;
    int at = -1;
    for (int i = name.indexOf(QLatin1Char(' ')); i > 0; i = name.indexOf(QLatin1Char(' '), i + 1))
        if (at < 0 || fm.horizontalAdvance(name.left(i)) <= width) at = i;
    if (at < 0) return fm.elidedText(name, Qt::ElideRight, width);
    return fm.elidedText(name.left(at), Qt::ElideRight, width) + QLatin1Char('\n')
         + fm.elidedText(name.mid(at + 1), Qt::ElideRight, width);
}

void FolderStrip::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), m_theme.bgPrimary);
    p.fillRect(QRect(width() - 1, 0, 1, height()), m_theme.divider);

    QFont glyphs;
    glyphs.setFamilies({ QStringLiteral("Segoe Fluent Icons"), QStringLiteral("Segoe MDL2 Assets") });
    glyphs.setPixelSize(22);
    QFont names = font();
    names.setPixelSize(11);
    QFont counts = font();
    counts.setPixelSize(PainterTheme::badgeFontSize);
    counts.setWeight(QFont::DemiBold);

    for (int i = 0; i < m_items.size(); ++i) {
        const Item &it = m_items[i];
        const QRectF box(5, kTop + i * kItemHeight - m_scroll, width() - 11, kItemHeight - 4);
        if (box.bottom() < 0 || box.top() > height()) continue;
        const bool on = it.id == m_shown;
        if (on || i == m_hovered || i == m_dropOn) {
            p.setPen(i == m_dropOn ? QPen(m_theme.accentText, 1.5) : QPen(Qt::NoPen));
            p.setBrush(on ? m_theme.accentSoft : m_theme.bgHover);
            p.drawRoundedRect(box, PainterTheme::radiusControl, PainterTheme::radiusControl);
        }
        if (!on && it.id == m_openIn && m_shown != QLatin1String(SidebarPainter::kAllChats)) {
            // The open chat is in here while another folder is looked through: the line it has in the list.
            p.setPen(Qt::NoPen);
            p.setBrush(m_theme.accent);
            p.drawRoundedRect(QRectF(0, box.top() + box.height() * 0.25, 3, box.height() * 0.5), 2, 2);
        }
        const QColor ink = on ? m_theme.accentSoftInk : m_theme.textSecondary;
        const QRectF icon(box.center().x() - 13, box.top() + 5, 26, 26);
        p.setPen(ink);
        p.setFont(glyphs);
        p.drawText(icon, Qt::AlignCenter, it.glyph);

        if (on) names.setWeight(QFont::DemiBold);
        else    names.setWeight(QFont::Normal);
        p.setFont(names);
        const QRectF label(box.left() + 1, icon.bottom() + 1, box.width() - 2, box.bottom() - icon.bottom() - 3);
        p.drawText(label, Qt::AlignHCenter | Qt::AlignTop, inTwoLines(it.name, QFontMetrics(names), int(label.width())));

        const bool loud = talq::rollupShowsBadge(it.unread);
        const int n = loud ? it.unread.unread : it.unread.muted;
        const QString text = n > 99 ? QStringLiteral("99+") : QString::number(n);
        if (loud && !it.unread.mention) {
            // A sum is no call for attention of its own: the chats in it have the filled counts. On "All" it would
            // only repeat them once more.
            if (it.id != QLatin1String(SidebarPainter::kAllChats)) {
                p.setFont(counts);
                p.setPen(on ? m_theme.accentSoftInk : m_theme.accentText);
                p.drawText(QRectF(icon.right() + 1, icon.top() - 2, 24, 14), Qt::AlignLeft | Qt::AlignVCenter, text);
            }
        } else if (!loud && talq::rollupShowsMuted(it.unread)) {
            if (it.id != QLatin1String(SidebarPainter::kAllChats)) {
                p.setFont(names);
                p.setPen(m_theme.textSecondary);
                p.drawText(QRectF(icon.right() + 1, icon.top() - 2, 24, 14), Qt::AlignLeft | Qt::AlignVCenter, text);
            }
        } else if (loud) {
            // Somebody asks for you: that one is filled here too.
            const QColor fill = it.unread.directMention ? m_theme.danger : m_theme.amber;
            const qreal h = PainterTheme::badgeHeight, w = qMax(h, QFontMetrics(counts).horizontalAdvance(text) + 9.0);
            const QRectF pill(qMin(icon.right() - 5, box.right() - w - 1), box.top() + 3, w, h);
            // Ringed in its ground, so it reads on the icon.
            p.setPen(Qt::NoPen);
            p.setBrush(on ? m_theme.accentSoft : i == m_hovered ? m_theme.bgHover : m_theme.bgPrimary);
            p.drawRoundedRect(pill.adjusted(-1.5, -1.5, 1.5, 1.5), h / 2 + 1.5, h / 2 + 1.5);
            p.setBrush(fill);
            p.drawRoundedRect(pill, h / 2, h / 2);
            p.setPen(m_theme.inkOn(fill));
            p.setFont(counts);
            p.drawText(pill, Qt::AlignCenter, text);
        }
    }
}

void FolderStrip::mouseMoveEvent(QMouseEvent *e)
{
    const int at = itemAt(e->position());
    if (at != m_hovered) {
        m_hovered = at;
        update();
    }
}

void FolderStrip::leaveEvent(QEvent *)
{
    m_hovered = -1;
    update();
}

void FolderStrip::mousePressEvent(QMouseEvent *e)
{
    m_pressed = itemAt(e->position());
}

void FolderStrip::mouseReleaseEvent(QMouseEvent *e)
{
    const int at = itemAt(e->position());
    const int from = std::exchange(m_pressed, -1);
    if (at < 0 || at != from) return;
    const QString id = m_items[at].id;      // the answer may replace m_items
    if (e->button() == Qt::LeftButton)
        emit picked(id);
    else if (e->button() == Qt::RightButton && talq::isFolderId(id))
        emit menuRequested(id, e->globalPosition().x(), e->globalPosition().y());
}

void FolderStrip::wheelEvent(QWheelEvent *e)
{
    const int before = m_scroll;
    scrollTo(m_scroll - (e->pixelDelta().isNull() ? e->angleDelta().y() / 2 : e->pixelDelta().y()));
    if (m_scroll != before) update();
    e->accept();
}

void FolderStrip::resizeEvent(QResizeEvent *)
{
    scrollTo(m_scroll);
}

bool FolderStrip::event(QEvent *e)
{
    if (e->type() == QEvent::ToolTip) {
        auto *he = static_cast<QHelpEvent *>(e);
        const int at = itemAt(he->pos());
        if (at < 0) QToolTip::hideText();
        // A name is what the user typed, and a tooltip is rich text.
        else        QToolTip::showText(he->globalPos(), talq::plainTooltipHtml(m_items[at].name), this);
        return true;
    }
    return QWidget::event(e);
}

void FolderStrip::dragEnterEvent(QDragEnterEvent *e)
{
    if (e->mimeData()->hasFormat(QLatin1String(SidebarPainter::kConversationMime))) e->acceptProposedAction();
    else e->ignore();
}

void FolderStrip::dragMoveEvent(QDragMoveEvent *e)
{
    const int at = itemAt(e->position());
    const int on = at >= 0 && m_items[at].id != QLatin1String(SidebarPainter::kAllChats) ? at : -1;
    if (on != m_dropOn) {
        m_dropOn = on;
        update();
    }
    // Accepted also between the folders: Windows delivers no drop after a move that was refused.
    e->acceptProposedAction();
}

void FolderStrip::dragLeaveEvent(QDragLeaveEvent *e)
{
    m_dropOn = -1;
    update();
    e->accept();
}

void FolderStrip::dropEvent(QDropEvent *e)
{
    const int on = std::exchange(m_dropOn, -1);
    update();
    const QString token = QString::fromUtf8(e->mimeData()->data(QLatin1String(SidebarPainter::kConversationMime)));
    if (on < 0 || on >= m_items.size() || token.isEmpty()) {
        e->ignore();
        return;
    }
    const QString id = m_items[on].id;
    e->acceptProposedAction();
    emit dropped(token, id);
}
