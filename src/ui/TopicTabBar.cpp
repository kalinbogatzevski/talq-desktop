#include "TopicTabBar.h"

#include "ui/HoverTip.h"
#include "core/TopicOrder.h"
#include "core/TopicTitle.h"
#include "core/TooltipText.h"
#include "models/ThreadListModel.h"
#include "ui/TopicMarks.h"
#include "ui/TopicMenu.h"

#include <QAbstractItemModel>
#include <QEvent>
#include <QFont>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QResizeEvent>

namespace {
struct Pal {
    QString accent, onAccent, barBg, chipBg, border, ink, inkDim, hoverBg, accentSoft, accentSoftInk, unreadBadge, badgeInk,
            mutedBadge, mutedBadgeInk;
};
// bug 10 — source chip colors DIRECTLY from PainterTheme tokens (the single
// source of truth every other chrome widget uses), NOT from the QApplication
// QPalette. The old QPalette path stringified roles with HexRgb (dropping
// alpha) and relied on stylesheet-polished palette propagation, which made the
// labels collapse to #000000 in the light (Paper) theme — black, unreadable.
Pal pal(PainterTheme::Theme t)
{
    const PainterTheme th(t, 1.0);
    auto n = [](const QColor &c){ return c.name(QColor::HexRgb); };
    // Pre-blend the accent at low strength over the bar background → a calm,
    // solid tint (no alpha needed in the stylesheet). Used for the SELECTED
    // chip so it reads as "active" without a loud saturated fill.
    auto blend = [](const QColor &fg, const QColor &bg, double a) {
        return QColor(int(fg.red()   * a + bg.red()   * (1 - a)),
                      int(fg.green() * a + bg.green() * (1 - a)),
                      int(fg.blue()  * a + bg.blue()  * (1 - a)));
    };
    return { n(th.accent),         // accent (selected chip TEXT + border now)
             n(th.controlInk),     // on-accent ink (legacy; unused by the calm style)
             n(th.bgSecondary),    // bar background
             n(th.bgSurface),      // unselected chip background
             n(th.divider),        // border
             n(th.textPrimary),    // hover text
             n(th.textSecondary),  // unselected chip TEXT — was black in light theme
             n(th.bgHover),        // hover background
             n(th.accentSoft),     // calm selected tint — now a PainterTheme token
             n(th.accentSoftInk),  // and the ink that actually reads on it
             n(th.unreadBadge),    // unread-badge fill, same token as SidebarPainter
             n(th.inkOn(th.unreadBadge)),   // its ink: scored per theme, as the sidebar badge
             n(th.mutedBadge),              // a muted topic's count: the sidebar's grey count
             n(th.inkOn(th.mutedBadge)) };
}

} // namespace

