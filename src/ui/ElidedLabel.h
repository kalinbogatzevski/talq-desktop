#pragma once

#include <QLabel>
#include <QPainter>

namespace talq {

// One line of plain text that ends in "…" where its place is too narrow, with the whole of it as the tooltip then.
class ElidedLabel : public QLabel
{
public:
    explicit ElidedLabel(QWidget *parent) : QLabel(parent) { setTextFormat(Qt::PlainText); }
    QSize minimumSizeHint() const override { return { 0, QLabel::minimumSizeHint().height() }; }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        const QString shown = fontMetrics().elidedText(text(), Qt::ElideRight, width());
        p.setPen(palette().color(QPalette::WindowText));
        p.drawText(rect(), static_cast<int>(alignment()), shown);
        const QString tip = shown == text() ? QString() : text().toHtmlEscaped();
        if (tip != toolTip()) setToolTip(tip);
    }
};

} // namespace talq
