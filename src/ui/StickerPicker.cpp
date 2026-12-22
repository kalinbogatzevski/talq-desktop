#include "ui/StickerPicker.h"

#include "core/StickerStore.h"
#include "painter/VectorIcons.h"

#include <QAbstractButton>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QScrollArea>
#include <QScrollBar>
#include <QVBoxLayout>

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

// A picture that can be clicked: a sticker, or a set's tab (its first sticker; an empty key is the clock of "used last").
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
        if (m_key.isEmpty()) {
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
    m_tabs = new QHBoxLayout;
    m_tabs->setSpacing(4);
    root->addLayout(m_tabs);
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
}

void StickerPicker::refresh()
{
    const auto &sets = Store::instance().sets();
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

    while (QLayoutItem *item = m_tabs->takeAt(0)) {
        if (item->widget()) item->widget()->deleteLater();
        delete item;
    }
    const auto tab = [this](const QString &key, const QString &set, const QString &name) {
        auto *b = new PictureButton(key, kTab, 32, this);
        b->setCheckable(true);
        b->setChecked(set == m_current);
        b->setToolTip(plainTip(name));
        b->setAccessibleName(name);
        connect(b, &QAbstractButton::clicked, this, [this, set]() { showSet(set); });
        m_tabs->addWidget(b);
    };
    if (!used.isEmpty()) tab(QString(), QString(), tr("Recent"));
    QStringList keys = used;
    m_name->setText(tr("Recent"));
    for (const auto &s : store.sets()) {
        tab(s.id + QLatin1Char('/') + s.stickers.first().id, s.id, s.name);
        if (s.id != id) continue;
        m_name->setText(s.name);
        keys.clear();
        for (const auto &k : s.stickers) keys << s.id + QLatin1Char('/') + k.id;
    }
    m_tabs->addStretch();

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

void StickerPicker::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(palette().color(QPalette::Mid));
    p.setBrush(palette().color(QPalette::Window));
    p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 12, 12);
}