TopicTabBar::TopicTabBar(QWidget *parent)
    : QWidget(parent)
{
    setFixedHeight(48);
    applyBarChrome();

    // [General] [topic...] as many as fit | [+] [15 topics  3 new v]. Nothing scrolls sideways: what does
    // not fit is in the list the button opens (TopicListPanel).
    auto *outer = new QHBoxLayout(this);
    outer->setContentsMargins(14, 0, 12, 0);
    outer->setSpacing(6);
    m_row = new QWidget(this);
    m_row->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    outer->addWidget(m_row, 1);

    m_addBtn = new QPushButton(this);
    m_addBtn->setCursor(Qt::PointingHandCursor);
    m_addBtn->setFocusPolicy(Qt::NoFocus);
    m_addBtn->setToolTip(tr("New topic"));
    m_addBtn->setAccessibleName(tr("New topic"));
    new talq::HoverTip(m_addBtn);
    connect(m_addBtn, &QPushButton::clicked, this, &TopicTabBar::newTopicRequested);
    outer->addWidget(m_addBtn, 0, Qt::AlignVCenter);

    m_listBtn = new QPushButton(this);
    m_listBtn->setObjectName(QStringLiteral("topicListButton"));
    m_listBtn->setCursor(Qt::PointingHandCursor);
    m_listBtn->setFocusPolicy(Qt::NoFocus);
    m_listBtn->setToolTip(tr("All topics (Ctrl+T)"));
    new talq::HoverTip(m_listBtn);
    connect(m_listBtn, &QPushButton::clicked, this, &TopicTabBar::listRequested);
    outer->addWidget(m_listBtn, 0, Qt::AlignVCenter);

    auto *listLay = new QHBoxLayout(m_listBtn);
    listLay->setContentsMargins(12, 0, 10, 0);
    listLay->setSpacing(8);
    m_listLabel = new QLabel(m_listBtn);
    m_listNews  = new QLabel(m_listBtn);
    m_listNews->setObjectName(QStringLiteral("topicNewsCount"));
    m_listNews->setFixedHeight(PainterTheme::badgeHeight);
    m_listNews->setAlignment(Qt::AlignCenter);
    m_listArrow = new QLabel(QStringLiteral("\uE70D"), m_listBtn);   // ChevronDown
    for (QLabel *l : {m_listLabel, m_listNews, m_listArrow}) {
        l->setAttribute(Qt::WA_TransparentForMouseEvents);
        listLay->addWidget(l, 0, Qt::AlignVCenter);
    }

    hide();
}

void TopicTabBar::applyBarChrome()
{
    setAttribute(Qt::WA_StyledBackground);
    const Pal c = pal(m_themeId);
    setStyleSheet(QStringLiteral(
        "TopicTabBar { background: %1; border-bottom: 1px solid %2; }").arg(c.barBg, c.border));
}

void TopicTabBar::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    // ApplicationPaletteChange only — PaletteChange recurses via setStyleSheet.
    if (e->type() == QEvent::ApplicationPaletteChange
        || e->type() == QEvent::ThemeChange) {
        applyBarChrome();
        rebuild();
    }
}

void TopicTabBar::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    layoutChips();
}

// The chips stand still while the pointer is over them: a message that arrives as you aim must not
// put another topic under the click. The new order waits until the pointer leaves.
void TopicTabBar::leaveEvent(QEvent *e)
{
    QWidget::leaveEvent(e);
    if (m_orderHeld)
        rebuild();
}

void TopicTabBar::setModel(ThreadListModel *model)
{
    if (m_model == model) return;
    if (m_model) disconnect(m_model, nullptr, this, nullptr);
    m_model = model;
    if (m_model) {
        connect(m_model, &QAbstractItemModel::modelReset,    this, &TopicTabBar::rebuild);
        connect(m_model, &QAbstractItemModel::rowsInserted,  this, &TopicTabBar::rebuild);
        connect(m_model, &QAbstractItemModel::rowsRemoved,   this, &TopicTabBar::rebuild);
        connect(m_model, &QAbstractItemModel::dataChanged,   this, &TopicTabBar::rebuild);
        // Report a partial topic delete (some messages couldn't be removed).
        connect(m_model, &ThreadListModel::topicDeleteFinished, this,
                [this](int, int deleted, int failed) {
            if (failed <= 0)
                return;
            QMessageBox box(QMessageBox::Information, tr("Delete topic"),
                tr("Deleted %1 message(s); %2 could not be deleted. You can "
                   "only delete your own messages (within the edit window), "
                   "or others' if you moderate this conversation.")
                   .arg(deleted).arg(failed),
                QMessageBox::Ok, this);
            box.exec();
        });
    }
    rebuild();
}

void TopicTabBar::setSelectedThreadId(int threadId)
{
    if (m_selectedThreadId == threadId) return;
    m_selectedThreadId = threadId;
    rebuild();
}

void TopicTabBar::setTheme(PainterTheme::Theme t)
{
    if (m_themeId == t) return;   // first call from a default-constructed bar still applies
    m_themeId = t;
    applyBarChrome();
    rebuild();
}

