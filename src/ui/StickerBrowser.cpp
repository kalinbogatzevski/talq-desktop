#include "ui/StickerBrowser.h"

#include "core/StickerStore.h"
#include "ui/StickerButton.h"

#include <QDesktopServices>
#include <QEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

using talq::stickers::Store;
using namespace talq::stickerui;

namespace {

constexpr int kSide = 116, kLarge = 300;

// A set in the list: its first sticker, its name, how many there are.
class SetRow : public QAbstractButton
{
public:
    SetRow(const QString &key, const QString &name, int count, bool current, QWidget *parent)
        : QAbstractButton(parent), m_key(key), m_count(count)
    {
        setText(name);
        setAccessibleName(name);
        setCheckable(true);
        setChecked(current);
        setFixedHeight(48);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFocusPolicy(Qt::TabFocus);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        if (isChecked() || underMouse() || hasFocus()) {
            p.setPen(hasFocus() ? QPen(palette().color(QPalette::Highlight), 2) : QPen(Qt::NoPen));
            p.setBrush(wash(palette(), isChecked() ? 0.24 : 0.12));
            p.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), 10, 10);
        }
        const QPixmap pm = Store::instance().pixmap(m_key, qRound(36 * devicePixelRatioF()));
        if (!pm.isNull()) p.drawPixmap(QRectF(8, 6, 36, 36), pm, QRectF(pm.rect()));
        const QString n = QString::number(m_count);
        const int nw = p.fontMetrics().horizontalAdvance(n);
        QColor soft = palette().color(QPalette::WindowText);
        soft.setAlphaF(0.72f);
        p.setPen(soft);
        p.drawText(QRect(width() - nw - 12, 0, nw + 2, height()), Qt::AlignVCenter | Qt::AlignRight, n);
        p.setPen(palette().color(QPalette::WindowText));
        const QRect at(54, 0, width() - 54 - nw - 22, height());
        p.drawText(at, Qt::AlignVCenter | Qt::AlignLeft, p.fontMetrics().elidedText(text(), Qt::ElideRight, at.width()));
    }

private:
    QString m_key;
    int m_count;
};

QScrollArea *area(QWidget *parent)
{
    auto *s = new QScrollArea(parent);
    s->setWidgetResizable(true);
    s->setFrameShape(QFrame::NoFrame);
    s->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    s->setFocusPolicy(Qt::NoFocus);
    s->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; }"));
    return s;
}

QWidget *page()
{
    auto *w = new QWidget;
    w->setObjectName(QStringLiteral("stickerPage"));
    w->setStyleSheet(QStringLiteral("#stickerPage { background: transparent; }"));
    return w;
}

QLabel *soft(const QString &text, QWidget *parent)
{
    auto *l = new QLabel(text, parent);
    l->setTextFormat(Qt::PlainText);
    l->setWordWrap(true);
    l->setProperty("role", "secondary");
    return l;
}

} // namespace

