#include "PollDialog.h"

#include "core/ApiClient.h"
#include "core/TalkRefusalPolicy.h"
#include "painter/PainterTheme.h"
#include "ui/PollAnswerRow.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QHBoxLayout>
#include <QListWidget>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QScreen>
#include <QSettings>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

// Which reason Talk's refusal of a vote or a close is (TalkRefusalPolicy.h); its code is never shown.
static talq::TalkRefusal refusalOf(talq::TalkRequest request, const QJsonObject &data, int status)
{
    return talq::classifyTalkRefusal(request, status,
                                     data.value(QStringLiteral("error")).toString().toStdString());
}

namespace {

// How often an open poll is asked for again, so the others' votes show.
constexpr int kPollRefreshMs = 8000;
// The answers scroll above this height, so the buttons stay on a small screen.
constexpr int kMaxAnswersHeight = 460;

PainterTheme dialogTheme()
{
    // The key MainWindow and SettingsDialog keep the picked theme under.
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    s.beginGroup(QStringLiteral("Theme"));
    const QString id = s.value(QStringLiteral("theme"),
                               PainterTheme::themeId(PainterTheme::Theme::Vivid)).toString();
    return PainterTheme(PainterTheme::themeFromId(id, PainterTheme::Theme::Vivid));
}

// Whether Windows shows animations (Settings > Accessibility > Visual effects).
bool animationsOn()
{
#ifdef Q_OS_WIN
    BOOL on = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0)) return on;
#endif
    return true;
}

// As high as its content at the width it has, and no higher than the screen. Not adjustSize():
// that stops at two thirds of the screen, and what did not fit was drawn over the buttons.
void fitHeight(QDialog *dlg)
{
    QLayout *l = dlg->layout();
    l->activate();
    const int w = qMax(dlg->width(), dlg->minimumWidth());
    int h = l->hasHeightForWidth() ? l->totalHeightForWidth(w) : l->totalSizeHint().height();
    if (const QScreen *s = dlg->screen()) h = qMin(h, s->availableGeometry().height() - 60);
    dlg->resize(w, h);
}

// The answers' box: their own height, or less where the screen has no room for all of them.
int answersHeight(const QDialog *dlg, int wanted)
{
    const QScreen *s = dlg->screen();
    const int room = s ? s->availableGeometry().height() - 360 : kMaxAnswersHeight;
    return qMin(wanted, qBound(120, room, kMaxAnswersHeight));
}

// The question, as the headline it is.
void styleQuestion(QWidget *w, int px)
{
    w->setStyleSheet(QStringLiteral("font-size:%1px; font-weight:600;").arg(px));
}

} // namespace

// ═══════════════════════════════════════════════════════
// PollDialog — view + vote
// ═══════════════════════════════════════════════════════

PollDialog::PollDialog(ApiClient *api, const QString &token, int pollId, bool moderator,
                       QWidget *parent)
    : QDialog(parent)
    , m_api(api)
    , m_moderator(moderator)
    , m_token(token)
    , m_pollId(pollId)
{
    setWindowTitle(tr("Poll"));
    setMinimumWidth(480);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(22, 18, 22, 18);
    root->setSpacing(0);

    m_meta = new QLabel(this);
    m_meta->setTextFormat(Qt::PlainText);
    m_meta->setProperty("role", "secondary");
    root->addWidget(m_meta);
    root->addSpacing(4);

    m_question = new QLabel(tr("Loading…"), this);
    m_question->setTextFormat(Qt::PlainText);      // what somebody typed
    m_question->setWordWrap(true);
    styleQuestion(m_question, 19);
    root->addWidget(m_question);
    root->addSpacing(16);

    m_optionsHost = new QWidget;
    m_optionsLayout = new QVBoxLayout(m_optionsHost);
    m_optionsLayout->setContentsMargins(0, 0, 0, 0);
    m_optionsLayout->setSpacing(8);
    m_scroll = new QScrollArea(this);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setWidgetResizable(true);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setWidget(m_optionsHost);
    // The dialog's own ground shows through: a scroll area fills itself with the palette's.
    m_scroll->viewport()->setAutoFillBackground(false);
    m_optionsHost->setAutoFillBackground(false);
    root->addWidget(m_scroll, 1);
    root->addSpacing(12);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    m_status->setProperty("role", "secondary");
    root->addWidget(m_status);
    root->addSpacing(18);

    // Ending a poll is for good, so it keeps away from the buttons used every time.
    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_closeBtn = new QPushButton(tr("End poll"), this);
    auto *close = new QPushButton(tr("Close"), this);
    m_voteBtn = new QPushButton(tr("Vote"), this);
    buttons->addWidget(m_closeBtn);
    buttons->addStretch(1);
    buttons->addWidget(close);
    buttons->addWidget(m_voteBtn);
    m_voteBtn->setProperty("variant", "primary");
    close->setProperty("variant", "default");
    m_closeBtn->setProperty("variant", "danger");
    m_voteBtn->setDefault(true);
    m_voteBtn->setEnabled(false);
    m_closeBtn->setVisible(false);
    root->addLayout(buttons);

    connect(m_voteBtn,  &QPushButton::clicked, this, &PollDialog::submitVote);
    connect(m_closeBtn, &QPushButton::clicked, this, &PollDialog::closePoll);
    connect(close, &QPushButton::clicked, this, &QDialog::reject);

    m_refresh = new QTimer(this);
    m_refresh->setInterval(kPollRefreshMs);
    connect(m_refresh, &QTimer::timeout, this, &PollDialog::refreshPoll);

    fetchPoll();
}