void TopicTabBar::setCountMuted(bool on)
{
    if (m_countMuted == on) return;
    m_countMuted = on;
    rebuild();
}

QPushButton *TopicTabBar::makeChip(const QString &label, const QString &title, int threadId,
                                   int unreadCount, bool active, int notifLevel)
{
    auto *b = new QPushButton(m_row);
    const bool hasUnread = unreadCount > 0;
    // Only a real topic has a level of its own. Never (3) is the silenced topic;
    // mentions only (2) is half silenced. Both are marked, so the strip tells you
    // which topics will not pop up, and a silenced one is quiet: no loud unread style.
    const bool silenced     = threadId > 0 && notifLevel == 3;
    const bool mentionsOnly = threadId > 0 && notifLevel == 2;
    const bool marked       = silenced || mentionsOnly;
    // Every topic with unread shows its number. A silenced one's is grey, as the sidebar's
    // muted count, unless muted topics are counted: then it is the unread colour.
    const bool showCount    = hasUnread;
    const bool greyCount    = silenced && !m_countMuted;

    // The unread count lives INSIDE the chip, after the title: one object per
    // topic, so the count can never be read as belonging to the neighbouring
    // chip. The capsule sits in the chip's right padding, inset kCountInset
    // from the chip edge on every side the height allows, so its round ends
    // nest inside the chip's (radius 16 around radius 9).
    constexpr int kChipH = 32, kCountInset = 7, kTitleGap = 8, kMaxTitleWidth = 190;
    const QString countStr = unreadCount > 99 ? QStringLiteral("99+")
                                               : QString::number(unreadCount);
    QFont badgeFont;
    badgeFont.setPixelSize(PainterTheme::badgeFontSize);
    badgeFont.setWeight(QFont::DemiBold);
    const int badgeW = qMax(PainterTheme::badgeHeight,
                            QFontMetrics(badgeFont).horizontalAdvance(countStr) + 10);
    constexpr int kMarkW = 14, kMarkGap = 6, kMarkEdge = 12;
    const int padRight = marked
        ? kTitleGap + kMarkW + (showCount ? kMarkGap + badgeW + kCountInset : kMarkEdge)
        : (showCount ? kTitleGap + badgeW + kCountInset : 16);
    // Three chip states, each distinct at a glance:
    //   open   — accent tint + accent border (the only tinted chip: where you are)
    //   unread — the plain chip, but a full-ink SemiBold title plus the count
    //            (the count carries the signal; the weight means unread never
    //            rests on colour alone)
    //   read   — the plain chip, dimmed ink, regular weight
    // Unread chips used to share the open chip's tint and border, which left
    // the open topic indistinguishable from every topic with news.
    // A long name is cut, so one topic cannot take the whole bar; the tooltip has all of it.
    QFont chipFont = font();
    chipFont.setPixelSize(13);
    chipFont.setWeight(QFont::DemiBold);
    const QString shown = QFontMetrics(chipFont).elidedText(label, Qt::ElideRight, kMaxTitleWidth);
    const bool cut = shown != label;
    b->setText(QString(shown).replace(QLatin1Char('&'), QLatin1String("&&")));   // not a shortcut mark
    b->setAccessibleName(title);
    b->setCursor(Qt::PointingHandCursor);
    b->setFixedHeight(kChipH);
    b->setFocusPolicy(Qt::NoFocus);
    const Pal c = pal(m_themeId);
    QString css = active
        ? QStringLiteral(
            // Calm selected style: a soft accent TINT fill + accent-coloured
            // text + a 1px accent border. Clearly "active" without the loud
            // solid-accent fill that read as too aggressive.
            "QPushButton { background: %1; color: %2; border: 1px solid %3;"
            "  border-radius: 16px; padding: 6px %PAD%px 6px 16px; font-size: 13px;"
            "  font-weight: 600; letter-spacing: 0.1px; }"
            "QPushButton:hover { background: %1; }"
          ).arg(c.accentSoft, c.accentSoftInk, c.accent)
        : (hasUnread && !silenced)
        ? QStringLiteral(
            "QPushButton { background: %1; color: %2; border: 1px solid %3;"
            "  border-radius: 16px; padding: 6px %PAD%px 6px 16px; font-size: 13px;"
            "  font-weight: 600; letter-spacing: 0.1px; }"
            "QPushButton:hover { background: %4; border-color: %5; }"
          ).arg(c.chipBg, c.ink, c.border, c.hoverBg, c.accent)
        : QStringLiteral(
            "QPushButton { background: %1; color: %2; border: 1px solid %3;"
            "  border-radius: 16px; padding: 6px %PAD%px 6px 16px; font-size: 13px;"
            "  font-weight: 500; letter-spacing: 0.1px; }"
            "QPushButton:hover { background: %4; color: %5; border-color: %6; }"
          ).arg(c.chipBg, c.inkDim, c.border, c.hoverBg, c.ink, c.accent);
    b->setStyleSheet(css.replace(QStringLiteral("%PAD%"), QString::number(padRight)));
    connect(b, &QPushButton::clicked, this, [this, threadId, title]() {
        if (threadId == 0) emit allMessagesSelected();
        else               emit threadSelected(threadId, title);
    });

    b->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(b, &QPushButton::customContextMenuRequested, this,
            [this, b, threadId, title](const QPoint &pos) {
        talq::showTopicMenu(this, m_model, threadId, title, m_threadsCapable, b->mapToGlobal(pos),
                            [this]() { emit subscribedTopicsRequested(); });
    });

    QStringList tips;
    if (cut)    tips << title;
    if (marked) tips << (silenced ? tr("Notifications are off for this topic")
                                  : tr("Only mentions notify you in this topic"));
    if (!tips.isEmpty())
        b->setToolTip(talq::plainTooltipHtml(tips.join(QLatin1Char('\n'))));
    if (!showCount && !marked)
        return b;

    // The mark: a slashed bell (notifications off) or "@" (mentions only), in the
    // chip's own ink. Transparent to the mouse like the count, so a click on it is
    // a click on the topic and the chip's tooltip shows over it.
    QLabel *mark = nullptr;
    if (marked) {
        const QColor markInk(active ? c.accentSoftInk : c.inkDim);
        mark = new QLabel(b);
        mark->setObjectName(QStringLiteral("topicNotifMark"));
        mark->setAttribute(Qt::WA_TransparentForMouseEvents);
        mark->setFixedSize(kMarkW, kMarkW);
        mark->setAlignment(Qt::AlignCenter);
        if (silenced) {
            mark->setPixmap(talq::mutedBellPixmap(markInk, kMarkW, b->devicePixelRatioF()));
        } else {
            QFont f;
            f.setPixelSize(13);
            f.setWeight(QFont::Bold);
            mark->setFont(f);
            mark->setText(QStringLiteral("@"));
            mark->setStyleSheet(QStringLiteral("QLabel { color: %1; background: transparent; }")
                                    .arg(markInk.name(QColor::HexRgb)));
        }
        mark->setAccessibleName(silenced ? tr("Notifications off") : tr("Mentions only"));
    }

    if (!showCount) {
        auto *innerMark = new QHBoxLayout(b);
        innerMark->setContentsMargins(0, 0, kMarkEdge, 0);
        innerMark->setSpacing(0);
        innerMark->addStretch(1);
        innerMark->addWidget(mark, 0, Qt::AlignVCenter);
        return b;
    }

    // The count capsule: the same pill as SidebarPainter::paintUnreadBadge
    // (PainterTheme::badgeHeight, demibold, unreadBadge fill with its scored
    // ink), laid inside the chip's right padding. Transparent to the mouse, so
    // a click or right-click on the count is a click on the topic.
    auto *badge = new QLabel(countStr, b);
    badge->setObjectName(QStringLiteral("topicUnreadCount"));
    badge->setAttribute(Qt::WA_TransparentForMouseEvents);
    badge->setFont(badgeFont);
    badge->setAlignment(Qt::AlignCenter);
    badge->setFixedSize(badgeW, PainterTheme::badgeHeight);
    // A silenced topic's count is the grey pill: the number is there, it just does
    // not call for you.
    badge->setStyleSheet(QStringLiteral("QLabel { background: %1; color: %2; border-radius: %3px; }")
              .arg(greyCount ? c.mutedBadge : c.unreadBadge,
                   greyCount ? c.mutedBadgeInk : c.badgeInk)
              .arg(PainterTheme::badgeHeight / 2));
    badge->setAccessibleName(greyCount ? tr("%n unread, muted", nullptr, unreadCount)
                                       : tr("%n unread", nullptr, unreadCount));

    auto *inner = new QHBoxLayout(b);
    inner->setContentsMargins(0, 0, kCountInset, 0);
    inner->setSpacing(marked ? kMarkGap : 0);
    inner->addStretch(1);
    if (mark)
        inner->addWidget(mark, 0, Qt::AlignVCenter);
    inner->addWidget(badge, 0, Qt::AlignVCenter);
    return b;
}