StickerBrowser::StickerBrowser(QWidget *parent) : QDialog(parent)
{
    setWindowTitle(tr("Stickers"));
    // The chat behind it stays the one the sticker goes to.
    setWindowModality(Qt::WindowModal);
    resize(1000, 700);
    setMinimumSize(620, 460);
    auto *all = new QHBoxLayout(this);
    all->setContentsMargins(14, 14, 14, 14);
    all->setSpacing(18);

    auto *left = new QVBoxLayout;
    left->setSpacing(8);
    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(tr("Search stickers"));
    m_search->setClearButtonEnabled(true);
    m_search->setFixedWidth(250);
    left->addWidget(m_search);
    m_list = area(this);
    m_list->setFixedWidth(250);
    left->addWidget(m_list, 1);
    auto *own = new QPushButton(tr("Make your own stickers"), this);
    own->setProperty("variant", "default");
    own->setAutoDefault(false);
    own->setCursor(Qt::PointingHandCursor);
    own->setToolTip(tr("Opens the guide in your browser"));
    connect(own, &QAbstractButton::clicked, this, []() {
        QDesktopServices::openUrl(QUrl(QStringLiteral("https://github.com/kalinbogatzevski/talq-stickers#stickers-in-talq-a-short-guide")));
    });
    left->addWidget(own);
    all->addLayout(left);

    auto *right = new QVBoxLayout;
    right->setSpacing(10);
    auto *head = new QHBoxLayout;
    auto *words = new QVBoxLayout;
    words->setSpacing(1);
    m_title = new QLabel(this);
    m_title->setTextFormat(Qt::PlainText);
    QFont f = m_title->font();
    f.setPointSizeF(f.pointSizeF() * 1.4);
    f.setWeight(QFont::DemiBold);
    m_title->setFont(f);
    words->addWidget(m_title);
    m_by = soft(QString(), this);
    words->addWidget(m_by);
    head->addLayout(words, 1);
    m_action = new QPushButton(this);
    m_action->setAutoDefault(false);
    m_action->setCursor(Qt::PointingHandCursor);
    connect(m_action, &QAbstractButton::clicked, this, [this]() {
        auto &store = Store::instance();
        store.isAdded(m_current) ? store.removeSet(m_current) : store.addSet(m_current);
    });
    head->addWidget(m_action, 0, Qt::AlignVCenter);
    right->addLayout(head);
    m_stickers = area(this);
    right->addWidget(m_stickers, 1);
    all->addLayout(right, 1);

    connect(m_search, &QLineEdit::textChanged, this, [this](const QString &t) {
        // All of the public sets, so that the search knows their stickers too; a long collection only as far as it was opened.
        const auto &offers = Store::instance().offers();
        if (!t.trimmed().isEmpty() && offers.size() <= 12)
            for (const auto &o : offers) Store::instance().bring(o.id);
        rebuild();
    });
    connect(&Store::instance(), &Store::changed, this, [this]() { if (isVisible()) rebuild(); });
    connect(&Store::instance(), &Store::offersChanged, this, [this]() { if (isVisible()) rebuild(); });
}

void StickerBrowser::start()
{
    look({});
    m_search->clear();
    show();
    raise();
    activateWindow();
    auto &store = Store::instance();
    store.refreshIfDue();
    store.askCollection();
    rebuild();
}

void StickerBrowser::leave()
{
    look({});
    done(Rejected);
}

void StickerBrowser::reject()
{
    if (m_veil) look({});
    else QDialog::reject();
}

void StickerBrowser::resizeEvent(QResizeEvent *e)
{
    QDialog::resizeEvent(e);
    if (m_veil) m_veil->setGeometry(rect());
    // After the layout has settled: the width of the right side decides how many stand in a row.
    QTimer::singleShot(0, this, [this]() {
        if (isVisible() && qMax(3, m_stickers->viewport()->width() / kSide) != m_columns) rebuildStickers();
    });
}

void StickerBrowser::rebuild()
{
    rebuildList();
    rebuildStickers();
}