// Nothing is redrawn under somebody who is choosing (the Vote button is lit), nor for an
// answer that says nothing new; a refresh that fails is not worth a word.
void PollDialog::refreshPoll()
{
    if (m_busy || m_voteBtn->isEnabled() || !isVisible()) return;
    QPointer<PollDialog> guard(this);
    m_api->fetchPoll(m_token, m_pollId, [this, guard](bool ok, const QJsonObject &data, int status) {
        if (!guard || m_busy || m_voteBtn->isEnabled()) return;
        if (!ok) {
            if (status == 404) showGone();
            return;
        }
        if (data != m_shown) applyPoll(data);
    });
}

void PollDialog::fetchPoll()
{
    QPointer<PollDialog> guard(this);
    m_api->fetchPoll(m_token, m_pollId, [this, guard](bool ok, const QJsonObject &data, int status) {
        if (!guard) return;   // closed meanwhile
        if (!ok) {
            // 404 means the poll is gone (the message may have been deleted);
            // anything else is a transport or permission problem. Say which,
            // rather than leaving the dialog on "Loading…" forever.
            m_question->setText(status == 404 ? tr("This poll no longer exists.")
                                              : tr("Could not load this poll."));
            m_status->setText(QString());
            return;
        }
        applyPoll(data);
    });
}