void TopicTabBar::rebuild()
{
    for (const Chip &c : std::as_const(m_chips)) {
        c.button->hide();
        c.button->deleteLater();
    }
    m_chips.clear();

    const Pal c = pal(m_themeId);
    const int rows = m_model ? m_model->rowCount() : 0;

    // No topics yet: the bar is only the way to start the first one.
    const bool any = rows > 0;
    m_listBtn->setVisible(rows > 1);
    m_addBtn->setText(any ? QStringLiteral("+") : tr("+ New topic"));
    m_addBtn->setMinimumSize(0, 0);
    m_addBtn->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
    if (any) m_addBtn->setFixedSize(28, 28);
    else     m_addBtn->setFixedHeight(28);
    const QString addLooks = QStringLiteral(
        "QPushButton { background: transparent; color: %1; border: 1px dashed %1;"
        "  border-radius: 14px; padding: 0 %3px; font-size: %4px; font-weight: 600; }"
        "QPushButton:hover { background: %2; }")
        .arg(c.accent, c.hoverBg).arg(any ? 0 : 14).arg(any ? 15 : 12);
    if (m_addBtn->styleSheet() != addLooks) m_addBtn->setStyleSheet(addLooks);
    if (!any) {
        m_order.clear();
        m_orderHeld = false;
        return;
    }

    // The model's order, or the one on screen while the pointer is over the bar.
    QVector<int> wanted;
    QHash<int, int> rowOf;
    int news = 0;
    for (int i = 0; i < rows; ++i) {
        const QModelIndex idx = m_model->index(i);
        const bool general = idx.data(ThreadListModel::IsAllMessagesRole).toBool();
        const int id = general ? 0 : idx.data(ThreadListModel::ThreadIdRole).toInt();
        wanted.append(id);
        rowOf.insert(id, i);
        if (idx.data(ThreadListModel::UnreadCountRole).toInt() > 0
            && (general || m_countMuted
                || idx.data(ThreadListModel::NotificationLevelRole).toInt() != 3))
            ++news;
    }
    const QVector<int> shown = talq::topicorder::held(m_order, wanted, underMouse());
    m_orderHeld = shown != wanted;
    m_order = shown;

    for (int id : shown) {
        const QModelIndex idx = m_model->index(rowOf.value(id));
        const int unread = idx.data(ThreadListModel::UnreadCountRole).toInt();
        const bool active = m_selectedThreadId == id;
        // The messages that are in no topic. "General" until 1.11.0, which read like one more topic.
        QString title = id == 0 ? tr("Main chat") : idx.data(ThreadListModel::TitleRole).toString();
        if (title.isEmpty()) title = tr("Thread %1").arg(id);
        const QString label = id == 0 ? QStringLiteral("\u2605  ") + title : talq::topicLabel(title);
        const int level = id == 0 ? 0 : idx.data(ThreadListModel::NotificationLevelRole).toInt();
        QPushButton *chip = makeChip(label, title, id, unread, active, level);
        m_chips.append({ id, chip, chip->sizeHint().width(), chip->text() });
    }

    m_listLabel->setText(rows == 2 ? tr("1 topic") : tr("%1 topics").arg(rows - 1));
    m_listLabel->setStyleSheet(QStringLiteral(
        "QLabel { color: %1; background: transparent; font-size: 13px; font-weight: 600; }").arg(c.ink));
    m_listNews->setVisible(news > 0);
    m_listNews->setText(tr("%1 new").arg(news));
    m_listNews->setStyleSheet(QStringLiteral(
        "QLabel { background: %1; color: %2; border-radius: %3px; padding: 0 7px;"
        "  font-size: 11px; font-weight: 600; }")
        .arg(c.unreadBadge, c.badgeInk).arg(PainterTheme::badgeHeight / 2));
    m_listArrow->setStyleSheet(QStringLiteral(
        "QLabel { color: %1; background: transparent; font-size: 9px;"
        "  font-family: 'Segoe Fluent Icons','Segoe MDL2 Assets','Segoe UI Symbol'; }").arg(c.inkDim));
    m_listBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; border: 1px solid %2; border-radius: 8px; }"
        "QPushButton:hover { background: %3; border-color: %4; }")
        .arg(c.chipBg, c.border, c.hoverBg, c.accent));
    m_listBtn->setAccessibleName(m_listLabel->text()
        + (news > 0 ? QStringLiteral(", ") + m_listNews->text() : QString()));
    m_listBtn->setFixedSize(m_listBtn->layout()->sizeHint().width(), 32);

    if (layout()) layout()->activate();
    layoutChips();
}

