#pragma once

#include "painter/PainterTheme.h"

#include <QWidget>

class QFrame;
class QLineEdit;
class QPushButton;
class ThreadListModel;
class ThreadsPainter;
class QLabel;

/**
 * Every topic of the open chat, with a search field: the column beside the messages, or the list that
 * opens under the topic bar's button. The same content in both; only the last button differs ("Keep
 * open" makes the list the column, the column's menu puts the tabs back). The column says what it is and
 * whose: beside a list of chats it must not be taken for one.
 *
 * Keyboard, from the search field: type to filter, Up/Down to move, Enter to open. Esc empties the
 * field, then closes the list that opened over the chat.
 */
class TopicListPanel : public QWidget
{
    Q_OBJECT
public:
    enum class Mode { Column, Popup };
    explicit TopicListPanel(Mode mode, QWidget *parent = nullptr);

    void setModel(ThreadListModel *model);
    void setTheme(PainterTheme::Theme t);
    void setSelectedThreadId(int id);
    void setCountMuted(bool on);
    void setThreadsCapable(bool on) { m_threadsCapable = on; }
    void setChatName(const QString &name);   // under the column's title: whose topics these are
    void focusSearch();
    // The list over the chat: at the right end of `anchor` (global), inside `bounds`. Shown again by the
    // very click that has just closed it, it stays closed.
    void popupUnder(const QRect &anchor, const QRect &bounds);

signals:
    void topicChosen(int threadId, const QString &title);   // 0 = General
    void newTopicRequested();
    void keepOpenRequested(bool column);   // true: show the topics as a column from now on
    void listViewRequested();              // under the chat in the chat list, from now on
    void subscribedTopicsRequested();
    void searchLeft();   // the column's search is done with: the keyboard belongs to the message again

protected:
    bool eventFilter(QObject *watched, QEvent *e) override;
    void hideEvent(QHideEvent *e) override;

private:
    void restyle();

    const Mode m_mode;
    ThreadListModel *m_model = nullptr;
    QLineEdit *m_search = nullptr;
    QPushButton *m_new = nullptr, *m_pin = nullptr;
    QLabel *m_title = nullptr, *m_chat = nullptr;   // the column's
    ThreadsPainter *m_list = nullptr;
    PainterTheme::Theme m_theme = PainterTheme::Theme::Vivid;
    bool m_threadsCapable = false;
    qint64 m_hiddenAtMs = 0;
};
