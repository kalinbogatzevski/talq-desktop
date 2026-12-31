#pragma once

#include "painter/PainterTheme.h"
#include "ui/AccountStrip.h"

#include <QVector>
#include <QWidget>

/**
 * Above the chat list, where the chats of all accounts are one list (core/Accounts.h, View::List): "All", and each
 * account alone, with what is unread in it. No wider than the list: the names give way first.
 */
class AccountTabs : public QWidget
{
    Q_OBJECT
public:
    static constexpr int kHeight = 36;

    struct Item {
        AccountStrip::Item account;
        QString name;
    };

    explicit AccountTabs(QWidget *parent = nullptr);
    void setTheme(PainterTheme::Theme t);
    // `all`: every chat is shown; else those of the account on screen (Item::account.shown).
    void setItems(const QVector<Item> &items, bool all);

signals:
    void allPicked();
    void picked(const QString &slot);
    void menuWanted(const QPoint &globalPos);

protected:
    bool event(QEvent *) override;
    void paintEvent(QPaintEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void leaveEvent(QEvent *) override;

private:
    struct Tab {                 // 0 = All, then the accounts
        QRectF box;
        QString text;
        QString count;
    };
    QVector<Tab> layoutTabs() const;
    int at(const QPointF &pos) const;    // -1 = none
    bool chosen(int tab) const;
    QFont nameFont() const;
    QFont countFont() const;

    PainterTheme m_theme;
    QVector<Item> m_items;
    bool m_all = true;
    int m_hovered = -1;
    int m_pressed = -1;
};