// Places the chips that fit, from the left. The open topic is always among them: when its own place
// is past the edge it takes the last one. The others are hidden; the list has them all.
void TopicTabBar::layoutChips()
{
    if (m_chips.isEmpty()) return;
    constexpr int kGap = 6;
    const int avail = m_row->width();
    QVector<int> widths;
    int open = -1;
    for (int i = 0; i < m_chips.size(); ++i) {
        widths.append(m_chips[i].width);
        if (m_chips[i].threadId == m_selectedThreadId) open = i;
    }
    const QVector<int> fit = talq::topicorder::fitting(widths, avail, kGap, open);
    int x = 0;
    for (int i : fit) {
        // Not even the open topic fits a very narrow bar: its name is cut to what there is.
        const int w = qMin(widths[i], qMax(0, avail - x));
        QFont f = font();
        f.setPixelSize(13);
        f.setWeight(QFont::DemiBold);
        const QFontMetrics fm(f);
        const QString &full = m_chips[i].text;
        const QString fits = w == widths[i] ? full
            : fm.elidedText(full, Qt::ElideRight, fm.horizontalAdvance(full) - (widths[i] - w));
        if (m_chips[i].button->text() != fits)
            m_chips[i].button->setText(fits);
        m_chips[i].button->setGeometry(x, (m_row->height() - 32) / 2, w, 32);
        x += widths[i] + kGap;
    }
    for (int i = 0; i < m_chips.size(); ++i) {
        const bool on = fit.contains(i);
        if (!on) m_chips[i].button->resize(widths[i], 32);
        m_chips[i].button->setVisible(on);
    }
}

QRect TopicTabBar::listButtonGlobalRect() const
{
    return QRect(m_listBtn->mapToGlobal(QPoint(0, 0)), m_listBtn->size());
}
