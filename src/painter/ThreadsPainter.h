#pragma once

#include <QVector>
#include <QWidget>

#include "PainterTheme.h"

class ThreadListModel;

/**
 * Pre-computed layout for a single topic row.
 */
struct ThreadLayout {
    int threadId = 0;
    QString title;         // as the server has it
    QString icon;          // its leading emoji, or empty (core/TopicTitle.h)
    QString name;          // the title without it
    QString timeString;
    QString previewText;   // "author: message"
    int iconColor = 0;
    int unreadCount = 0;
    int notificationLevel = 0;
    bool isAllMessages = false;

    // Where the (possibly cut) name was last painted, for the tooltip. mutable: paintRow takes the
    // row by const ref, and this is a by-product of painting (the sidebar does the same).
    mutable QRectF nameRect;
    mutable bool nameElided = false;
};

/**
 * The topics of one chat as a list that scrolls up and down: icon, name, last message, time and
 * unread count. Only the rows; the search field and the buttons around it are TopicListPanel's.
 */
class ThreadsPainter : public QWidget
{
    Q_OBJECT

public:
    explicit ThreadsPainter(QWidget *parent = nullptr);

    void setModel(ThreadListModel *model);
    void setTheme(PainterTheme::Theme t);
    void setSelectedThreadId(int id);
    // Only topics whose title holds this text. Empty: all.
    void setFilterText(const QString &text);
    // A silenced topic's number in the unread colour instead of grey, as in the bar and the chat list.
    void setCountMuted(bool on);
    // While set, the rows keep their places (the list is open over the chat). With the pointer over the
    // list they do so in any case.
    void setHoldOrder(bool hold);

    // Keyboard: the marked row moves, and is opened. No row is marked until the first move or a search.
    void moveMark(int delta);
    void openMarked();
    void clearMark();

    int rowCount() const { return int(m_layouts.size()); }
    int threadIdAt(int row) const { return row >= 0 && row < m_layouts.size() ? m_layouts[row].threadId : -1; }
    int contentHeight() const { return rowCount() * RowHeight; }

    static constexpr int RowHeight = 52;

signals:
    void threadClicked(int threadId, const QString &title);
    void menuRequested(int threadId, const QString &title, const QPoint &globalPos);

protected:
    void paintEvent(QPaintEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;
    bool event(QEvent *event) override;

private:
    static constexpr int IconSize = 20;      // well under a chat's picture: a topic is no chat

    void rebuildLayouts();
    void clampScroll();
    void reveal(int row);
    void revealSelected();
    int rowAtY(qreal y) const;   // -1 = none
    QRectF thumbRect() const;    // empty while everything fits

    void paintRow(QPainter *p, const ThreadLayout &tl, int row);
    void paintEmptyState(QPainter *p);

    ThreadListModel *m_model = nullptr;
    PainterTheme::Theme m_themeId = PainterTheme::Theme::Vivid;
    PainterTheme m_theme;
    QVector<ThreadLayout> m_layouts;
    QVector<int> m_order;          // every topic's id as shown, the filter left out
    QString m_filter;
    bool m_countMuted = false;
    bool m_holdOrder = false;
    bool m_orderHeld = false;      // the model has another order, waiting
    int m_selectedThreadId = -1;
    int m_hoveredRow = -1;
    int m_pressedRow = -1;
    int m_markedId = -1;           // the keyboard's row, by topic
    qreal m_scrollY = 0;
    qreal m_thumbGrab = -1;        // where on the thumb it was taken; -1 = not dragging
};
