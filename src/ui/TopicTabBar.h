#pragma once

#include <QWidget>
#include <QVector>
#include "painter/PainterTheme.h"

class ThreadListModel;
class QLabel;
class QPushButton;

/**
 * The topics above the chat: "Main chat" (what is in no topic; the code calls it General), then one chip per topic, as many as fit, and at the right
 * end "+" (new topic) and a button that says how many topics there are and how many have something
 * new. It opens the whole list (TopicListPanel). Nothing here scrolls sideways.
 *
 * Hidden automatically when the bound model is empty (no topics yet).
 */
class TopicTabBar : public QWidget
{
    Q_OBJECT
public:
    explicit TopicTabBar(QWidget *parent = nullptr);

    void setModel(ThreadListModel *model);
    void setSelectedThreadId(int threadId);
    // bug 10 — drive chip colors from PainterTheme (single source of truth) so
    // the labels are readable in ALL four themes. Mirrors how every other
    // chrome widget receives the theme; call on creation and on theme change.
    void setTheme(PainterTheme::Theme t);

protected:
    // Re-theme when the app palette changes (PainterTheme drives it).
    void changeEvent(QEvent *e) override;
    void resizeEvent(QResizeEvent *e) override;
    void leaveEvent(QEvent *e) override;

signals:
    // The General chip's menu asked for the cross-conversation followed-topics
    // list. The window owns the dialog and the navigation it produces.
    void subscribedTopicsRequested();
    void threadSelected(int threadId, const QString &title);
    void allMessagesSelected();
    void newTopicRequested();
    // The button at the right end: show every topic.
    void listRequested();

public:
    // Whether the server supports per-topic notification levels
    // (`threads`). False hides the submenu rather than offering a
    // control that would 404.
    void setThreadsCapable(bool c) { m_threadsCapable = c; }
    // Where the list belongs: under its button.
    QRect listButtonGlobalRect() const;
    // Whether a SILENCED topic's (Never) unread number is in the unread colour (on) or the grey of
    // a muted count (off, the default, as a muted chat's). The mark stays either way.
    void setCountMuted(bool on);

private:
    bool m_threadsCapable = false;
    bool m_countMuted = false;

    void rebuild();
    void applyBarChrome();   // bar bg/border, palette-driven
    void layoutChips();
    // `label` is what the chip shows, `title` the topic's whole title (its menu needs that).
    // `notifLevel` is the user's own Talk level for this topic (0 default .. 3
    // never; only a real topic has one): 3 marks the chip with a slashed bell and
    // quiets it, 2 marks it "@" (mentions only), so a topic that no longer pops up
    // does not look like every other one.
    QPushButton *makeChip(const QString &label, const QString &title, int threadId,
                          int unreadCount, bool active, int notifLevel = 0);

    struct Chip { int threadId; QPushButton *button; int width; QString text; };   // its own width and text, uncut
    ThreadListModel *m_model = nullptr;
    QWidget         *m_row = nullptr;          // the chips' place; they are laid out by layoutChips()
    QPushButton     *m_addBtn = nullptr;
    QPushButton     *m_listBtn = nullptr;
    QLabel          *m_listLabel = nullptr, *m_listNews = nullptr, *m_listArrow = nullptr;
    QVector<Chip>    m_chips;
    QVector<int>     m_order;                  // topic ids as shown
    bool             m_orderHeld = false;      // the model has another order, waiting for the pointer to leave
    int              m_selectedThreadId = 0;   // 0 = "All messages"
    PainterTheme::Theme m_themeId = PainterTheme::Theme::Vivid;  // bug 10
};
