#include "ui/StickerPicker.h"

#include "core/StickerStore.h"
#include "ui/StickerButton.h"
#include "ui/StickerPreview.h"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>
#include <QVBoxLayout>

using talq::stickers::Store;
using namespace talq::stickerui;

namespace {

constexpr int kColumns = 4, kCell = 92, kTab = 42, kTabGap = 4, kTabsInRow = 8;

} // namespace

StickerPicker::StickerPicker(QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("stickerPicker"));
    setAccessibleName(tr("Stickers"));
    setAttribute(Qt::WA_TranslucentBackground);
    setFixedSize(kColumns * kCell + 34, 460);
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 10, 10);
    root->setSpacing(6);
    m_tabScroll = new QScrollArea(this);
    m_tabScroll->setFrameShape(QFrame::NoFrame);
    m_tabScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_tabScroll->setFocusPolicy(Qt::NoFocus);
    m_tabScroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; }"));
    root->addWidget(m_tabScroll);
    m_name = new QLabel(this);
    m_name->setTextFormat(Qt::PlainText);
    QFont f = m_name->font();
    f.setWeight(QFont::DemiBold);
    m_name->setFont(f);
    root->addWidget(m_name);
    m_scroll = new QScrollArea(this);
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setFocusPolicy(Qt::NoFocus);
    m_scroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; }"));
    root->addWidget(m_scroll, 1);
    // A set that comes while the picker is open shows at once.
    connect(&Store::instance(), &Store::changed, this, [this]() { if (isVisible()) refresh(); });
    m_rest = new QTimer(this);
    m_rest->setSingleShot(true);
    m_rest->setInterval(350);
    connect(m_rest, &QTimer::timeout, this, &StickerPicker::showLarge);
}

// The mouse rests on a sticker (or the keyboard stands on it): it shows large beside the picker.
bool StickerPicker::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::Enter || event->type() == QEvent::FocusIn) {
        m_over = watched->property("sticker").toString();
        // One is up already: the next one takes its place at once.
        if (m_large && m_large->isVisible()) showLarge();
        else m_rest->start();
    } else if (event->type() == QEvent::Leave || event->type() == QEvent::FocusOut) {
        if (m_over == watched->property("sticker").toString()) {
            m_over.clear();
            m_rest->stop();
            // Not at once: on its way to the neighbour the mouse crosses the gap between them.
            QTimer::singleShot(80, this, [this]() { if (m_over.isEmpty()) showLarge(); });
        }
    }
    return QWidget::eventFilter(watched, event);
}

void StickerPicker::hideEvent(QHideEvent *e)
{
    m_rest->stop();
    if (m_large) m_large->hide();
    QWidget::hideEvent(e);
}

void StickerPicker::showLarge()
{
    if (m_over.isEmpty() || !isVisible()) {
        if (m_large) m_large->hide();
        return;
    }
    if (!m_large) m_large = new StickerPreview(this);
    m_large->setSticker(m_over);
    // Left of the picker, or right of it where there is no room.
    const QRect room = screen()->availableGeometry();
    const QPoint at = mapToGlobal(QPoint(0, 0));
    int x = at.x() - m_large->width() - 8;
    if (x < room.left()) x = at.x() + width() + 8;
    m_large->move(x, qBound(room.top(), at.y() + (height() - m_large->height()) / 2, room.bottom() - m_large->height()));
    m_large->show();
}

void StickerPicker::refresh()
{
    const auto sets = Store::instance().pickerSets();
    const QStringList used = Store::instance().recent();
    bool there = m_chosen && (m_current.isEmpty() ? !used.isEmpty() : false);
    for (const auto &s : sets) there |= m_chosen && s.id == m_current;
    if (!there) m_current = used.isEmpty() && !sets.isEmpty() ? sets.first().id : QString();
    showSet(m_current);
}

void StickerPicker::showSet(const QString &id)
{
    m_current = id;
    m_chosen = true;
    auto &store = Store::instance();
    const QStringList used = store.recent();

    const int was = m_tabScroll->verticalScrollBar()->value();
    auto *row = new QWidget;
    row->setStyleSheet(QStringLiteral("background: transparent;"));
    // They wrap: every set is in sight, nothing has to be scrolled sideways.
    auto *tabs = new QGridLayout(row);
    tabs->setContentsMargins(0, 0, 0, 0);
    tabs->setSpacing(kTabGap);
    int place = 0;
    QWidget *current = nullptr;
    const auto tab = [&](const QString &key, const QString &set, const QString &name) {
        auto *b = new PictureButton(key, kTab, 32, row);
        if (set == m_current) current = b;
        b->setCheckable(set != kAdd);
        b->setChecked(set == m_current);
        b->setToolTip(QStringLiteral("<span>%1</span>").arg(name.toHtmlEscaped()));   // whoever made the set wrote it
        b->setAccessibleName(name);
        connect(b, &QAbstractButton::clicked, this, [this, set]() {
            if (set == kAdd) emit browse();
            else showSet(set);
        });
        tabs->addWidget(b, place / kTabsInRow, place % kTabsInRow);
        ++place;
    };
    if (!used.isEmpty()) tab(QString(), QString(), tr("Recent"));
    QStringList keys = used;
    m_name->setText(tr("Recent"));
    for (const auto &s : store.pickerSets()) {
        tab(s.id + QLatin1Char('/') + s.stickers.first().id, s.id, s.name);
        if (s.id != id) continue;
        m_name->setText(s.name);
        keys.clear();
        for (const auto &k : s.stickers) keys << s.id + QLatin1Char('/') + k.id;
    }
    tab(kAdd, kAdd, tr("More stickers"));
    row->adjustSize();
    turnPage(m_tabScroll, row);
    // Three rows at most; the few who have more scroll up and down.
    const int rows = qMin(3, (place + kTabsInRow - 1) / kTabsInRow);
    m_tabScroll->setFixedHeight(rows * (kTab + kTabGap) - kTabGap);
    m_tabScroll->verticalScrollBar()->setValue(was);
    if (current) m_tabScroll->ensureWidgetVisible(current, 0, 0);

    auto *host = new QWidget;
    host->setStyleSheet(QStringLiteral("background: transparent;"));
    auto *grid = new QGridLayout(host);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(0);
    int n = 0;
    for (const QString &key : std::as_const(keys)) {
        const auto *k = store.find(key);
        if (!k) continue;
        auto *b = new PictureButton(key, kCell, 80, host);
        b->setAccessibleName(k->name);
        b->setProperty("sticker", key);
        b->installEventFilter(this);
        connect(b, &QAbstractButton::clicked, this, [this, key]() { emit picked(key); });
        grid->addWidget(b, n / kColumns, n % kColumns);
        ++n;
    }
    grid->setRowStretch(n / kColumns + 1, 1);
    grid->setColumnStretch(kColumns, 1);
    turnPage(m_scroll, host);
    m_scroll->verticalScrollBar()->setValue(0);
}

void StickerPicker::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(palette().color(QPalette::Mid));
    p.setBrush(palette().color(QPalette::Window));
    p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 12, 12);
}
