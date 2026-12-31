#pragma once

#include "painter/PainterTheme.h"

#include <QPixmap>
#include <QVector>
#include <QWidget>

/**
 * The signed-in accounts as a column at the window's left edge (core/Accounts.h), with two or more of them: a mark
 * with the first letter of each one's server, ringed for the account on screen, and what is unread in the others.
 * At the end a plus, for one more. In the other view, or a narrow window, the marks are in a menu instead.
 */
class AccountStrip : public QWidget
{
    Q_OBJECT
public:
    static constexpr int kWidth = 56;

    struct Item {
        QString slot;
        QString letters;
        QString tip;              // as written, not HTML
        int unread = 0;
        bool refused = false;     // has to sign in again
        bool shown = false;       // on screen now
    };

    explicit AccountStrip(QWidget *parent = nullptr);
    void setTheme(PainterTheme::Theme t);
    void setItems(const QVector<Item> &items, bool canAdd);

    // The colour of the account at place `index`.
    static QColor hue(int index);
    // The mark of the account at place `index`, for the menu. `side`: with room for the ring.
    static QPixmap mark(const Item &item, int index, const PainterTheme &theme, int side, qreal dpr);

signals:
    void picked(const QString &slot);
    void addWanted();
    void menuWanted(const QPoint &globalPos);

protected:
    bool event(QEvent *) override;
    void paintEvent(QPaintEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void leaveEvent(QEvent *) override;

private:
    int count() const { return int(m_items.size()) + (m_canAdd ? 1 : 0); }   // the plus is the last one
    static QRectF boxOf(int i);
    int at(const QPointF &pos) const;        // -1 = none
    void hover(int i);

    PainterTheme m_theme;
    QVector<Item> m_items;
    bool m_canAdd = false;
    int m_hovered = -1;
    int m_pressed = -1;
};
