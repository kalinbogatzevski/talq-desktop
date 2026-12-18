#include "PollDialog.h"

#include "core/ApiClient.h"
#include "core/TalkRefusalPolicy.h"
#include "painter/PainterTheme.h"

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
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QSettings>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>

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
constexpr int kMaxAnswersHeight = 420;

PainterTheme dialogTheme()
{
    // The key MainWindow and SettingsDialog keep the picked theme under.
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    s.beginGroup(QStringLiteral("Theme"));
    const QString id = s.value(QStringLiteral("theme"),
                               PainterTheme::themeId(PainterTheme::Theme::Vivid)).toString();
    return PainterTheme(PainterTheme::themeFromId(id, PainterTheme::Theme::Vivid));
}

// One answer's share of the people who voted, as a filled track. Says nothing the
// "3 · 60%" beside the answer does not, so it carries no accessible text of its own.
class ShareBar : public QWidget
{
public:
    ShareBar(double share, bool leads, QWidget *parent)
        : QWidget(parent), m_share(qBound(0.0, share, 1.0)), m_leads(leads)
    {
        setFixedHeight(8);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        const PainterTheme th = dialogTheme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        const qreal r = height() / 2.0;
        QColor track = th.textMuted;
        track.setAlphaF(0.22f);
        p.setBrush(track);
        p.drawRoundedRect(QRectF(rect()), r, r);
        if (m_share <= 0.0) return;
        QColor fill = th.accent;
        if (!m_leads) fill.setAlphaF(0.55f);
        p.setBrush(fill);
        // Never narrower than its own round ends.
        p.drawRoundedRect(QRectF(0, 0, qMax(qreal(height()), width() * m_share), height()), r, r);
    }

private:
    double m_share;
    bool m_leads;
};

// An answer's words beside its button. A radio button or check box cannot wrap its own
// text, so a long answer would be cut off; this wraps, and a click on it is a click on the
// button.
class AnswerLabel : public QLabel
{
public:
    AnswerLabel(const QString &text, QAbstractButton *button, QWidget *parent)
        : QLabel(parent), m_button(button)
    {
        setTextFormat(Qt::PlainText);
        setWordWrap(true);
        setText(text);
    }

protected:
    void mousePressEvent(QMouseEvent *e) override { e->accept(); }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (e->button() == Qt::LeftButton && rect().contains(e->position().toPoint())) {
            m_button->setFocus(Qt::MouseFocusReason);
            m_button->click();
        }
    }

