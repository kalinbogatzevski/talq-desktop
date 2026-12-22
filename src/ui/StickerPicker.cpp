#include "ui/StickerPicker.h"

#include "core/StickerStore.h"
#include "painter/VectorIcons.h"

#include <QAbstractButton>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QVBoxLayout>
#include <QWheelEvent>

using talq::stickers::Store;

namespace {

constexpr int kColumns = 4, kCell = 92, kTab = 42;

QColor wash(const QPalette &pal, qreal a)
{
    QColor c = pal.color(QPalette::Highlight);
    c.setAlphaF(float(a));
    return c;
}

// A set's names come from whoever made it. Qt reads a tooltip that looks like HTML as HTML, pictures and all, so they
// are escaped, inside a tag that makes the escapes readable.
QString plainTip(const QString &name) { return QStringLiteral("<span>%1</span>").arg(name.toHtmlEscaped()); }

const QString kAdd = QStringLiteral("+");   // the page of sets to add; no set can be called that

// A picture that can be clicked: a sticker, or a set's tab (its first sticker; an empty key is the clock of "used last",
// kAdd a plus).
class PictureButton : public QAbstractButton
{
public:
    PictureButton(const QString &key, int side, int picture, QWidget *parent) : QAbstractButton(parent), m_key(key), m_picture(picture)
    {
        setFixedSize(side, side);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFocusPolicy(Qt::TabFocus);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        p.setPen(Qt::NoPen);
        if (isChecked() || underMouse() || isDown()) {
            p.setBrush(wash(palette(), isChecked() ? 0.24 : 0.14));
            p.drawRoundedRect(rect().adjusted(1, 1, -1, -1), 10, 10);
        }
        const qreal side = isDown() ? m_picture - 4 : m_picture;
        const QRectF r((width() - side) / 2.0, (height() - side) / 2.0, side, side);
        if (m_key == kAdd) {
            p.setPen(QPen(palette().color(QPalette::WindowText), 1.7, Qt::SolidLine, Qt::RoundCap));
            const qreal arm = side * 0.27;
            p.drawLine(r.center() - QPointF(arm, 0), r.center() + QPointF(arm, 0));
            p.drawLine(r.center() - QPointF(0, arm), r.center() + QPointF(0, arm));
        } else if (m_key.isEmpty()) {
            const QRectF c = r.adjusted(4, 4, -4, -4);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(palette().color(QPalette::WindowText), 1.7, Qt::SolidLine, Qt::RoundCap));
            p.drawEllipse(c);
            p.drawLine(c.center(), c.center() - QPointF(0, c.height() * 0.3));
            p.drawLine(c.center(), c.center() + QPointF(c.width() * 0.22, 0));
        } else {
            const QPixmap pm = Store::instance().pixmap(m_key, qRound(m_picture * devicePixelRatioF()));
            p.drawPixmap(r, pm, QRectF(pm.rect()));
        }
        if (hasFocus()) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(palette().color(QPalette::Highlight), 2));
            p.drawRoundedRect(QRectF(rect()).adjusted(1.5, 1.5, -1.5, -1.5), 10, 10);
        }
    }

private:
    QString m_key;
    int m_picture;
};

} // namespace

StickerPicker::StickerPicker(QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("stickerPicker"));
    setAccessibleName(tr("Stickers"));
    setAttribute(Qt::WA_TranslucentBackground);
    setFixedSize(kColumns * kCell + 34, 430);
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 10, 10);
    root->setSpacing(6);
    auto *top = new QHBoxLayout;
    top->setSpacing(4);
    root->addLayout(top);
    m_tabScroll = new QScrollArea(this);
    m_tabScroll->setFixedHeight(kTab);
    m_tabScroll->setFrameShape(QFrame::NoFrame);
    m_tabScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_tabScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_tabScroll->setFocusPolicy(Qt::NoFocus);
    m_tabScroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; }"));
    m_tabScroll->viewport()->installEventFilter(this);
    top->addWidget(m_tabScroll, 1);
    m_add = new PictureButton(kAdd, kTab, 32, this);
    m_add->setCheckable(true);
    m_add->setToolTip(tr("Add stickers"));
    m_add->setAccessibleName(tr("Add stickers"));
    connect(m_add, &QAbstractButton::clicked, this, [this]() {
        showSet(kAdd);
        Store::instance().askCollection();
    });
    top->addWidget(m_add);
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
    connect(&Store::instance(), &Store::offersChanged, this, [this]() { if (isVisible() && m_current == kAdd) showSet(kAdd); });
}

// More tabs than fit: the wheel moves them.
bool StickerPicker::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::Wheel && watched == m_tabScroll->viewport()) {
        const QPoint by = static_cast<QWheelEvent *>(event)->angleDelta();
        auto *bar = m_tabScroll->horizontalScrollBar();
        bar->setValue(bar->value() - (by.y() ? by.y() : by.x()) / 2);
        return true;
    }
    return QWidget::eventFilter(watched, event);
}

