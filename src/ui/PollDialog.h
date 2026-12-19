#pragma once

#include <QDialog>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QStringList>

class ApiClient;
class QAbstractButton;
class QButtonGroup;
class QLabel;
class QLineEdit;
class QVBoxLayout;
class QPushButton;
class QListWidget;
class QScrollArea;
class QTimer;

/**
 * View a poll, vote in it, and see the result.
 *
 * WHY A DIALOG AND NOT AN IN-BUBBLE SURFACE. A poll is variable-height,
 * multi-option and changes state when anyone votes. The chat is laid out once
 * and scrolled, so a bubble that grew or shrank on a vote would reflow history
 * underneath whoever was reading it; and painting option rows with hover and
 * hit-testing into the bubble is precisely the shape that produced the
 * reaction-pill hit-test drift this codebase already had to fix once (see
 * painter/ReactionLayout.h). The chat therefore paints a fixed-height card
 * (ChatPainter::paintPollCard) and everything interactive happens here, where
 * ordinary widgets handle layout, focus and keyboard for free.
 *
 * Result modes (Talk `resultMode`): 0 = results visible to whoever has voted, 1 =
 * hidden until the poll closes. Until then the server sends empty `votes`, so "no
 * counts" is the normal case, not an error. Once the counts are known, an answer
 * nobody chose is still left out of `votes`: there a missing key means zero.
 */
class PollDialog : public QDialog
{
    Q_OBJECT

public:
    // `moderator`: the user moderates this conversation, so may end anybody's poll.
    PollDialog(ApiClient *api, const QString &token, int pollId, bool moderator,
               QWidget *parent = nullptr);

private:
    void fetchPoll();
    void refreshPoll();
    void applyPoll(const QJsonObject &poll);
    void submitVote();
    void closePoll();
    void updateVoteButton();
    // A vote or close was refused because the poll is not there: say so, offer nothing more.
    void showGone();

    ApiClient  *m_api;
    bool        m_moderator = false;
    QString     m_token;
    int         m_pollId;

    QLabel       *m_meta = nullptr;       // who asks, how many answers
    QLabel       *m_question = nullptr;
    QLabel       *m_status   = nullptr;
    QScrollArea  *m_scroll   = nullptr;
    QWidget      *m_optionsHost = nullptr;
    QVBoxLayout  *m_optionsLayout = nullptr;
    QList<QAbstractButton *> m_optionButtons;   // PollAnswerRow: check boxes or radio buttons
    QList<int>    m_mine;                // this user's vote as the server has it
    QHash<int, double> m_shares;         // what each bar showed last, to grow from
    QPushButton  *m_voteBtn  = nullptr;
    QPushButton  *m_closeBtn = nullptr;

    // 0 = open, 1 = closed, 2 = draft. A closed poll is read-only.
    int  m_pollStatus = 0;
    // 0 means unlimited; 1 makes the options mutually exclusive.
    int  m_maxVotes = 0;
    QJsonObject m_shown;       // the poll as last drawn
    QButtonGroup *m_group = nullptr;
    QTimer *m_refresh = nullptr;   // the others' votes, while the dialog is open
    bool m_busy = false;       // a vote or a close is on its way
};

/**
 * Compose a new poll: a question and two or more options.
 *
 * ⚠ The server REFUSES a poll in a one-to-one conversation with
 * 400 {"error":"room"} (PollController.php:96) — only group and public
 * conversations may have one. The caller must not offer this there; handling
 * the error after the fact would mean letting someone write a poll and only
 * then telling them it was never possible.
 */
class PollComposerDialog : public QDialog
{
    Q_OBJECT

public:
    explicit PollComposerDialog(QWidget *parent = nullptr);

    QString     question() const;
    QStringList options() const;   // trimmed, empties dropped
    int         resultMode() const;
    int         maxVotes() const;
    // Save as a reusable draft instead of posting the poll now.
    bool        saveAsDraft() const;
    // Offer the draft option only where the server supports drafts.
    void        setDraftsAvailable(bool v);

private:
    void keyPressEvent(QKeyEvent *e) override;
    void addOptionRow();
    void tidyAnswers();
    void numberAnswers();
    void revalidate();

    QLineEdit          *m_question = nullptr;
    QVBoxLayout        *m_optionsLayout = nullptr;
    QList<QLineEdit *>  m_optionEdits;
    QList<QPushButton *> m_removeButtons;       // one beside each answer
    QWidget            *m_answersHost = nullptr;
    QScrollArea        *m_answersScroll = nullptr;
    QPushButton        *m_create = nullptr;
    QAbstractButton    *m_hideResults = nullptr;
    QAbstractButton    *m_multiChoice = nullptr;
    QAbstractButton    *m_asDraft = nullptr;
};

/** Saved polls in one room, offered to moderators when Talk supports drafts. */
class PollDraftsDialog : public QDialog
{
    Q_OBJECT
public:
    PollDraftsDialog(ApiClient *api, const QString &token, int threadId,
                     QWidget *parent = nullptr);

private:
    ApiClient *m_api;
    QString m_token;
    int m_threadId;
    QListWidget *m_list = nullptr;
    QLabel *m_status = nullptr;
    QPushButton *m_post = nullptr;
};
