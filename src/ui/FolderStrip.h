#pragma once

#include "core/FolderLogic.h"
#include "painter/PainterTheme.h"

#include <QPointer>
#include <QVector>
#include <QWidget>

/**
 * The folders as a strip at the left edge, while the chat list is icons: "All", each folder, and the chats in
 * none of them, one under the other with an icon in one colour, its name and what is unread in it. A click
 * shows that folder's chats in the list beside it. A chat can be dropped on a folder; a right-click has the
 * folder's menu. At the top stands the user's own picture and at the foot Home, New chat and Settings, always in reach: the
 * window's own widgets, lent to the strip while it shows (setHead, setFoot).
 */
class FolderStrip : public QWidget
{
    Q_OBJECT
public:
    static constexpr int kWidth = 76;

    struct Item {
        QString id;             // SidebarPainter::kAllChats, a folder's id, or empty: in no folder
        QString name;
        QString glyph;
        talq::FolderRollup unread;
    };

    explicit FolderStrip(QWidget *parent = nullptr);
    void setTheme(PainterTheme::Theme t);
    // `openIn`: the folder the open chat is in, marked when another one is shown.
    void setItems(const QVector<Item> &items, const QString &shown, const QString &openIn);

    const QVector<Item> &items() const { return m_items; }
    void setHead(QWidget *w);
    void setFoot(QWidget *w);

signals:
    void picked(const QString &id);
    void menuRequested(const QString &folderId, qreal globalX, qreal globalY);
    void dropped(const QString &token, const QString &folderId);

protected:
    void paintEvent(QPaintEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void leaveEvent(QEvent *) override;
    void wheelEvent(QWheelEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void dragEnterEvent(QDragEnterEvent *) override;
    void dragMoveEvent(QDragMoveEvent *) override;
    void dragLeaveEvent(QDragLeaveEvent *) override;
    void dropEvent(QDropEvent *) override;

private:
    static constexpr int kItemHeight = 68;
    static constexpr int kHead = 58;          // above the folders: the own picture, in line with the headers beside it
    void placeEnds();
    int foot() const { return m_foot ? m_foot->height() + 20 : 0; }
    QRect middle() const { return QRect(0, kHead, width(), qMax(0, height() - kHead - foot())); }
    int itemAt(const QPointF &pos) const;     // -1 = none
    void scrollTo(int y);

    PainterTheme m_theme;
    QVector<Item> m_items;
    QString m_shown;
    QString m_openIn;
    int m_hovered = -1;
    int m_pressed = -1;
    int m_dropOn = -1;
    int m_scroll = 0;
    QPointer<QWidget> m_head, m_foot;
};
