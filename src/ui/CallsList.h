#pragma once

#include "core/CallLog.h"
#include "painter/PainterTheme.h"

#include <QPushButton>
#include <QWidget>

class ConversationListModel;
class SidebarPainter;

/**
 * The account's calls in the chat list's place: by day, newest first. The button at a row's end calls back, the row
 * opens the chat. Several calls in a row that went the same way are one row with their number.
 */
class CallsList : public QWidget
{
    Q_OBJECT
public:
    // `pictures`: the chat list, which has every chat's picture.
    CallsList(talq::CallLog *log, ConversationListModel *chats, SidebarPainter *pictures, QWidget *parent = nullptr);

    void setTheme(PainterTheme::Theme t);
    void setCallsAvailable(bool on);
    void setReading(bool on);   // the calls are still being read from the chats
    // Missed calls nobody has looked at yet, of chats that are still there.
    int newMissed() const { return m_newMissed; }

signals:
    void chatRequested(const QString &token);
    void callRequested(const QString &token);
    void newMissedChanged();

protected:
    void paintEvent(QPaintEvent *) override;
    void wheelEvent(QWheelEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void leaveEvent(QEvent *e) override;
    void resizeEvent(QResizeEvent *e) override;
    void showEvent(QShowEvent *e) override;
    bool event(QEvent *e) override;
    bool eventFilter(QObject *watched, QEvent *e) override;

private:
    struct Row {
        QString day;        // a day's heading; everything else empty then
        QString token, name, userId, time;
        int type = 0;
        talq::CallKind kind = talq::CallKind::Placed;
        int count = 1, seconds = 0;
        bool canCall = false, running = false;
        int y = 0, h = 0;
    };
    static constexpr int kHeading = 34, kRow = 60, kPicture = 44, kButton = 32;

    void rebuild();
    void noteLooked();
    void clampScroll();
    int rowAt(qreal y) const;                 // -1 = none, or a heading
    QRectF buttonRect(const Row &r) const;    // where it is painted
    QRectF thumbRect() const;
    void hoverAt(const QPointF &pos);

    talq::CallLog *m_log;
    ConversationListModel *m_chats;
    SidebarPainter *m_pictures;
    PainterTheme m_theme;
    QVector<Row> m_rows;
    int m_height = 0;
    int m_newMissed = 0;
    bool m_available = false, m_reading = false;
    qreal m_scroll = 0;
    int m_hovered = -1, m_pressed = -1;
    bool m_onButton = false, m_pressedButton = false;
    qreal m_thumbGrab = -1;
};

/** The phone among the list's buttons, with the number of new missed calls on it. */
class CallsButton : public QPushButton
{
    Q_OBJECT
public:
    explicit CallsButton(QWidget *parent = nullptr);
    void setTheme(const PainterTheme &t, bool on);
    void setMissed(int count);

protected:
    void paintEvent(QPaintEvent *e) override;

private:
    PainterTheme m_theme;
    int m_missed = 0;
};
