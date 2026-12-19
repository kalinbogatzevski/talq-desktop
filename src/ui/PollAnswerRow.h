#pragma once

#include <QCheckBox>
#include <QFontMetricsF>
#include <QKeyEvent>
#include <QPainter>
#include <QPainterPath>
#include <QRadioButton>
#include <QTextLayout>
#include <QVariantAnimation>

#include <functional>

#include "painter/PainterTheme.h"

namespace talq {

// What one answer of a poll shows.
struct PollAnswer
{
    QString text;
    QString names;          // who chose it; empty when the server does not say
    int votes = 0;
    double share = 0.0;     // of the people who voted
    bool results = false;   // the counts are known
    bool mine = false;      // what the server has as this user's vote
    bool leads = false;
    bool open = true;       // a vote can still be given
    bool markColumn = true; // some answer here has a mark, so every text starts after it
};

/**
 * One answer of a poll as a wide row: the whole row is the button, its result fills the row
 * from the left, and the user's own choice carries the accent.
 *
 * `Base` is QRadioButton (one answer) or QCheckBox (several), so groups, the keyboard and
 * screen readers treat it as exactly that; only the painting and the size are ours.
 */
template <class Base>
class PollAnswerRow : public Base
{
public:
    PollAnswerRow(const PollAnswer &a, const PainterTheme &theme, QWidget *parent)
        : Base(parent), m_a(a), m_th(theme), m_drawn(a.share)
    {
        this->setAccessibleName(a.text);
        if (a.results)
            this->setAccessibleDescription(a.votes == 1 ? QObject::tr("1 vote")
                                                        : QObject::tr("%1 votes").arg(a.votes));
        this->setChecked(a.mine);
        this->setEnabled(a.open);
        this->setMouseTracking(true);
        this->setAttribute(Qt::WA_Hover);
        if (a.open) this->setCursor(Qt::PointingHandCursor);
        QSizePolicy sp(QSizePolicy::Expanding, QSizePolicy::Preferred);
        sp.setHeightForWidth(true);
        this->setSizePolicy(sp);
    }

    // Grow (or shrink) from the share last shown to this one.
    void animateFrom(double before)
    {
        if (!m_a.results || qFuzzyCompare(before + 1.0, m_a.share + 1.0)) return;
        m_drawn = before;
        auto *grow = new QVariantAnimation(this);
        grow->setDuration(320);
        grow->setEasingCurve(QEasingCurve::OutQuart);
        grow->setStartValue(before);
        grow->setEndValue(m_a.share);
        QObject::connect(grow, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
            m_drawn = v.toDouble();
            this->update();
        });
        grow->start(QAbstractAnimation::DeleteWhenStopped);
    }

    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int w) const override { return qCeil(measure(w).height); }
    QSize sizeHint() const override { return {320, heightForWidth(qMax(320, this->width()))}; }
    QSize minimumSizeHint() const override { return {160, 44}; }

protected:
    bool hitButton(const QPoint &pos) const override { return this->rect().contains(pos); }
    bool event(QEvent *e) override
    {
        if (e->type() == QEvent::HoverEnter || e->type() == QEvent::HoverLeave) this->update();
        return Base::event(e);
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF card = QRectF(this->rect()).adjusted(1, 1, -1, -1);
        const bool chosen = this->isChecked();
        const bool hover = m_a.open && this->underMouse();

        QPainterPath shape;
        shape.addRoundedRect(card, kRadius, kRadius);
        p.fillPath(shape, hover ? m_th.bgHover : m_th.bgSecondary);
        if (m_a.results && m_drawn > 0.0) {
            p.save();
            p.setClipPath(shape);
            // The user's own answer is the one signal here; every other bar is the ground, raised.
            QColor fill = m_a.mine ? m_th.accent : m_th.textPrimary;
            fill.setAlphaF(m_a.mine ? 0.24f : 0.10f);
            p.fillRect(QRectF(card.left(), card.top(), card.width() * m_drawn, card.height()), fill);
            p.restore();
        }
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(chosen ? m_th.accent : hover ? m_th.textMuted : m_th.divider, chosen ? 1.6 : 1.0));
        p.drawPath(shape);
        if (this->hasFocus() && m_focusShown) {
            p.setPen(QPen(m_th.textPrimary, 1.2, Qt::DotLine));
            p.drawRoundedRect(card.adjusted(3, 3, -3, -3), kRadius - 3, kRadius - 3);
        }

        const Measure m = measure(this->width());
        if (m_a.open || m_a.mine) paintMark(p, QRectF(kPad, (m.textTop + m.lineHeight / 2) - kMark / 2, kMark, kMark), chosen);

        drawWrapped(p, textFont(), m_a.text, QPointF(textLeft(), m.textTop), m.textWidth, m_th.textPrimary);
        if (!m_a.names.isEmpty())
            drawWrapped(p, smallFont(), m_a.names, QPointF(textLeft(), m.namesTop), m.textWidth, m_th.textSecondary);

        if (m_a.results) {
            const QRectF right(this->width() - kPad - tallyWidth(), 0, tallyWidth(), this->height());
            QFont big = textFont();
            big.setWeight(m_a.leads ? QFont::Bold : QFont::DemiBold);
            p.setFont(big);
            p.setPen(m_a.votes > 0 ? m_th.textPrimary : m_th.textSecondary);
            const qreal bigH = QFontMetricsF(big).height(), smallH = QFontMetricsF(smallFont()).height();
            const qreal top = (this->height() - bigH - smallH) / 2.0;
            p.drawText(QRectF(right.left(), top, right.width(), bigH), Qt::AlignRight | Qt::AlignVCenter,
                       QStringLiteral("%1%").arg(qRound(m_drawn * 100)));
            p.setFont(smallFont());
            p.setPen(m_th.textSecondary);
            p.drawText(QRectF(right.left(), top + bigH, right.width(), smallH), Qt::AlignRight | Qt::AlignVCenter,
                       votesText(m_a.votes));
        }
    }

    // A ring around the row the keyboard is on; a click needs none.
    void focusInEvent(QFocusEvent *e) override
    {
        m_focusShown = e->reason() != Qt::MouseFocusReason && e->reason() != Qt::ActiveWindowFocusReason
            && e->reason() != Qt::PopupFocusReason;
        Base::focusInEvent(e);
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        m_focusShown = true;
        Base::keyPressEvent(e);
        this->update();
    }