void StickerBrowser::rebuildList()
{
    auto &store = Store::instance();
    const int at = m_list->verticalScrollBar()->value();
    auto *host = page();
    auto *col = new QVBoxLayout(host);
    col->setContentsMargins(0, 0, 6, 0);
    col->setSpacing(2);
    const auto &sets = store.sets();
    if (m_current.isEmpty() && !sets.isEmpty()) m_current = sets.first().id;
    const auto group = [&](const QString &name) {
        auto *l = soft(name, host);
        l->setContentsMargins(8, 8, 0, 2);
        col->addWidget(l);
    };
    const auto row = [&](const QString &id, const QString &key, const QString &name, int count) {
        auto *r = new SetRow(key, name, count, id == m_current && m_search->text().trimmed().isEmpty(), host);
        connect(r, &QAbstractButton::clicked, this, [this, id]() {
            m_current = id;
            m_search->clear();
            Store::instance().bring(id);
            rebuild();
        });
        col->addWidget(r);
    };
    const auto first = [](const talq::stickers::Set &s) { return s.id + QLatin1Char('/') + s.stickers.first().id; };
    group(tr("Yours"));
    for (const auto &s : sets)
        if (s.dir.startsWith(QLatin1Char(':')) || (s.fromCollection && store.isAdded(s.id))) row(s.id, first(s), s.name, int(s.stickers.size()));
    bool any = false;
    for (const auto &s : sets) {
        if (s.dir.startsWith(QLatin1Char(':')) || s.fromCollection) continue;
        if (!any) group(tr("From your server"));
        any = true;
        row(s.id, first(s), s.name, int(s.stickers.size()));
    }
    group(tr("More sets"));
    int more = 0;
    for (const auto &o : store.offers()) {
        if (store.isAdded(o.id) && !store.isComing(o.id)) continue;
        ++more;
        row(o.id, o.show.isEmpty() ? QString() : o.id + QLatin1Char('/') + o.show.first(), o.name, o.count);
    }
    using C = Store::Collection;
    if (!more) {
        auto *l = soft(store.collection() == C::Failed ? tr("Can't be reached right now.")
                       : store.collection() == C::Here ? tr("You have them all.") : tr("Loading…"), host);
        l->setContentsMargins(8, 0, 0, 0);
        col->addWidget(l);
    }
    col->addStretch();
    turnPage(m_list, host);
    m_list->verticalScrollBar()->setValue(at);
}

void StickerBrowser::rebuildStickers()
{
    auto &store = Store::instance();
    const QString search = m_search->text().simplified();
    const int at = m_stickers->verticalScrollBar()->value();
    QStringList keys;
    QString note;
    m_action->hide();
    if (!search.isEmpty()) {
        for (const auto &s : store.sets())
            for (const auto &k : s.stickers)
                if (k.name.contains(search, Qt::CaseInsensitive) || s.name.contains(search, Qt::CaseInsensitive)
                    || k.id.contains(search, Qt::CaseInsensitive) || k.emoji == search)
                    keys << s.id + QLatin1Char('/') + k.id;
        m_title->setText(tr("Search"));
        m_by->setText(keys.size() == 1 ? tr("1 sticker") : tr("%1 stickers").arg(keys.size()));
        if (keys.isEmpty()) note = tr("No sticker matches \"%1\".").arg(search);
    } else {
        QString name, author;
        int count = 0;
        bool open = false;
        for (const auto &o : store.offers())
            if (o.id == m_current) { name = o.name; author = o.author; count = o.count; open = true; }
        for (const auto &s : store.sets()) {
            if (s.id != m_current) continue;
            name = s.name;
            author = s.author;
            count = int(s.stickers.size());
            open = s.fromCollection;
            for (const auto &k : s.stickers) keys << s.id + QLatin1Char('/') + k.id;
        }
        m_title->setText(name);
        m_by->setText(author.isEmpty() ? tr("%1 stickers").arg(count) : tr("%1 stickers by %2").arg(count).arg(author));
        if (open) {
            const bool coming = store.isComing(m_current) && store.isBringing(m_current);
            // Added, but its pictures could not be fetched: "Add" tries again.
            const bool added = store.isAdded(m_current) && (coming || !store.isComing(m_current));
            m_action->setText(coming ? tr("Adding…") : added ? tr("Remove") : tr("Add"));
            m_action->setProperty("variant", added ? "default" : "primary");
            m_action->setEnabled(!coming);
            m_action->style()->unpolish(m_action);
            m_action->style()->polish(m_action);
            m_action->show();
        }
        if (keys.isEmpty()) note = store.isBringing(m_current) ? tr("Loading…") : tr("These stickers can't be reached right now.");
    }
    m_columns = qMax(3, m_stickers->viewport()->width() / kSide);
    auto *host = page();
    auto *grid = new QGridLayout(host);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(0);
    int n = 0;
    for (const QString &key : std::as_const(keys)) {
        auto *b = new PictureButton(key, kSide, 104, host);
        const auto *k = store.find(key);
        b->setAccessibleName(k ? k->name : QString());
        connect(b, &QAbstractButton::clicked, this, [this, key]() { look(key); });
        grid->addWidget(b, n / m_columns, n % m_columns);
        ++n;
    }
    if (!note.isEmpty()) grid->addWidget(soft(note, host), 0, 0, 1, m_columns);
    grid->setRowStretch(n / m_columns + 1, 1);
    grid->setColumnStretch(m_columns, 1);
    turnPage(m_stickers, host);
    m_stickers->verticalScrollBar()->setValue(at);
}

