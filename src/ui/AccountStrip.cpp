#include "ui/AccountStrip.h"

#include "core/TooltipText.h"

#include <QHelpEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QToolTip>

#include <utility>

namespace {
constexpr qreal kSide = 36;       // as the pictures beside it
constexpr qreal kTop = 9;         // in line with the headers beside it
constexpr qreal kStep = 48;

QColor over(const QColor &ground, const QColor &c, qreal share)
{
    const auto mix = [share](int g, int v) { return qRound(g + (v - g) * share); };
    return QColor(mix(ground.red(), c.red()), mix(ground.green(), c.green()), mix(ground.blue(), c.blue()));
}

void paintMark(QPainter &p, const QRectF &box, const AccountStrip::Item &item, int index, const PainterTheme &t,
               const QFont &font, const QColor &ground, bool hovered)
{
    const QColor hue = AccountStrip::hue(index);
    const QColor fill = over(ground, hue, hovered ? 0.30 : 0.18);
    const qreal radius = box.width() * 0.3;
    p.setPen(Qt::NoPen);
    p.setBrush(fill);
    p.drawRoundedRect(box, radius, radius);
    if (item.shown) {
        const qreal gap = box.width() / 12.0;
        p.setPen(QPen(t.accentText, 2));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(box.adjusted(-gap, -gap, gap, gap), radius + gap, radius + gap);
    }
    QFont f = font;
    f.setPixelSize(qRound(box.width() * (item.letters.size() > 1 ? 0.39 : 0.45)));
    f.setWeight(QFont::Bold);
    p.setFont(f);
    p.setPen(PainterTheme::readableOn(hue, fill));
    p.drawText(box, Qt::AlignCenter, item.letters);
}
} // namespace

QColor AccountStrip::hue(int index)
{
    static constexpr int order[] = { 0, 2, 4, 1, 3 };      // neighbours unlike each other
    return PainterTheme::topicColor(order[index % int(std::size(order))]);
}

AccountStrip::AccountStrip(QWidget *parent) : QWidget(parent)
{
    setFixedWidth(kWidth);
    setMouseTracking(true);
    setAccessibleName(tr("Accounts"));
}

void AccountStrip::setTheme(PainterTheme::Theme t)
{
    m_theme = PainterTheme(t);
    update();
}

void AccountStrip::setItems(const QVector<Item> &items, bool canAdd)
{
    m_items = items;
    m_canAdd = canAdd;
    m_pressed = -1;
    if (m_hovered >= count()) hover(-1);
    update();
}

QPixmap AccountStrip::mark(const Item &item, int index, const PainterTheme &theme, int side, qreal dpr)
{
    QPixmap pm(QSize(side, side) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal margin = 3.5;
    paintMark(p, QRectF(margin, margin, side - 2 * margin, side - 2 * margin), item, index, theme, theme.bodyFont(),
              theme.bgSurface, false);
    return pm;
}

QRectF AccountStrip::boxOf(int i)
{
    return QRectF((kWidth - kSide) / 2, kTop + i * kStep, kSide, kSide);
}

int AccountStrip::at(const QPointF &pos) const
{
    for (int i = 0; i < count(); ++i) {
        if (boxOf(i).adjusted(-6, -4, 6, 4).contains(pos)) return i;
    }
    return -1;
}

void AccountStrip::hover(int i)
{
    if (i == m_hovered) return;
    m_hovered = i;
    setCursor(i >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
}

bool AccountStrip::event(QEvent *e)
{
    if (e->type() == QEvent::ToolTip) {
        auto *help = static_cast<QHelpEvent *>(e);
        const int i = at(help->pos());
        if (i < 0) QToolTip::hideText();
        else       QToolTip::showText(help->globalPos(), i < m_items.size() ? talq::plainTooltipHtml(m_items[i].tip)
                                                                            : tr("Add an account"), this);
        return true;
    }
    return QWidget::event(e);
}

void AccountStrip::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), m_theme.bgPrimary);
    p.fillRect(QRect(width() - 1, 0, 1, height()), m_theme.divider);

    QFont counts = font();
    counts.setPixelSize(PainterTheme::badgeFontSize);
    counts.setWeight(QFont::DemiBold);

    for (int i = 0; i < m_items.size(); ++i) {
        const Item &it = m_items[i];
        const QRectF box = boxOf(i);
        paintMark(p, box, it, i, m_theme, font(), m_theme.bgPrimary, i == m_hovered);
        if (!it.refused && (it.shown || it.unread <= 0)) continue;   // the chats on screen have their own numbers
        const QString text = it.refused ? QStringLiteral("!") : it.unread > 99 ? QStringLiteral("99+")
                                                                              : QString::number(it.unread);
        const QColor fill = it.refused ? m_theme.danger : m_theme.accent;
        const qreal h = PainterTheme::badgeHeight;
        const qreal w = qMax(h, QFontMetrics(counts).horizontalAdvance(text) + 9.0);
        const QRectF pill(width() - 3 - w, box.top() - 5, w, h);
        p.setPen(Qt::NoPen);
        p.setBrush(m_theme.bgPrimary);       // ringed in its ground, so it reads on the mark
        p.drawRoundedRect(pill.adjusted(-1.5, -1.5, 1.5, 1.5), h / 2 + 1.5, h / 2 + 1.5);
        p.setBrush(fill);
        p.drawRoundedRect(pill, h / 2, h / 2);
        p.setPen(m_theme.inkOn(fill));
        p.setFont(counts);
        p.drawText(pill, Qt::AlignCenter, text);
    }
    if (m_canAdd) {
        const bool on = m_hovered == m_items.size();
        const QRectF box = boxOf(int(m_items.size())).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(on ? m_theme.textSecondary : m_theme.textMuted, 1, Qt::DashLine));
        p.setBrush(on ? QBrush(m_theme.bgHover) : QBrush(Qt::NoBrush));
        p.drawRoundedRect(box, 11, 11);
        QFont glyph;
        glyph.setFamilies({ QStringLiteral("Segoe Fluent Icons"), QStringLiteral("Segoe MDL2 Assets") });
        glyph.setPixelSize(13);
        p.setFont(glyph);
        p.setPen(m_theme.textSecondary);
        p.drawText(box, Qt::AlignCenter, QStringLiteral("\uE710"));
    }
}

void AccountStrip::mouseMoveEvent(QMouseEvent *e)
{
    hover(at(e->position()));
}

void AccountStrip::leaveEvent(QEvent *)
{
    hover(-1);
}

void AccountStrip::mousePressEvent(QMouseEvent *e)
{
    m_pressed = at(e->position());
}

void AccountStrip::mouseReleaseEvent(QMouseEvent *e)
{
    const int i = at(e->position());
    const int from = std::exchange(m_pressed, -1);
    if (e->button() == Qt::RightButton) {
        emit menuWanted(e->globalPosition().toPoint());
        return;
    }
    if (e->button() != Qt::LeftButton || i < 0 || i != from) return;
    if (i == m_items.size()) emit addWanted();
    else                     emit picked(QString(m_items[i].slot));   // a copy: the answer may replace m_items
}
