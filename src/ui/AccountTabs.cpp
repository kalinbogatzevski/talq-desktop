#include "ui/AccountTabs.h"

#include "core/TooltipText.h"

#include <QHelpEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QToolTip>

#include <utility>

namespace {
constexpr qreal kChip = 26, kGap = 6, kPad = 9, kDot = 8, kLeft = 14;
}

AccountTabs::AccountTabs(QWidget *parent) : QWidget(parent)
{
    setFixedHeight(kHeight);
    setMouseTracking(true);
    setAccessibleName(tr("Accounts"));
}

void AccountTabs::setTheme(PainterTheme::Theme t)
{
    m_theme = PainterTheme(t);
    update();
}

void AccountTabs::setItems(const QVector<Item> &items, bool all)
{
    // New numbers come at any time, between a press and its release too.
    bool same = items.size() == m_items.size();
    for (int i = 0; same && i < items.size(); ++i) same = items[i].account.slot == m_items[i].account.slot;
    if (!same) m_pressed = m_hovered = -1;
    m_items = items;
    m_all = all;
    update();
}

QFont AccountTabs::nameFont() const
{
    QFont f = font();
    f.setPixelSize(12);
    return f;
}

QFont AccountTabs::countFont() const
{
    QFont f = font();
    f.setPixelSize(PainterTheme::badgeFontSize);
    f.setWeight(QFont::DemiBold);
    return f;
}

QVector<AccountTabs::Tab> AccountTabs::layoutTabs() const
{
    const QFontMetricsF names(nameFont()), counts(countFont());
    QVector<Tab> tabs;
    tabs.append({ {}, tr("All"), {} });
    for (const Item &it : m_items) {
        const int n = it.account.unread;
        tabs.append({ {}, it.name, it.account.refused ? QStringLiteral("!") : n > 99 ? QStringLiteral("99+")
                                                      : n > 0 ? QString::number(n) : QString() });
    }
    // What a tab needs besides its name; the names share the rest, a short one leaving its part to the others.
    const auto fixed = [&](int i) {
        return 2 * kPad + (i ? kDot + 5 : 0) + (tabs[i].count.isEmpty() ? 0 : counts.horizontalAdvance(tabs[i].count) + 6);
    };
    qreal room = width() - 2 * kLeft - (tabs.size() - 1) * kGap;
    for (int i = 0; i < tabs.size(); ++i) room -= fixed(i);
    QVector<qreal> want;
    for (const Tab &t : std::as_const(tabs)) want.append(names.horizontalAdvance(t.text) + 1);
    QVector<int> open;
    for (int i = 0; i < tabs.size(); ++i) open.append(i);
    QVector<qreal> got(tabs.size(), 0);
    while (!open.isEmpty()) {
        const qreal share = qMax<qreal>(0, room / open.size());
        QVector<int> rest;
        for (int i : std::as_const(open)) {
            if (want[i] <= share) { got[i] = want[i]; room -= want[i]; }
            else                  rest.append(i);
        }
        if (rest.size() == open.size()) {
            for (int i : std::as_const(rest)) got[i] = share;
            break;
        }
        open = rest;
    }
    qreal x = kLeft;
    for (int i = 0; i < tabs.size(); ++i) {
        const qreal w = fixed(i) + got[i];
        tabs[i].box = QRectF(x, (kHeight - kChip) / 2 - 2, w, kChip);
        tabs[i].text = names.elidedText(tabs[i].text, Qt::ElideRight, got[i]);
        x += w + kGap;
    }
    return tabs;
}

int AccountTabs::at(const QPointF &pos) const
{
    const QVector<Tab> tabs = layoutTabs();
    for (int i = 0; i < tabs.size(); ++i)
        if (tabs[i].box.adjusted(-kGap / 2, -4, kGap / 2, 4).contains(pos)) return i;
    return -1;
}

bool AccountTabs::chosen(int tab) const
{
    return tab == 0 ? m_all : !m_all && m_items[tab - 1].account.shown;
}

bool AccountTabs::event(QEvent *e)
{
    if (e->type() == QEvent::ToolTip) {
        auto *help = static_cast<QHelpEvent *>(e);
        const int i = at(help->pos());
        if (i < 0) QToolTip::hideText();
        else       QToolTip::showText(help->globalPos(), i ? talq::plainTooltipHtml(m_items[i - 1].account.tip)
                                                           : tr("The chats of all accounts"), this);
        return true;
    }
    return QWidget::event(e);
}

void AccountTabs::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QVector<Tab> tabs = layoutTabs();
    for (int i = 0; i < tabs.size(); ++i) {
        const bool on = chosen(i);
        const QRectF box = tabs[i].box;
        p.setPen(on ? QPen(m_theme.accentText, 1) : Qt::NoPen);
        p.setBrush(on ? m_theme.accentSoft : i == m_hovered ? m_theme.bgHover : m_theme.bgSurface);
        p.drawRoundedRect(on ? box.adjusted(0.5, 0.5, -0.5, -0.5) : box, kChip / 2, kChip / 2);
        qreal x = box.left() + kPad;
        if (i) {
            p.setPen(Qt::NoPen);
            p.setBrush(AccountStrip::hue(i - 1));
            p.drawRoundedRect(QRectF(x, box.center().y() - kDot / 2, kDot, kDot), 2.5, 2.5);
            x += kDot + 5;
        }
        qreal right = box.right() - kPad;
        if (!tabs[i].count.isEmpty()) {
            const bool refused = m_items[i - 1].account.refused;
            p.setFont(countFont());
            p.setPen(refused ? PainterTheme::readableOn(m_theme.danger, m_theme.bgSurface) : m_theme.accentText);
            p.drawText(QRectF(box.left(), box.top(), right - box.left(), box.height()), Qt::AlignRight | Qt::AlignVCenter,
                       tabs[i].count);
            right -= QFontMetricsF(countFont()).horizontalAdvance(tabs[i].count) + 6;
        }
        p.setFont(nameFont());
        p.setPen(on ? m_theme.textPrimary : m_theme.textSecondary);
        p.drawText(QRectF(x, box.top(), right - x + 1, box.height()), Qt::AlignLeft | Qt::AlignVCenter, tabs[i].text);
    }
}

void AccountTabs::mouseMoveEvent(QMouseEvent *e)
{
    const int i = at(e->position());
    if (i == m_hovered) return;
    m_hovered = i;
    setCursor(i >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
}

void AccountTabs::leaveEvent(QEvent *)
{
    m_hovered = -1;
    update();
}

void AccountTabs::mousePressEvent(QMouseEvent *e)
{
    m_pressed = at(e->position());
}

void AccountTabs::mouseReleaseEvent(QMouseEvent *e)
{
    const int i = at(e->position());
    const int from = std::exchange(m_pressed, -1);
    if (e->button() == Qt::RightButton) {
        emit menuWanted(e->globalPosition().toPoint());
        return;
    }
    if (e->button() != Qt::LeftButton || i < 0 || i != from) return;
    if (i == 0) emit allPicked();
    else        emit picked(QString(m_items[i - 1].account.slot));   // a copy: the answer may replace m_items
}