private:
    QAbstractButton *m_button;
};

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
    setMinimumWidth(420);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(20, 18, 20, 16);
    root->setSpacing(12);

    m_question = new QLabel(tr("Loading…"), this);
    m_question->setWordWrap(true);
    m_question->setProperty("role", "title");
    QFont qf = m_question->font();
    qf.setBold(true);
    // Grown in the unit the font has. The app font is pixel-sized (main.cpp),
    // and pointSizeF() is -1 for such a font, so "+ 1.5" used to ask for 0.5 pt.
    // (role "title" in AppStyle sets size and weight too, and wins once the
    // style sheet polishes the label.)
    if (qf.pixelSize() > 0)
        qf.setPixelSize(qf.pixelSize() + 2);
    else
        qf.setPointSizeF(qf.pointSizeF() + 1.5);
    m_question->setFont(qf);
    root->addWidget(m_question);

    m_optionsHost = new QWidget;
    m_optionsLayout = new QVBoxLayout(m_optionsHost);
    m_optionsLayout->setContentsMargins(0, 0, 8, 0);
    m_optionsLayout->setSpacing(10);
    m_scroll = new QScrollArea(this);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setWidgetResizable(true);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setWidget(m_optionsHost);
    // The dialog's own ground shows through: a scroll area fills itself with the palette's.
    m_scroll->viewport()->setAutoFillBackground(false);
    m_optionsHost->setAutoFillBackground(false);
    root->addWidget(m_scroll, 1);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    m_status->setProperty("role", "secondary");
    root->addWidget(m_status);

    auto *buttons = new QDialogButtonBox(this);
    m_voteBtn  = buttons->addButton(tr("Vote"), QDialogButtonBox::AcceptRole);
    m_closeBtn = buttons->addButton(tr("End poll"), QDialogButtonBox::DestructiveRole);
    buttons->addButton(QDialogButtonBox::Close)->setProperty("variant", "default");
    m_voteBtn->setProperty("variant", "primary");
    m_closeBtn->setProperty("variant", "danger");
    m_voteBtn->setEnabled(false);
    m_closeBtn->setVisible(false);
    root->addWidget(buttons);

    connect(m_voteBtn,  &QPushButton::clicked, this, &PollDialog::submitVote);
    connect(m_closeBtn, &QPushButton::clicked, this, &PollDialog::closePoll);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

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

    for (int i = 0; i < options.size(); ++i) {
        const QString text = options.at(i).toString();
        // `votes` is keyed "option-<index>"; an answer nobody chose is left out of it.
        const int count = votes.value(QStringLiteral("option-") + QString::number(i)).toInt(0);
        const double share = numVoters > 0 ? double(count) / numVoters : 0.0;

        auto *row = new QWidget(m_optionsHost);
        auto *col = new QVBoxLayout(row);
        col->setContentsMargins(0, 0, 0, 0);
        col->setSpacing(4);
        auto *line = new QHBoxLayout;
        line->setSpacing(4);

        QAbstractButton *btn = single ? static_cast<QAbstractButton *>(new QRadioButton(row))
                                      : static_cast<QAbstractButton *>(new QCheckBox(row));
        btn->setAccessibleName(text);
        btn->setChecked(mine.contains(i));
        btn->setEnabled(!readOnly);
        if (m_group) m_group->addButton(btn, i);
        line->addWidget(btn, 0, Qt::AlignTop);
        line->addWidget(new AnswerLabel(text, btn, row), 1);
        m_optionButtons.append(btn);
        if (results) {
            const QString tally = QStringLiteral("%1 · %2%").arg(count).arg(qRound(share * 100));
            auto *number = new QLabel(tally, row);
            number->setProperty("role", "secondary");
            line->addSpacing(8);
            line->addWidget(number, 0, Qt::AlignTop);
            btn->setAccessibleDescription(count == 1 ? tr("1 vote") : tr("%1 votes").arg(count));
        }
        col->addLayout(line);
        if (results)
            col->addWidget(new ShareBar(share, count > 0 && count == most, row));
        if (voters.contains(i)) {
            auto *names = new QLabel(voters.value(i).join(QStringLiteral(", ")), row);
            names->setTextFormat(Qt::PlainText);
            names->setWordWrap(true);
            names->setProperty("role", "muted");
            col->addWidget(names);
        }
        m_optionsLayout->addWidget(row);
        // Shown now, not when the layout gets round to it: a row still hidden counts for
        // nothing in the height measured below, and the answers got a box 0 pixels high.
        row->show();

        connect(btn, &QAbstractButton::toggled, this, [this]() {
            if (m_pollStatus == 0) m_voteBtn->setEnabled(true);
        });
    }

    QStringList notes;
    if (m_pollStatus == 1) notes << tr("This poll has ended");
    if (numVoters > 0)
        notes << (numVoters == 1 ? tr("1 person voted") : tr("%1 people voted").arg(numVoters));
    if (m_pollStatus == 0 && hidden)
        notes << tr("Results stay hidden until the poll ends");
    else if (m_pollStatus == 0 && mine.isEmpty())
        notes << tr("You see the results once you vote");
    if (!mine.isEmpty() && m_pollStatus == 0)
        notes << tr("You can change your answer");
    m_status->setText(notes.join(QStringLiteral("  ·  ")));

    m_voteBtn->setEnabled(false);
    m_voteBtn->setVisible(m_pollStatus == 0);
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
    m_scroll->setFixedHeight(qMin(kMaxAnswersHeight, h));
    if (m_pollStatus == 0) m_refresh->start();
    else m_refresh->stop();
    adjustSize();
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
    setMinimumWidth(420);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(20, 18, 20, 16);
    root->setSpacing(10);

    root->addWidget(new QLabel(tr("Question"), this));
    m_question = new QLineEdit(this);
    m_question->setPlaceholderText(tr("What do you want to ask?"));
    root->addWidget(m_question);

    root->addWidget(new QLabel(tr("Answers"), this));
    auto *optionsHost = new QWidget(this);
    m_optionsLayout = new QVBoxLayout(optionsHost);
    m_optionsLayout->setContentsMargins(0, 0, 0, 0);
    m_optionsLayout->setSpacing(6);
    root->addWidget(optionsHost);

    // Two rows to start: a poll with one answer is not a poll, and asking the
    // user to press "add" twice before they can type anything is friction for
    // no reason.
    addOptionRow();
    addOptionRow();

    auto *addBtn = new QPushButton(tr("Add answer"), this);
    addBtn->setProperty("variant", "ghost");
    connect(addBtn, &QPushButton::clicked, this, [this]() { addOptionRow(); });
    root->addWidget(addBtn);

    m_multiChoice = new QCheckBox(tr("Allow more than one answer"), this);
    m_hideResults = new QCheckBox(tr("Hide results until the poll ends"), this);
    root->addWidget(m_multiChoice);
    root->addWidget(m_hideResults);

    // Saving as a draft keeps the poll as a reusable template rather than
    // posting it. Hidden unless the server supports drafts — see
    // setDraftsAvailable, called by the owner once capabilities are known.
    m_asDraft = new QCheckBox(tr("Save as a draft instead of posting it"), this);
    m_asDraft->setVisible(false);
    root->addWidget(m_asDraft);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("Create poll"));
    buttons->button(QDialogButtonBox::Ok)->setProperty("variant", "primary");
    buttons->button(QDialogButtonBox::Cancel)->setProperty("variant", "default");
    root->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    // A poll needs a question and at least two answers, so Ok stays disabled
    // until it has them rather than letting the server refuse it.
    auto revalidate = [this, buttons]() {
        buttons->button(QDialogButtonBox::Ok)->setEnabled(
            !question().isEmpty() && options().size() >= 2);
    };
    connect(m_question, &QLineEdit::textChanged, this, revalidate);
    for (QLineEdit *e : m_optionEdits)
        connect(e, &QLineEdit::textChanged, this, revalidate);
    revalidate();
}

void PollComposerDialog::addOptionRow()
{
    auto *e = new QLineEdit(this);
    e->setPlaceholderText(tr("Answer %1").arg(m_optionEdits.size() + 1));
    m_optionsLayout->addWidget(e);
    m_optionEdits.append(e);
    // Rows added after construction still have to drive the Ok-button rule.
    connect(e, &QLineEdit::textChanged, this, [this]() {
        if (auto *box = findChild<QDialogButtonBox *>())
            box->button(QDialogButtonBox::Ok)->setEnabled(
                !question().isEmpty() && options().size() >= 2);
    });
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