void PollDialog::applyPoll(const QJsonObject &poll)
{
    // Rebuild the option rows from scratch — voting changes counts, and a
    // partial update would be a second source of truth for the same state.
    m_shown = poll;
    // Somebody else's vote must not take the keyboard's place away.
    int focused = -1;
    for (int i = 0; i < m_optionButtons.size(); ++i)
        if (m_optionButtons[i]->hasFocus()) focused = i;
    m_optionButtons.clear();
    while (QLayoutItem *item = m_optionsLayout->takeAt(0)) {
        delete item->widget();   // a row, with everything in it
        delete item;
    }
    delete m_group;
    m_group = nullptr;

    m_question->setText(poll.value(QStringLiteral("question")).toString());
    m_pollStatus = poll.value(QStringLiteral("status")).toInt(0);
    m_maxVotes   = poll.value(QStringLiteral("maxVotes")).toInt(0);

    const QJsonArray options = poll.value(QStringLiteral("options")).toArray();
    const QJsonObject votes  = poll.value(QStringLiteral("votes")).toObject();
    const QJsonArray self    = poll.value(QStringLiteral("votedSelf")).toArray();
    const int numVoters      = poll.value(QStringLiteral("numVoters")).toInt(0);

    QList<int> mine;
    for (const QJsonValue &v : self) mine.append(v.toInt());

    // maxVotes == 1 means pick exactly one, which is a radio group; anything
    // else (including 0 = unlimited) allows multiple, which is check boxes.
    const bool single = (m_maxVotes == 1);
    if (single) {
        m_group = new QButtonGroup(this);
        m_group->setExclusive(true);
    }

    const bool readOnly = (m_pollStatus != 0);
    const bool hidden   = poll.value(QStringLiteral("resultMode")).toInt(0) == 1;
    // When the server tells the counts (PollService::renderPoll): an ended poll, or an open one
    // with open results once the user has voted.
    const bool results  = readOnly || (!hidden && !mine.isEmpty());
    int most = 0;
    for (const QJsonValue &v : votes) most = qMax(most, v.toInt());
    // Who chose what: an ended poll with open results only.
    QHash<int, QStringList> voters;
    for (const QJsonValue &v : poll.value(QStringLiteral("details")).toArray()) {
        const QJsonObject d = v.toObject();
        const QString name = d.value(QStringLiteral("actorDisplayName")).toString();
        voters[d.value(QStringLiteral("optionId")).toInt(-1)] << (name.isEmpty() ? tr("Guest") : name);
    }

    const PainterTheme theme = dialogTheme();
    const bool animate = isVisible() && animationsOn();
    QHash<int, double> shares;
    for (int i = 0; i < options.size(); ++i) {
        const QString text = options.at(i).toString();
        // `votes` is keyed "option-<index>"; an answer nobody chose is left out of it.
        const int count = votes.value(QStringLiteral("option-") + QString::number(i)).toInt(0);
        const double share = numVoters > 0 ? double(count) / numVoters : 0.0;

        talq::PollAnswer answer;
        answer.text = text;
        answer.names = voters.value(i).join(QStringLiteral(", "));
        answer.votes = count;
        answer.share = share;
        answer.results = results;
        answer.mine = mine.contains(i);
        answer.leads = count > 0 && count == most;
        answer.open = !readOnly;
        answer.markColumn = !readOnly || !mine.isEmpty();
        const double before = m_shares.value(i);
        QAbstractButton *row;
        if (single) {
            auto *one = new talq::PollAnswerRow<QRadioButton>(answer, theme, m_optionsHost);
            if (animate) one->animateFrom(before);
            row = one;
        } else {
            auto *many = new talq::PollAnswerRow<QCheckBox>(answer, theme, m_optionsHost);
            if (animate) many->animateFrom(before);
            row = many;
        }
        shares[i] = results ? share : 0.0;
        if (m_group) m_group->addButton(row, i);
        m_optionButtons.append(row);
        m_optionsLayout->addWidget(row);
        // Shown now, not when the layout gets round to it: a row still hidden counts for
        // nothing in the height measured below, and the answers got a box 0 pixels high.
        row->show();

        connect(row, &QAbstractButton::toggled, this, [this]() { updateVoteButton(); });
    }
    m_shares = shares;
    m_mine = mine;

    // Who asks, and how many answers may be given.
    QStringList meta;
    const QString asker = poll.value(QStringLiteral("actorDisplayName")).toString();
    if (!asker.isEmpty()) meta << tr("%1 asks").arg(asker);
    if (m_pollStatus == 0)
        meta << (single ? tr("choose one answer") : m_maxVotes > 1 ? tr("choose up to %1").arg(m_maxVotes)
                                                                  : tr("choose as many as you like"));
    else
        meta << tr("ended");
    m_meta->setText(meta.join(QStringLiteral(" · ")));

    QStringList notes;
    // Of an open poll the server says 0 also when it only keeps the number to itself (until this
    // user has voted), so "no votes yet" is never known.
    if (numVoters == 0 && m_pollStatus == 1)
        notes << tr("Nobody voted");
    if (numVoters > 0)
        notes << (numVoters == 1 ? tr("1 person voted") : tr("%1 people voted").arg(numVoters));
    if (m_pollStatus == 0 && hidden)
        notes << tr("Results stay hidden until the poll ends");
    else if (m_pollStatus == 0 && mine.isEmpty())
        notes << tr("You see the results once you vote");
    if (!mine.isEmpty() && m_pollStatus == 0)
        notes << tr("You can change your answer");
    m_status->setText(notes.join(QStringLiteral("  ·  ")));

    m_voteBtn->setText(mine.isEmpty() ? tr("Vote") : tr("Change vote"));
    updateVoteButton();
    // Only the author or a moderator may end a poll; the server refuses anyone else.
    const bool author = poll.value(QStringLiteral("actorType")).toString() == QLatin1String("users")
        && poll.value(QStringLiteral("actorId")).toString() == m_api->davUser();
    m_closeBtn->setVisible(m_pollStatus == 0 && (author || m_moderator));

    if (focused >= 0 && focused < m_optionButtons.size())
        m_optionButtons[focused]->setFocus();

    // As tall as the answers, up to the point where they scroll.
    const QMargins m = layout()->contentsMargins();
    const int w = qMax(width(), minimumWidth()) - m.left() - m.right();
    for (QWidget *child : m_optionsHost->findChildren<QWidget *>())
        child->ensurePolished();
    m_optionsLayout->activate();
    const int h = m_optionsLayout->hasHeightForWidth() ? m_optionsLayout->totalHeightForWidth(w)
                                                       : m_optionsLayout->sizeHint().height();
    m_scroll->setFixedHeight(answersHeight(this, h));
    if (m_pollStatus == 0) m_refresh->start();
    else m_refresh->stop();
    fitHeight(this);
}

