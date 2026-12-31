#include "ui/IncomingCallCard.h"

#include <QCursor>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QVBoxLayout>

namespace {
constexpr int kWidth = 364, kPicture = 56, kPad = 22;   // kPad: 6 px of shadow and 16 of room
}

IncomingCallCard::IncomingCallCard(QWidget *parent)
    : QWidget(nullptr, Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                       | Qt::WindowDoesNotAcceptFocus | Qt::Tool)
{
    Q_UNUSED(parent);
    setObjectName(QStringLiteral("incomingCallCard"));
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);

    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(kPad, kPad + kPicture + 16, kPad, kPad);
    auto *row = new QHBoxLayout;
    row->setSpacing(8);
    const auto button = [this, row](const char *variant) {
        auto *b = new QPushButton(this);
        b->setProperty("variant", variant);
        b->setFocusPolicy(Qt::NoFocus);
        b->setCursor(Qt::PointingHandCursor);
        b->setMinimumHeight(38);
        row->addWidget(b, 1);
        return b;
    };
    m_decline = button("danger");
    m_voice = button("primary");
    m_video = button("primary");
    m_decline->setText(tr("Decline"));
    m_video->setText(tr("With video"));
    lay->addLayout(row);
    connect(m_decline, &QPushButton::clicked, this, &IncomingCallCard::declined);
    connect(m_voice, &QPushButton::clicked, this, [this]() { emit answered(false); });
    connect(m_video, &QPushButton::clicked, this, [this]() { emit answered(true); });
}

void IncomingCallCard::ring(const QString &name, const QString &id, bool group, const QString &caller, bool video,
                            const QString &account)
{
    m_name = name.isEmpty() ? tr("Call") : name;
    m_id = id;
    m_group = group;
    m_picture = QImage();
    m_line = group && !caller.isEmpty() && caller != name
                       ? (video ? tr("%1 started a video call") : tr("%1 started a call")).arg(caller)
           : group ? (video ? tr("Incoming group video call") : tr("Incoming group call"))
                   : (video ? tr("Incoming video call") : tr("Incoming call"));
    if (!account.isEmpty()) m_line += QStringLiteral("  \u00B7  ") + account;
    // One filled button: a call with video is answered with it, or by voice only.
    m_video->setVisible(video);
    m_voice->setProperty("variant", video ? "default" : "primary");
    m_voice->setText(video ? tr("Voice only") : tr("Answer"));
    setAccessibleName(m_line + QStringLiteral(": ") + m_name);
    setFixedWidth(kWidth);
    ensurePolished();
    setFixedHeight(sizeHint().height());

    // The screen in use, bottom right: where Windows shows what comes in.
    QScreen *s = QGuiApplication::screenAt(QCursor::pos());
    if (!s) s = QGuiApplication::primaryScreen();
    if (s) {
        const QRect a = s->availableGeometry();
        move(a.right() - width() - kMargin + 1, a.bottom() - height() - kMargin + 1);
    }
    show();
    raise();
    update();
}

void IncomingCallCard::setPicture(const QImage &picture)
{
    m_picture = picture;
    update();
}

void IncomingCallCard::setTheme(PainterTheme::Theme theme)
{
    m_theme = theme;
    update();
}

void IncomingCallCard::paintEvent(QPaintEvent *)
{
    const PainterTheme th(m_theme, 1.0);
    QPainter p(this);
    p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, 24));
    for (int i = 0; i < 4; ++i) p.drawRoundedRect(QRectF(rect()).adjusted(i, i + 1, -i, -i + 1), 16, 16);
    p.setBrush(th.bgSurface);
    p.setPen(QPen(th.accent, 1.5));   // it rings: the edge says so
    p.drawRoundedRect(QRectF(rect()).adjusted(6, 6, -6, -6), 14, 14);

    const QRectF pic(kPad, kPad, kPicture, kPicture);
    const qreal round = m_group ? kPicture / 4.0 : kPicture / 2.0;   // a group is a rounded square, as everywhere
    if (!m_picture.isNull()) {
        const int px = qRound(kPicture * devicePixelRatioF());
        p.drawImage(pic, PainterTheme::cropToRoundedSquare(m_picture, px, m_group ? px / 4 : px / 2));
    } else {
        const QColor fill = PainterTheme::authorColor(m_id.isEmpty() ? m_name : m_id);
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        p.drawRoundedRect(pic, round, round);
        QFont f = font();
        f.setPixelSize(24);
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(th.inkOn(fill));
        p.drawText(pic, Qt::AlignCenter, m_name.left(1).toUpper());
    }
    const QRectF words(pic.right() + 16, pic.top(), width() - kPad - pic.right() - 16, kPicture);
    QFont f = font();
    f.setPixelSize(17);
    f.setWeight(QFont::DemiBold);
    p.setFont(f);
    p.setPen(th.textPrimary);
    p.drawText(words.adjusted(0, 4, 0, -28), Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(m_name, Qt::ElideRight, int(words.width())));
    f.setPixelSize(14);
    f.setWeight(QFont::Normal);
    p.setFont(f);
    p.setPen(th.textSecondary);
    p.drawText(words.adjusted(0, 30, 0, -2), Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(m_line, Qt::ElideRight, int(words.width())));
}

void IncomingCallCard::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    // Toasts stand at the same corner of the primary screen: above the card, never over its buttons.
    emit shown(screen() == QGuiApplication::primaryScreen() ? height() + 8 : 0);
}

void IncomingCallCard::hideEvent(QHideEvent *e)
{
    QWidget::hideEvent(e);
    emit shown(0);
}