// The sticker large over a darkened window, with Send.
void StickerBrowser::look(const QString &key)
{
    if (m_veil) {
        m_veil->deleteLater();
        m_veil = nullptr;
    }
    const auto *s = key.isEmpty() ? nullptr : Store::instance().find(key);
    if (!s) return;
    m_veil = new QWidget(this);
    m_veil->setObjectName(QStringLiteral("stickerVeil"));
    m_veil->setAttribute(Qt::WA_StyledBackground);
    m_veil->setStyleSheet(QStringLiteral("#stickerVeil { background: rgba(0, 0, 0, 140); }"));
    m_veil->setGeometry(rect());
    m_veil->installEventFilter(this);
    auto *middle = new QVBoxLayout(m_veil);
    auto *card = new QWidget(m_veil);
    card->setObjectName(QStringLiteral("stickerCard"));
    card->setAttribute(Qt::WA_StyledBackground);
    card->setStyleSheet(QStringLiteral("#stickerCard { background: %1; border: 1px solid %2; border-radius: 16px; }")
        .arg(palette().color(QPalette::Window).name(), palette().color(QPalette::Mid).name(QColor::HexArgb)));
    middle->addWidget(card, 0, Qt::AlignCenter);
    auto *in = new QVBoxLayout(card);
    in->setContentsMargins(24, 20, 24, 20);
    in->setSpacing(10);
    auto *picture = new QLabel(card);
    picture->setFixedSize(kLarge, kLarge);
    QPixmap pm = Store::instance().pixmap(key, qRound(kLarge * devicePixelRatioF()));
    pm.setDevicePixelRatio(devicePixelRatioF());
    picture->setPixmap(pm);
    in->addWidget(picture, 0, Qt::AlignHCenter);
    auto *name = new QLabel(s->name, card);
    name->setTextFormat(Qt::PlainText);
    QFont f = name->font();
    f.setWeight(QFont::DemiBold);
    name->setFont(f);
    in->addWidget(name, 0, Qt::AlignHCenter);
    auto *buttons = new QHBoxLayout;
    buttons->addStretch();
    auto *back = new QPushButton(tr("Close"), card);
    back->setProperty("variant", "ghost");
    back->setAutoDefault(false);
    connect(back, &QAbstractButton::clicked, this, [this]() { look({}); });
    buttons->addWidget(back);
    auto *send = new QPushButton(tr("Send"), card);
    send->setProperty("variant", "primary");
    send->setDefault(true);
    connect(send, &QAbstractButton::clicked, this, [this, key]() {
        look({});
        accept();
        emit picked(key);
    });
    buttons->addWidget(send);
    buttons->addStretch();
    in->addLayout(buttons);
    m_veil->show();
    m_veil->raise();
    send->setFocus();
}

bool StickerBrowser::eventFilter(QObject *watched, QEvent *event)
{
    // A click beside the card goes back.
    if (watched == m_veil && event->type() == QEvent::MouseButtonPress) {
        look({});
        return true;
    }
    return QDialog::eventFilter(watched, event);
}