// Lit only when pressing it would change something.
void PollDialog::updateVoteButton()
{
    QList<int> chosen;
    for (int i = 0; i < m_optionButtons.size(); ++i)
        if (m_optionButtons[i]->isChecked()) chosen.append(i);
    QList<int> mine = m_mine;
    std::sort(mine.begin(), mine.end());
    const bool changed = chosen != mine;
    m_voteBtn->setEnabled(m_pollStatus == 0 && !m_busy && changed);
    // Once voted, the button is there only for another choice.
    m_voteBtn->setVisible(m_pollStatus == 0 && (mine.isEmpty() || changed));
}

void PollDialog::submitVote()
{
    QList<int> chosen;
    for (int i = 0; i < m_optionButtons.size(); ++i)
        if (m_optionButtons[i]->isChecked()) chosen.append(i);

    m_voteBtn->setEnabled(false);
    m_busy = true;
    QPointer<PollDialog> guard(this);
    m_api->votePoll(m_token, m_pollId, chosen, [this, guard](bool ok, const QJsonObject &data, int status) {
        if (!guard) return;   // closed meanwhile
        m_busy = false;
        if (!ok) {
            using talq::TalkRefusal;
            switch (refusalOf(talq::TalkRequest::VotePoll, data, status)) {
            case TalkRefusal::PollEnded:
                fetchPoll();   // shows the final state, "This poll has ended." included
                return;
            case TalkRefusal::PollGone:
                showGone();
                return;
            case TalkRefusal::NoConnection:
                m_status->setText(tr("Your vote was not sent: TalQ could not reach the server."));
                break;
            case TalkRefusal::TooManyChoices:
                // Only a poll that allows a set number above one can get here: one answer is a
                // radio group, and 0 is no limit.
                m_status->setText(m_maxVotes > 1
                    ? tr("Choose at most %n answer(s).", nullptr, m_maxVotes)
                    : tr("Your vote was not accepted."));
                break;
            default:
                m_status->setText(tr("Your vote was not accepted."));
                break;
            }
            m_voteBtn->setEnabled(true);
            return;
        }
        // The vote response IS the updated poll, so re-render from it rather
        // than firing a second request.
        applyPoll(data);
    });
}

void PollDialog::closePoll()
{
    m_busy = true;
    QPointer<PollDialog> guard(this);
    m_api->closePoll(m_token, m_pollId, [this, guard](bool ok, const QJsonObject &data, int status) {
        if (!guard) return;   // closed meanwhile
        m_busy = false;
        if (!ok) {
            using talq::TalkRefusal;
            switch (refusalOf(talq::TalkRequest::ClosePoll, data, status)) {
            case TalkRefusal::PollEnded:
                fetchPoll();   // ended meanwhile: show its final state
                return;
            case TalkRefusal::PollGone:
                showGone();
                return;
            case TalkRefusal::PollNotYours:
                m_status->setText(tr("Only the poll's author or a moderator can end it."));
                return;
            case TalkRefusal::NoConnection:
                m_status->setText(tr("Could not end this poll: TalQ could not reach the server."));
                return;
            default:
                m_status->setText(tr("Could not end this poll."));
                return;
            }
        }
        applyPoll(data);
    });
}