private:
    static constexpr qreal kPad = 14, kRadius = 10, kMark = 20, kGap = 12, kRowPad = 12;

    struct Measure { qreal textWidth, textTop, namesTop, height, lineHeight; };

    QFont textFont() const
    {
        QFont f = m_th.bodyFont();
        if (m_a.leads && !m_a.open) f.setWeight(QFont::DemiBold);   // the answer that won
        return f;
    }
    QFont smallFont() const { return m_th.timeFont(); }
    static QString votesText(int n) { return n == 1 ? QObject::tr("1 vote") : QObject::tr("%1 votes").arg(n); }
    qreal textLeft() const { return kPad + (m_a.markColumn ? kMark + kGap : 0); }
    qreal tallyWidth() const
    {
        if (!m_a.results) return 0;
        QFont big = textFont();
        big.setWeight(QFont::Bold);
        return qMax(QFontMetricsF(big).horizontalAdvance(QStringLiteral("100%")),
                    QFontMetricsF(smallFont()).horizontalAdvance(votesText(qMax(m_a.votes, 10)))) + 2;
    }

    static qreal wrap(QTextLayout &l, qreal width)
    {
        QTextOption o;
        o.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        l.setTextOption(o);
        qreal y = 0;
        l.beginLayout();
        while (true) {
            QTextLine line = l.createLine();
            if (!line.isValid()) break;
            line.setLineWidth(width);
            line.setPosition({0, y});
            y += line.height();
        }
        l.endLayout();
        return y;
    }
    static qreal wrappedHeight(const QFont &f, const QString &text, qreal width)
    {
        QTextLayout l(text, f);
        return wrap(l, width);
    }
    static void drawWrapped(QPainter &p, const QFont &f, const QString &text, QPointF at, qreal width, const QColor &ink)
    {
        QTextLayout l(text, f);
        wrap(l, width);
        p.setPen(ink);
        l.draw(&p, at);
    }

    Measure measure(int w) const
    {
        const qreal tally = tallyWidth();
        Measure m;
        m.textWidth = qMax<qreal>(60, w - textLeft() - kPad - (tally > 0 ? tally + kGap : 0));
        m.lineHeight = QFontMetricsF(textFont()).height();
        const qreal text = wrappedHeight(textFont(), m_a.text, m.textWidth);
        const qreal names = m_a.names.isEmpty() ? 0 : 3 + wrappedHeight(smallFont(), m_a.names, m.textWidth);
        m.height = qMax(text + names + 2 * kRowPad, m_a.results ? 56.0 : 46.0);
        m.textTop = (m.height - text - names) / 2.0;
        m.namesTop = m.textTop + text + 3;
        return m;
    }

    void paintMark(QPainter &p, const QRectF &r, bool chosen)
    {
        constexpr bool round = std::is_base_of_v<QRadioButton, PollAnswerRow>;
        const QRectF box = r.adjusted(1, 1, -1, -1);
        const qreal corner = round ? box.width() / 2 : 5;
        p.setPen(chosen ? QPen(Qt::NoPen) : QPen(m_th.textSecondary, 1.6));
        p.setBrush(chosen ? QBrush(m_th.accent) : QBrush(Qt::NoBrush));
        p.drawRoundedRect(box, corner, corner);
        if (!chosen) return;
        p.setPen(QPen(m_th.controlInk, 2.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(Qt::NoBrush);
        p.drawPolyline(QPolygonF({box.topLeft() + QPointF(box.width() * 0.27, box.height() * 0.52),
                                  box.topLeft() + QPointF(box.width() * 0.44, box.height() * 0.69),
                                  box.topLeft() + QPointF(box.width() * 0.75, box.height() * 0.33)}));
    }

    PollAnswer m_a;
    PainterTheme m_th;
    double m_drawn = 0.0;
    bool m_focusShown = false;
};

} // namespace talq