void StickerPicker::refresh()
{
    const auto sets = Store::instance().pickerSets();
    const QStringList used = Store::instance().recent();
    bool there = m_chosen && (m_current.isEmpty() ? !used.isEmpty() : isVisible() && m_current == kAdd);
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

    m_add->setChecked(id == kAdd);
    const int was = m_tabScroll->horizontalScrollBar()->value();
    auto *row = new QWidget;
    row->setStyleSheet(QStringLiteral("background: transparent;"));
    auto *tabs = new QHBoxLayout(row);
    tabs->setContentsMargins(0, 0, 0, 0);
    tabs->setSpacing(4);
    QWidget *current = nullptr;
    const auto tab = [&](const QString &key, const QString &set, const QString &name) {
        auto *b = new PictureButton(key, kTab, 32, row);
        if (set == m_current) current = b;
        b->setCheckable(true);
        b->setChecked(set == m_current);
        b->setToolTip(plainTip(name));
        b->setAccessibleName(name);
        connect(b, &QAbstractButton::clicked, this, [this, set]() { showSet(set); });
        tabs->addWidget(b);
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
    row->adjustSize();
    m_tabScroll->setWidget(row);
    m_tabScroll->horizontalScrollBar()->setValue(was);
    if (current) m_tabScroll->ensureWidgetVisible(current, 20, 0);

    if (id == kAdd) {
        m_name->setText(tr("Add stickers"));
        showOffers();
        return;
    }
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
        b->setToolTip(plainTip(k->name));
        b->setAccessibleName(k->name);
        connect(b, &QAbstractButton::clicked, this, [this, key]() { emit picked(key); });
        grid->addWidget(b, n / kColumns, n % kColumns);
        ++n;
    }
    grid->setRowStretch(n / kColumns + 1, 1);
    grid->setColumnStretch(kColumns, 1);
    m_scroll->setWidget(host);
    m_scroll->verticalScrollBar()->setValue(0);
}

// The public sets, each with a few of its stickers and a button.
void StickerPicker::showOffers()
{
    auto &store = Store::instance();
    const int at = m_scroll->verticalScrollBar()->value();
    auto *host = new QWidget;
    host->setObjectName(QStringLiteral("stickerOffers"));
    host->setStyleSheet(QStringLiteral("#stickerOffers { background: transparent; }"));
    auto *list = new QVBoxLayout(host);
    list->setContentsMargins(0, 2, 8, 0);
    list->setSpacing(14);
    const auto line = [&](const QString &text) {
        auto *l = new QLabel(text, host);
        l->setTextFormat(Qt::PlainText);
        l->setWordWrap(true);
        l->setProperty("role", "secondary");
        list->addWidget(l);
    };
    using C = Store::Collection;
    if (store.collection() == C::Asking && store.offers().isEmpty()) line(tr("Loading…"));
    if (store.collection() == C::Failed) line(tr("The sticker collection can't be reached right now."));
    if (store.collection() == C::Here && store.offers().isEmpty()) line(tr("There are no other stickers right now."));
    for (const auto &f : store.offers()) {
        auto *box = new QVBoxLayout;
        box->setSpacing(2);
        auto *head = new QHBoxLayout;
        auto *words = new QVBoxLayout;
        words->setSpacing(0);
        auto *name = new QLabel(f.name, host);
        name->setTextFormat(Qt::PlainText);
        QFont bold = name->font();
        bold.setWeight(QFont::DemiBold);
        name->setFont(bold);
        words->addWidget(name);
        auto *by = new QLabel(f.author.isEmpty() ? tr("%1 stickers").arg(f.count) : tr("%1 stickers by %2").arg(f.count).arg(f.author), host);
        by->setTextFormat(Qt::PlainText);
        by->setProperty("role", "secondary");
        words->addWidget(by);
        head->addLayout(words, 1);
        const bool added = store.isAdded(f.id), coming = store.isComing(f.id);
        auto *b = new QPushButton(coming ? tr("Adding…") : added ? tr("Remove") : tr("Add"), host);
        b->setProperty("variant", added ? "ghost" : "primary");
        b->setEnabled(!coming);
        b->setCursor(Qt::PointingHandCursor);
        b->setAccessibleName(added ? tr("Remove %1").arg(f.name) : tr("Add %1").arg(f.name));
        connect(b, &QAbstractButton::clicked, this, [id = f.id, added]() {
            added ? Store::instance().removeSet(id) : Store::instance().addSet(id);
        });
        head->addWidget(b, 0, Qt::AlignVCenter);
        box->addLayout(head);
        auto *pictures = new QHBoxLayout;
        pictures->setSpacing(0);
        for (const QString &k : f.show) {
            auto *p = new PictureButton(f.id + QLatin1Char('/') + k, kCell - 2, 78, host);
            p->setAttribute(Qt::WA_TransparentForMouseEvents);   // to look at, not to send
            p->setFocusPolicy(Qt::NoFocus);
            pictures->addWidget(p);
        }
        pictures->addStretch();
        box->addLayout(pictures);
        list->addLayout(box);
    }
    list->addStretch();
    m_scroll->setWidget(host);
    m_scroll->verticalScrollBar()->setValue(at);
}

void StickerPicker::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(palette().color(QPalette::Mid));
    p.setBrush(palette().color(QPalette::Window));
    p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 12, 12);
}