// The poll is not there any more (its message deleted), or is a draft this user may not see:
// nothing here can be done with it.
void PollDialog::showGone()
{
    m_refresh->stop();
    m_status->setText(tr("This poll no longer exists."));
    m_voteBtn->setVisible(false);
    m_closeBtn->setVisible(false);
    for (QAbstractButton *b : m_optionButtons)
        b->setEnabled(false);
}

// ═══════════════════════════════════════════════════════
// PollComposerDialog — create
// ═══════════════════════════════════════════════════════

PollComposerDialog::PollComposerDialog(QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(tr("New poll"));
    setMinimumWidth(480);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(22, 18, 22, 18);
    root->setSpacing(0);

    const auto heading = [this, root](const QString &text) {
        auto *l = new QLabel(text, this);
        l->setProperty("role", "secondary");
        root->addWidget(l);
        root->addSpacing(6);
    };
    heading(tr("Question"));
    m_question = new QLineEdit(this);
    m_question->setPlaceholderText(tr("What do you want to ask?"));
    styleQuestion(m_question, 15);
    root->addWidget(m_question);
    root->addSpacing(18);

    heading(tr("Answers"));
    m_answersHost = new QWidget;
    m_optionsLayout = new QVBoxLayout(m_answersHost);
    m_optionsLayout->setContentsMargins(0, 0, 0, 0);
    m_optionsLayout->setSpacing(6);
    m_answersScroll = new QScrollArea(this);
    m_answersScroll->setFrameShape(QFrame::NoFrame);
    m_answersScroll->setWidgetResizable(true);
    m_answersScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_answersScroll->setWidget(m_answersHost);
    m_answersScroll->viewport()->setAutoFillBackground(false);
    m_answersHost->setAutoFillBackground(false);
    root->addWidget(m_answersScroll);
    root->addSpacing(18);

    m_multiChoice = new QCheckBox(tr("Allow more than one answer"), this);
    m_hideResults = new QCheckBox(tr("Hide results until the poll ends"), this);
    root->addWidget(m_multiChoice);
    root->addSpacing(8);
    root->addWidget(m_hideResults);

    // Saving as a draft keeps the poll as a reusable template rather than
    // posting it. Hidden unless the server supports drafts — see
    // setDraftsAvailable, called by the owner once capabilities are known.
    m_asDraft = new QCheckBox(tr("Save as a draft instead of posting it"), this);
    m_asDraft->setVisible(false);
    root->addSpacing(8);
    root->addWidget(m_asDraft);
    root->addSpacing(20);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    auto *cancel = new QPushButton(tr("Cancel"), this);
    m_create = new QPushButton(tr("Create poll"), this);
    cancel->setProperty("variant", "default");
    m_create->setProperty("variant", "primary");
    cancel->setAutoDefault(false);
    m_create->setAutoDefault(false);      // Enter goes to the next answer
    buttons->addStretch(1);
    buttons->addWidget(cancel);
    buttons->addWidget(m_create);
    root->addLayout(buttons);
    connect(m_create, &QPushButton::clicked, this, &QDialog::accept);
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(static_cast<QCheckBox *>(m_asDraft), &QCheckBox::toggled, this, [this](bool draft) {
        m_create->setText(draft ? tr("Save draft") : tr("Create poll"));
    });

    connect(m_question, &QLineEdit::textChanged, this, &PollComposerDialog::revalidate);
    connect(m_question, &QLineEdit::returnPressed, this, [this]() {
        m_optionEdits.first()->setFocus(Qt::TabFocusReason);
    });
    // Three to start: a poll with one answer is not a poll, and there is always an empty line
    // after the last answer, so nothing has to be pressed to add one.
    for (int i = 0; i < 3; ++i) addOptionRow();
    revalidate();
    m_question->setFocus();
}

