#pragma once

#include <QLayout>
#include <QLayoutItem>
#include <QList>
#include <QRect>
#include <QSize>
#include <QPair>

// Places items left to right and starts a new line when the width runs out, so a
// row of chips never makes its page wider than the window. Each line is centred
// vertically on its tallest item.
class FlowLayout : public QLayout
{
public:
    explicit FlowLayout(QWidget *parent = nullptr, int hSpacing = 8, int vSpacing = 8)
        : QLayout(parent), m_hSpacing(hSpacing), m_vSpacing(vSpacing) {}
    ~FlowLayout() override
    {
        while (QLayoutItem *it = takeAt(0))
            delete it;
    }

    void addItem(QLayoutItem *item) override { m_items.append(item); }
    int count() const override { return int(m_items.size()); }
    QLayoutItem *itemAt(int i) const override { return m_items.value(i); }
    QLayoutItem *takeAt(int i) override
    {
        return (i >= 0 && i < m_items.size()) ? m_items.takeAt(i) : nullptr;
    }
    Qt::Orientations expandingDirections() const override { return {}; }
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override { return doLayout(QRect(0, 0, width, 0), true); }
    void setGeometry(const QRect &rect) override
    {
        QLayout::setGeometry(rect);
        doLayout(rect, false);
    }
    QSize sizeHint() const override { return minimumSize(); }
    // The widest single item: anything wider wraps instead of widening the page.
    QSize minimumSize() const override
    {
        QSize s;
        for (const QLayoutItem *it : m_items)
            s = s.expandedTo(it->minimumSize());
        const QMargins m = contentsMargins();
        return s + QSize(m.left() + m.right(), m.top() + m.bottom());
    }

private:
    int doLayout(const QRect &rect, bool testOnly) const
    {
        const QMargins m = contentsMargins();
        const QRect area = rect.adjusted(m.left(), m.top(), -m.right(), -m.bottom());
        int x = area.x();
        int y = area.y();
        int lineH = 0;
        QList<QPair<QLayoutItem *, int>> line;   // item, x
        const auto flush = [&]() {
            if (!testOnly)
                for (const auto &e : line) {
                    const QSize sz = e.first->sizeHint();
                    e.first->setGeometry(QRect(QPoint(e.second, y + (lineH - sz.height()) / 2), sz));
                }
            line.clear();
        };
        for (QLayoutItem *it : m_items) {
            const QSize sz = it->sizeHint();
            if (x > area.x() && x + sz.width() > area.right() + 1) {
                flush();
                x = area.x();
                y += lineH + m_vSpacing;
                lineH = 0;
            }
            line.append({it, x});
            x += sz.width() + m_hSpacing;
            lineH = qMax(lineH, sz.height());
        }
        flush();
        return y + lineH - rect.y() + m.bottom();
    }

    QList<QLayoutItem *> m_items;
    int m_hSpacing;
    int m_vSpacing;
};