// Enter belongs to the fields (the next answer), so the window must not take it for "Create".
void PollComposerDialog::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
        if (e->modifiers() & Qt::ControlModifier) {
            if (m_create->isEnabled()) accept();
        } else if (m_create->hasFocus() && m_create->isEnabled()) {
            accept();
        }
        return;
    }
    QDialog::keyPressEvent(e);
}

void PollComposerDialog::addOptionRow()
{
    auto *row = new QWidget(m_answersHost);
    auto *line = new QHBoxLayout(row);
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(4);
    auto *e = new QLineEdit(row);
    auto *remove = new QPushButton(QStringLiteral("×"), row);
    remove->setProperty("variant", "ghost");
    remove->setProperty("glyph", "true");
    remove->setFixedSize(30, 30);
    remove->setStyleSheet(QStringLiteral("font-size:18px;"));
    remove->setAutoDefault(false);
    remove->setFocusPolicy(Qt::NoFocus);       // Tab goes from answer to answer
    remove->setToolTip(tr("Remove this answer"));
    remove->setAccessibleName(tr("Remove this answer"));
    QSizePolicy keep = remove->sizePolicy();
    keep.setRetainSizeWhenHidden(true);
    remove->setSizePolicy(keep);
    line->addWidget(e, 1);
    line->addWidget(remove);
    m_optionsLayout->addWidget(row);
    m_optionEdits.append(e);
    m_removeButtons.append(remove);
    row->show();

    connect(e, &QLineEdit::textChanged, this, [this]() { tidyAnswers(); });
    connect(e, &QLineEdit::returnPressed, this, [this, e]() {
        const int i = m_optionEdits.indexOf(e);
        if (i >= 0 && i + 1 < m_optionEdits.size()) m_optionEdits[i + 1]->setFocus(Qt::TabFocusReason);
    });
    connect(remove, &QPushButton::clicked, this, [this, e]() {
        const int i = m_optionEdits.indexOf(e);
        if (i < 0) return;
        m_optionEdits.removeAt(i);
        m_removeButtons.removeAt(i);
        e->parentWidget()->hide();
        e->parentWidget()->deleteLater();
        tidyAnswers();
        m_optionEdits[qMin(i, int(m_optionEdits.size()) - 1)]->setFocus();
    });
    numberAnswers();
}

// Always an empty line at the end while something is being typed, and never fewer than three.
void PollComposerDialog::tidyAnswers()
{
    while (m_optionEdits.size() < 3 || !m_optionEdits.last()->text().trimmed().isEmpty())
        addOptionRow();
    numberAnswers();
    revalidate();
}

void PollComposerDialog::numberAnswers()
{
    for (int i = 0; i < m_optionEdits.size(); ++i) {
        // The empty line after the last answer invites; it has nothing to remove.
        const bool last = i == m_optionEdits.size() - 1;
        m_optionEdits[i]->setPlaceholderText(last && i >= 2 ? tr("Add another answer") : tr("Answer %1").arg(i + 1));
        m_removeButtons[i]->setVisible(!last && m_optionEdits.size() > 3);
    }
    // As tall as the answers, up to the point where they scroll, with the newest in sight.
    const int h = m_optionsLayout->sizeHint().height();
    const int shown = answersHeight(this, h);
    m_answersScroll->setFixedHeight(shown);
    if (isVisible()) fitHeight(this);
    if (h > shown)
        QTimer::singleShot(0, this, [this]() {
            if (QWidget *f = focusWidget()) m_answersScroll->ensureWidgetVisible(f, 0, 60);
        });
}

// A poll needs a question and at least two answers, so Create stays disabled
// until it has them rather than letting the server refuse it.
void PollComposerDialog::revalidate()
{
    if (m_create) m_create->setEnabled(!question().isEmpty() && options().size() >= 2);
}

QString PollComposerDialog::question() const
{
    return m_question ? m_question->text().trimmed() : QString();
}

QStringList PollComposerDialog::options() const
{
    QStringList out;
    for (QLineEdit *e : m_optionEdits) {
        const QString t = e->text().trimmed();
        if (!t.isEmpty()) out << t;
    }
    return out;
}

// Talk: 0 = everyone sees results as they come in, 1 = hidden until it ends.
int PollComposerDialog::resultMode() const
{
    return (m_hideResults && m_hideResults->isChecked()) ? 1 : 0;
}

bool PollComposerDialog::saveAsDraft() const
{
    return m_asDraft && m_asDraft->isVisible() && m_asDraft->isChecked();
}

void PollComposerDialog::setDraftsAvailable(bool v)
{
    if (m_asDraft) m_asDraft->setVisible(v);
}

// 0 = unlimited picks; 1 = exactly one.
int PollComposerDialog::maxVotes() const
{
    return (m_multiChoice && m_multiChoice->isChecked()) ? 0 : 1;
}

PollDraftsDialog::PollDraftsDialog(ApiClient *api, const QString &token, int threadId,
                                   QWidget *parent)
    : QDialog(parent), m_api(api), m_token(token), m_threadId(threadId)
{
    setWindowTitle(tr("Poll drafts"));
    setMinimumSize(420, 300);
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(20, 18, 20, 16);
    root->setSpacing(10);

    m_list = new QListWidget(this);
    root->addWidget(m_list);
    m_status = new QLabel(tr("Loading…"), this);
    m_status->setWordWrap(true);
    m_status->setProperty("role", "secondary");
    root->addWidget(m_status);

    auto *buttons = new QDialogButtonBox(this);
    m_post = buttons->addButton(tr("Post"), QDialogButtonBox::AcceptRole);
    m_post->setProperty("variant", "primary");
    m_post->setEnabled(false);
    buttons->addButton(QDialogButtonBox::Close);
    root->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_list, &QListWidget::currentRowChanged, this,
            [this](int row) { m_post->setEnabled(row >= 0); });
    connect(m_post, &QPushButton::clicked, this, [this]() {
        auto *item = m_list->currentItem();
        if (!item) return;
        m_post->setEnabled(false);
        m_status->setText(tr("Posting…"));
        const QJsonObject draft = item->data(Qt::UserRole).toJsonObject();
        QPointer<PollDraftsDialog> guard(this);
        m_api->publishPollDraft(m_token, draft, m_threadId,
            [guard](bool ok, const QJsonObject &data, int status) {
                if (!guard) return;
                auto *self = guard.data();
                if (ok) { self->accept(); return; }
                const auto refusal = refusalOf(talq::TalkRequest::CreatePoll, data, status);
                self->m_status->setProperty("role", "danger");
                switch (refusal) {
                case talq::TalkRefusal::NoConnection:
                    self->m_status->setText(self->tr("Could not reach the server.")); break;
                case talq::TalkRefusal::NotAGroup:
                    self->m_status->setText(self->tr("Polls can only be posted in group conversations.")); break;
                default:
                    self->m_status->setText(self->tr("The poll could not be posted.")); break;
                }
                self->m_status->style()->unpolish(self->m_status);
                self->m_status->style()->polish(self->m_status);
                self->m_post->setEnabled(self->m_list->currentItem() != nullptr);
            });
    });

    QPointer<PollDraftsDialog> guard(this);
    m_api->fetchPollDrafts(m_token, [guard](bool ok, const QJsonArray &drafts, int status) {
        if (!guard) return;
        auto *self = guard.data();
        if (!ok) {
            self->m_status->setText(status == 403 ? self->tr("Only moderators can view poll drafts.")
                                                  : self->tr("Could not load poll drafts."));
            return;
        }
        QList<QJsonObject> sorted;
        for (const QJsonValue &value : drafts) sorted.append(value.toObject());
        std::sort(sorted.begin(), sorted.end(), [](const QJsonObject &a, const QJsonObject &b) {
            return a.value(QStringLiteral("id")).toVariant().toLongLong()
                 > b.value(QStringLiteral("id")).toVariant().toLongLong();
        });
        for (const QJsonObject &draft : sorted) {
            QStringList options;
            for (const QJsonValue &option : draft.value(QStringLiteral("options")).toArray())
                options.append(option.toString());
            auto *item = new QListWidgetItem(draft.value(QStringLiteral("question")).toString()
                                              + QLatin1Char('\n') + options.join(QStringLiteral(" · ")), self->m_list);
            item->setData(Qt::UserRole, draft);
        }
        self->m_status->setText(sorted.isEmpty() ? self->tr("No poll drafts in this conversation.") : QString());
    });
}
